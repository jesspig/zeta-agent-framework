#include "zeta/agent_framework/events.hpp"

#include <charconv>
#include <cmath>
#include <thread>

namespace zeta::agent_framework::runtime {

namespace {
double tokens(const Value& usage, std::string_view key) {
  const auto* value = usage.find(key);
  if (!value) return 0;
  if (auto n = value->as_i64()) return static_cast<double>(*n);
  if (auto n = value->as_u64()) return static_cast<double>(*n);
  if (auto n = value->as_f64(); n && std::isfinite(*n)) return *n;
  return 0;
}

void bill(AgentState& state, const AgentMessage& message) {
  if (message.role != Role::Assistant || !message.usage) return;
  state.usage = merge_usage(std::move(state.usage), message.usage);
  if (message.duration_ms)
    state.duration_ms = state.duration_ms.value_or(0) + *message.duration_ms;
  if (message.response_id) state.response_id = message.response_id;
}

std::string error_text(const Value& value) {
  if (auto s = value.as_string()) return *s;
  if (value.is_object()) return "[object Object]";
  if (auto items = value.as_array()) {
    std::string result;
    for (const auto& item : *items) {
      if (&item != &items->front()) result += ",";
      if (!item.is_null()) result += error_text(item);
    }
    return result;
  }
  if (auto flag = value.as_bool()) return *flag ? "true" : "false";
  if (auto n = value.as_i64()) return std::to_string(*n);
  if (auto n = value.as_u64()) return std::to_string(*n);
  if (auto n = value.as_f64()) {
    char buffer[64];
    auto converted = std::to_chars(buffer, buffer + sizeof(buffer), *n);
    return {buffer, converted.ptr};
  }
  return "null";
}
}  // namespace

std::optional<Value> merge_usage(std::optional<Value> base,
                                 const std::optional<Value>& next) {
  if (!base) return next;
  if (!next) return base;
  Value result = *base;
  if (auto fields = next->as_object())
    for (const auto& [key, value] : *fields) result.set(key, value);
  for (auto key : {"inputTokens", "outputTokens", "totalTokens"})
    result.set(key, Value::f64(tokens(*base, key) + tokens(*next, key)));
  return result;
}

std::optional<Value> aggregate_usage(
    const std::vector<AgentMessage>& messages) {
  AgentState state;
  for (const auto& message : messages) bill(state, message);
  if (state.duration_ms)
    state.usage->set("durationMs", Value::f64(*state.duration_ms));
  if (state.response_id)
    state.usage->set("responseId", Value::string(*state.response_id));
  return state.usage;
}

std::string replay_system_prompt(const std::vector<AgentMessage>& messages) {
  std::string result;
  auto append = [&](const Value& value) {
    if (auto text = value.as_string(); text && !text->empty()) {
      if (!result.empty()) result += "\n\n";
      result += *text;
    }
  };
  for (const auto& m : messages) {
    if (m.role != Role::System) continue;
    append(m.content);
    if (auto parts = m.content.as_array()) {
      for (const auto& part : *parts) {
        auto type = part.find("type"), text = part.find("text");
        if (type && *type == Value::string("text") && text) append(*text);
      }
    }
  }
  return result;
}

AgentState reduce_state(AgentState state, const Event& e) {
  using enum EventType;
  switch (e.type) {
    case AgentStart:
      state.error_message.reset();
      [[fallthrough]];
    case AgentEnd:
      state.pending_tool_calls.clear();
      [[fallthrough]];
    case TurnStart:
    case TurnEnd:
      state.is_streaming = false;
      state.streaming_message.reset();
      break;
    case MessageStart:
    case MessageUpdate:
      state.is_streaming = true;
      state.streaming_message = e.message;
      break;
    case MessageEnd:
      state.is_streaming = false;
      state.streaming_message.reset();
      state.messages.push_back(e.message);
      bill(state, e.message);
      if (e.message.role == Role::System)
        state.system_prompt = replay_system_prompt(state.messages);
      break;
    case ToolExecutionStart:
      state.pending_tool_calls.insert(e.tool_call_id);
      break;
    case ToolExecutionUpdate:
      break;
    case ToolExecutionEnd:
      state.pending_tool_calls.erase(e.tool_call_id);
      if (e.is_error) state.error_message = error_text(e.result);
      break;
    case RunError:
      state.error_message = e.error.message;
      break;
  }
  return state;
}

struct EventStream::Barrier {
  std::mutex mutex;
  std::size_t count = 0;
  std::promise<void> done;
  std::shared_future<void> idle = done.get_future();
  void finish(bool reset = false) {
    std::lock_guard lock(mutex);
    if (count && (reset || --count == 0)) {
      count = 0;
      done.set_value();
    }
  }
};

EventStream::EventStream(AgentState initial) : state_(std::move(initial)) {}
AgentState EventStream::get_state() const {
  std::lock_guard lock(mutex_);
  return state_;
}
SubscriptionId EventStream::add(Listener listener) {
  std::lock_guard lock(mutex_);
  auto id = next_id_++;
  listeners_.emplace(id, std::make_shared<Listener>(std::move(listener)));
  return id;
}
bool EventStream::unsubscribe(SubscriptionId id) {
  std::lock_guard lock(mutex_);
  return listeners_.erase(id) != 0;
}
std::size_t EventStream::listener_count() const {
  std::lock_guard lock(mutex_);
  return listeners_.size();
}

std::shared_future<void> EventStream::emit(Event event,
                                           CancellationToken token) {
  struct Dispatch {
    Event event;
    CancellationToken token;
    std::vector<std::shared_ptr<Listener>> listeners;
    std::shared_ptr<Barrier> barrier;
    std::promise<void> done;
  };
  auto batch = std::make_shared<Dispatch>();
  batch->event = std::move(event);
  batch->token = std::move(token);
  auto result = batch->done.get_future().share();
  {
    std::lock_guard lock(mutex_);
    state_ = reduce_state(std::move(state_), batch->event);
    for (const auto& [id, listener] : listeners_)
      batch->listeners.push_back(listener);
    if (barrier_) {
      std::lock_guard track(barrier_->mutex);
      if (barrier_->count) {
        ++barrier_->count;
        batch->barrier = barrier_;
      }
    }
    if (!batch->barrier) {
      batch->barrier = barrier_ = std::make_shared<Barrier>();
      barrier_->count = 1;
    }
  }
  auto finish = [batch](std::exception_ptr error) {
    batch->barrier->finish();
    if (error)
      batch->done.set_exception(error);
    else
      batch->done.set_value();
  };
  try {
    for (std::size_t i = 0; i < batch->listeners.size(); ++i) {
      auto pending = (*batch->listeners[i])(batch->event, batch->token);
      if (!pending.valid()) continue;
      std::thread([batch, pending, i, finish]() mutable {
        try {
          pending.get();
          while (++i < batch->listeners.size()) {
            auto next = (*batch->listeners[i])(batch->event, batch->token);
            if (next.valid()) next.get();
          }
          finish(nullptr);
        } catch (...) {
          finish(std::current_exception());
        }
      }).detach();
      return result;
    }
    finish(nullptr);
  } catch (...) {
    finish(std::current_exception());
  }
  return result;
}

std::shared_future<void> EventStream::wait_for_idle() const {
  std::lock_guard lock(mutex_);
  if (barrier_) return barrier_->idle;
  std::promise<void> ready;
  ready.set_value();
  return ready.get_future();
}

void EventStream::reset(AgentState next) {
  std::lock_guard lock(mutex_);
  state_ = std::move(next);
  if (barrier_) barrier_->finish(true);
}

}  // namespace zeta::agent_framework::runtime
