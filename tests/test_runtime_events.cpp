#include "test_support.hpp"
#include "zeta/agent_framework/events.hpp"

namespace rt = zeta::agent_framework::runtime;
using zeta::agent_framework::Role;
using zeta::framework::Value;

int main() {
  using K = rt::EventType;
  using namespace std::chrono_literals;
  rt::AgentState initial;
  initial.model = Value::string("model");
  initial.thinking_level = "low";
  initial.tools = {Value::string("tool")};
  rt::AgentMessage sys{Role::System, Value::string("first")};
  auto state = rt::reduce_state(initial, {K::MessageStart, sys});
  CHECK(state.is_streaming && state.streaming_message == sys);
  CHECK(!initial.is_streaming);
  state = rt::reduce_state(state, {K::MessageEnd, sys});
  sys.content = Value::array({Value::object(
      {{"type", Value::string("text")}, {"text", Value::string("next")}})});
  state = rt::reduce_state(state, {K::MessageEnd, sys});
  CHECK(state.system_prompt == "first\n\nnext");
  CHECK(state.model == initial.model && state.tools == initial.tools &&
        state.thinking_level == "low");
  rt::AgentMessage m{Role::Assistant, Value::string("response")};
  m.usage = Value::object({{"inputTokens", Value::i64(2)}});
  m.duration_ms = 4;
  m.response_id = "a";
  state = rt::reduce_state(state, {K::MessageEnd, m});
  m.response_id = "b";
  state = rt::reduce_state(state, {K::MessageEnd, m});
  CHECK(state.duration_ms == 8 && state.response_id == "b");
  CHECK(state.usage->find("inputTokens")->as_f64() == 4);
  CHECK(rt::aggregate_usage(state.messages)->find("durationMs")->as_f64() == 8);
  rt::EventStream stream(state);
  rt::Event start{K::ToolExecutionStart};
  start.tool_call_id = "id";
  auto id = stream.subscribe([&](const auto&, const auto&) {
    CHECK(stream.get_state().pending_tool_calls.contains("id"));
    throw std::runtime_error("listener");
  });
  bool rejected = false;
  try {
    stream.emit(start).get();
  } catch (const std::runtime_error&) {
    rejected = true;
  }
  CHECK(rejected);
  stream.unsubscribe(id);
  std::promise<void> gate;
  std::vector<int> order;
  stream.subscribe([&](const auto&, const auto&) {
    order.push_back(1);
    return gate.get_future();
  });
  stream.subscribe([&](const auto&, const auto&) { order.push_back(2); });
  auto emitted = stream.emit({K::AgentEnd});
  CHECK(order == std::vector<int>{1});
  CHECK(stream.get_state().pending_tool_calls.empty());
  auto idle = stream.wait_for_idle();
  CHECK(idle.wait_for(0ms) == std::future_status::timeout);
  gate.set_value();
  emitted.get();
  idle.get();
  CHECK(order == std::vector<int>({1, 2}));
  CHECK(stream.wait_for_idle().wait_for(0ms) == std::future_status::ready);
  CHECK(stream.listener_count() == 2);
  rt::EventStream resetting;
  std::promise<void> old_gate, new_gate;
  resetting.subscribe([&](const auto& e, const auto&) {
    return e.type == K::AgentStart ? old_gate.get_future()
                                   : new_gate.get_future();
  });
  auto old = resetting.emit({K::AgentStart});
  auto waiting = resetting.wait_for_idle();
  resetting.reset(initial);
  CHECK(waiting.wait_for(0ms) == std::future_status::ready);
  auto current = resetting.emit({K::AgentEnd});
  old_gate.set_value();
  old.get();
  CHECK(resetting.wait_for_idle().wait_for(0ms) == std::future_status::timeout);
  new_gate.set_value();
  current.get();
  CHECK(resetting.get_state().model == initial.model);
  CHECK(rt::event_types.size() == 11);
  auto ended = rt::reduce_state(state, {K::AgentEnd});
  CHECK(!ended.is_streaming && !ended.streaming_message &&
        ended.messages == state.messages);
  auto err = rt::Event{K::RunError};
  err.error = {"code", "message"};
  auto failed = rt::reduce_state(state, err);
  CHECK(rt::reduce_state(failed, {K::AgentEnd}).error_message == "message");
  CHECK(!rt::reduce_state(failed, {K::AgentStart}).error_message);
  return ztest::finish("runtime_events");
}
