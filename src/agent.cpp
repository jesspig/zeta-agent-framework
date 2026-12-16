#include "zeta/agent_framework/agent.hpp"

#include <algorithm>
#include "zeta/runtime/json.hpp"

namespace zeta::agent_framework {
namespace {

std::string default_summary_text(const std::vector<Message>& dropped) {
  std::string out =
      "Compressed " + std::to_string(dropped.size()) + " message(s): ";
  bool first = true;
  for (const auto& message : dropped) {
    if (!first) out += "; ";
    first = false;
    out += role_name(message.role);
    out += ": ";
    std::string content = message.content;
    const auto newline = content.find('\n');
    if (newline != std::string::npos) content = content.substr(0, newline);
    if (content.size() > 60) content = content.substr(0, 60);
    out += content;
  }
  return out;
}

AgentError state_error(const std::string& message) {
  return AgentError{kAgentStateError, message};
}

}  // namespace

const char* role_name(Role role) {
  switch (role) {
    case Role::User: return "user";
    case Role::Assistant: return "assistant";
    case Role::Tool: return "tool";
    case Role::System: return "system";
    case Role::Decision: return "decision";
  }
  return "user";
}

std::optional<Role> role_from_name(const std::string& name) {
  if (name == "user") return Role::User;
  if (name == "assistant") return Role::Assistant;
  if (name == "tool") return Role::Tool;
  if (name == "system") return Role::System;
  if (name == "decision") return Role::Decision;
  return std::nullopt;
}

const char* decision_kind_name(Decision::Kind kind) {
  switch (kind) {
    case Decision::Kind::Approved: return "approved";
    case Decision::Kind::Rejected: return "rejected";
    case Decision::Kind::Modified: return "modified";
  }
  return "approved";
}

std::optional<Decision::Kind> decision_kind_from_name(const std::string& name) {
  if (name == "approved") return Decision::Kind::Approved;
  if (name == "rejected") return Decision::Kind::Rejected;
  if (name == "modified") return Decision::Kind::Modified;
  return std::nullopt;
}

const char* event_kind_name(EventKind kind) {
  switch (kind) {
    case EventKind::TurnStarted: return "turn_started";
    case EventKind::AssistantText: return "assistant_text";
    case EventKind::ToolCallRequested: return "tool_call_requested";
    case EventKind::ToolValidationFailed: return "tool_validation_failed";
    case EventKind::ToolExecutionFailed: return "tool_execution_failed";
    case EventKind::ToolResultNormalized: return "tool_result_normalized";
    case EventKind::DecisionRecorded: return "decision_recorded";
    case EventKind::CompressionApplied: return "compression_applied";
    case EventKind::RunFinished: return "run_finished";
    case EventKind::RunCancelled: return "run_cancelled";
    case EventKind::RunFailed: return "run_failed";
  }
  return "unknown";
}

bool Inbox::try_push(InboundMessage message) {
  std::lock_guard<std::mutex> lock(mu_);
  if (capacity_ > 0 && queue_.size() >= capacity_) return false;
  queue_.push_back(std::move(message));
  return true;
}

std::optional<InboundMessage> Inbox::try_pop() {
  std::lock_guard<std::mutex> lock(mu_);
  if (queue_.empty()) return std::nullopt;
  InboundMessage message = queue_.front();
  queue_.pop_front();
  return message;
}

std::size_t Inbox::size() const {
  std::lock_guard<std::mutex> lock(mu_);
  return queue_.size();
}

std::vector<InboundMessage> Inbox::snapshot_items() const {
  std::lock_guard<std::mutex> lock(mu_);
  return std::vector<InboundMessage>(queue_.begin(), queue_.end());
}

Session::Session(std::string id, SessionOptions options, SessionDeps deps)
    : id_(std::move(id)),
      options_(options),
      model_(std::move(deps.model)),
      tools_(deps.tools ? std::move(deps.tools)
                         : std::make_shared<ToolRegistry>()),
      decision_(std::move(deps.decision)),
      inbox_(options.inbox_capacity) {}

AgentResult<std::unique_ptr<Session>> Session::create(std::string id,
                                                      SessionOptions options,
                                                      SessionDeps deps) {
  if (id.empty()) {
    return AgentResult<std::unique_ptr<Session>>::failure(
        kAgentStateError, "session id must not be empty");
  }
  if (!deps.model) {
    return AgentResult<std::unique_ptr<Session>>::failure(
        kAgentStateError, "a model implementation is required");
  }
  if (options.compaction &&
      (!check_budget(options.compaction->budget, 0).ok() ||
       !options.compaction->workspace)) {
    return AgentResult<std::unique_ptr<Session>>::failure(
        kAgentStateError, "invalid compaction budget or workspace");
  }
  auto session = std::unique_ptr<Session>(
      new Session(std::move(id), options, std::move(deps)));
  return AgentResult<std::unique_ptr<Session>>::success(std::move(session));
}

AgentStatus Session::submit_prompt(std::string text, bool pinned) {
  if (closed()) {
    return AgentStatus::failure(kAgentStateError, "session is closed");
  }
  InboundMessage message;
  message.kind = InboundMessage::Kind::Prompt;
  message.text = std::move(text);
  message.pinned = pinned;
  if (!inbox_.try_push(std::move(message))) {
    return AgentStatus::failure(kAgentBackpressureError, "inbox is full");
  }
  return AgentStatus::success();
}

AgentStatus Session::submit_decision(Decision decision) {
  if (closed()) {
    return AgentStatus::failure(kAgentStateError, "session is closed");
  }
  InboundMessage message;
  message.kind = InboundMessage::Kind::Decision;
  message.decision = std::move(decision);
  if (!inbox_.try_push(std::move(message))) {
    return AgentStatus::failure(kAgentBackpressureError, "inbox is full");
  }
  return AgentStatus::success();
}

RunResult Session::run_until_idle(const CancellationToken& token) {
  RunResult out;
  auto finish_cancelled = [&]() {
    out.status = RunStatus::Cancelled;
    out.error = AgentError{kAgentCancelledError, "cancelled"};
    AgentEvent event;
    event.kind = EventKind::RunCancelled;
    event.session_id = id_;
    event.count = out.turns;
    emit(event);
    return out;
  };
  auto finish_failed = [&](AgentError error) {
    out.status = RunStatus::Failed;
    out.error = std::move(error);
    AgentEvent event;
    event.kind = EventKind::RunFailed;
    event.session_id = id_;
    event.text = out.error.message;
    event.count = out.turns;
    emit(event);
    return out;
  };

  if (closed()) {
    return finish_failed(state_error("session is closed"));
  }

  bool did_work = false;
  while (true) {
    if (token.cancelled()) return finish_cancelled();
    auto item = inbox_.try_pop();
    if (!item.has_value()) break;
    did_work = true;

    if (item->kind == InboundMessage::Kind::Prompt) {
      Message message;
      message.role = Role::User;
      message.content = item->text;
      message.pinned = item->pinned;
      std::lock_guard<std::mutex> lock(mu_);
      surface_.append(std::move(message));
    } else {
      record_decision(item->decision, "");
    }

    std::size_t turns_this_item = 0;
    while (true) {
      if (token.cancelled()) return finish_cancelled();
      if (turns_this_item >= options_.max_turns) {
        return finish_failed(state_error("max turns exceeded"));
      }
      {
        AgentEvent event;
        event.kind = EventKind::TurnStarted;
        event.session_id = id_;
        {
          std::lock_guard<std::mutex> lock(mu_);
          event.count = stats_.turns + 1;
        }
        emit(event);
      }
      ModelContext context{history()};
      ModelResult result;
      try {
        result = model_->next_turn(context, token);
      } catch (const std::exception& e) {
        return finish_failed(
            state_error(std::string("model threw: ") + e.what()));
      } catch (...) {
        return finish_failed(state_error("model threw an unknown exception"));
      }
      if (!result.ok()) {
        return finish_failed(result.error.code.empty()
                                 ? state_error("model failed")
                                 : result.error);
      }
      ModelTurn turn = *result.turn;
      ++turns_this_item;
      ++out.turns;
      {
        std::lock_guard<std::mutex> lock(mu_);
        ++stats_.turns;
      }
      if (!turn.text.empty() ||
          (options_.compaction && !turn.tool_calls.empty())) {
        Message message;
        message.role = Role::Assistant;
        message.content = turn.text;
        if (options_.compaction) {
          for (const auto& call : turn.tool_calls) {
            auto args = runtime::serialize_json(call.arguments);
            if (!args.ok())
              return finish_failed(state_error("invalid tool arguments"));
            message.tool_calls.push_back({call.id, call.name, *args.text});
          }
        }
        {
          std::lock_guard<std::mutex> lock(mu_);
          surface_.append(std::move(message));
        }
        AgentEvent event;
        event.kind = EventKind::AssistantText;
        event.session_id = id_;
        event.text = turn.text;
        emit(event);
      }
      if (token.cancelled()) return finish_cancelled();
      if (turn.tool_calls.empty()) {
        if (turn.finished) break;
        continue;
      }
      bool stop = false;
      for (const auto& call : turn.tool_calls) {
        if (token.cancelled()) return finish_cancelled();
        stop = execute_tool_call(call, token);
        if (stop) return finish_cancelled();
      }
      if (!options_.compaction) compress_if_needed();
    }
    if (!options_.compaction) compress_if_needed();
  }

  out.status = did_work ? RunStatus::Finished : RunStatus::Idle;
  if (did_work && options_.compaction) {
    auto result =
        CompactionListener(*options_.compaction).on_agent_end(surface_, token);
    if (!result.ok()) {
      if (result.error.code == "COMPACTION_INTERRUPTED")
        return finish_cancelled();
      return finish_failed(result.error);
    }
    if (*result.value) {
      std::lock_guard lock(mu_);
      ++stats_.compressions;
      stats_.dropped_messages += *result.value;
    }
  }
  if (did_work) {
    AgentEvent event;
    event.kind = EventKind::RunFinished;
    event.session_id = id_;
    event.count = out.turns;
    emit(event);
  }
  return out;
}

std::size_t Session::compress_now() { return compress_round(true); }

bool Session::compress_if_needed() { return compress_round(false) > 0; }

std::size_t Session::compress_round(bool force) {
  const CompressionPolicy& policy = options_.compression;
  if (!force && !policy.max_messages && !policy.max_chars) return 0;
  std::size_t dropped_count = 0;
  std::string summary_text;
  {
    std::lock_guard<std::mutex> lock(mu_);
    std::lock_guard surface_lock(surface_.mutex_);
    auto& entries = surface_.state_.entries;
    auto history = project_surface_entries(entries);
    const std::size_t total = history.size();
    if (total == 0) return 0;
    if (!force) {
      std::size_t chars = 0;
      for (const auto& message : history) chars += message.content.size();
      const bool over_messages =
          policy.max_messages > 0 && total > policy.max_messages;
      const bool over_chars = policy.max_chars > 0 && chars > policy.max_chars;
      if (!over_messages && !over_chars) return 0;
    }
    const std::size_t keep = std::min(policy.keep_recent, total);
    const std::size_t head_end = total - keep;
    std::vector<Message> dropped;
    SurfaceEntries retained;
    for (std::size_t i = 0; i < head_end; ++i) {
      const Message& message = history[i];
      if (message.pinned || message.summary) {
        retained.push_back(entries[i]);
      } else {
        dropped.push_back(message);
      }
    }
    for (std::size_t i = head_end; i < total; ++i) {
      retained.push_back(entries[i]);
    }
    if (dropped.empty()) return 0;
    if (policy.summarizer) {
      try {
        summary_text = policy.summarizer(dropped);
      } catch (...) {
        return 0;
      }
    } else {
      summary_text = default_summary_text(dropped);
    }
    SurfaceEntries next;
    if (!summary_text.empty()) {
      Message summary;
      summary.role = Role::System;
      summary.content = summary_text;
      summary.pinned = true;
      summary.summary = true;
      next.push_back(std::move(summary));
    }
    next.insert(next.end(), retained.begin(), retained.end());
    dropped_count = dropped.size();
    entries = std::move(next);
    surface_.reset_identities_locked();
    ++stats_.compressions;
    stats_.dropped_messages += dropped_count;
  }
  AgentEvent event;
  event.kind = EventKind::CompressionApplied;
  event.session_id = id_;
  event.text = summary_text;
  event.count = dropped_count;
  emit(event);
  return dropped_count;
}

std::vector<Message> Session::history() const {
  std::lock_guard<std::mutex> lock(mu_);
  return surface_.project(options_.compaction
                              ? options_.compaction->max_output_bytes
                              : ByteLimit{});
}

std::size_t Session::pending_count() const { return inbox_.size(); }

AgentStatus Session::close() {
  closed_.store(true, std::memory_order_relaxed);
  return AgentStatus::success();
}

SubscriptionId Session::subscribe(EventHandler handler) {
  const SubscriptionId id = next_subscription_.fetch_add(1);
  std::lock_guard<std::mutex> lock(subs_mu_);
  subscribers_[id] = std::move(handler);
  return id;
}

bool Session::unsubscribe(SubscriptionId id) {
  std::lock_guard<std::mutex> lock(subs_mu_);
  return subscribers_.erase(id) > 0;
}

void Session::emit(AgentEvent event) const {
  std::vector<EventHandler> handlers;
  {
    std::lock_guard<std::mutex> lock(subs_mu_);
    handlers.reserve(subscribers_.size());
    for (const auto& [id, handler] : subscribers_) {
      (void)id;
      handlers.push_back(handler);
    }
  }
  for (const auto& handler : handlers) {
    try {
      handler(event);
    } catch (...) {
      // A faulty subscriber must not break the loop; events are
      // notifications, not control flow.
    }
  }
}

void Session::record_decision(const Decision& decision,
                              const std::string& call_id) {
  std::string content = decision_kind_name(decision.kind);
  if (!decision.reason.empty()) content += ": " + decision.reason;
  Message message;
  message.role = Role::Decision;
  message.content = content;
  message.tool_call_id = call_id;
  {
    std::lock_guard<std::mutex> lock(mu_);
    surface_.append(std::move(message));
  }
  AgentEvent event;
  event.kind = EventKind::DecisionRecorded;
  event.session_id = id_;
  event.text = content;
  event.tool_call_id = call_id;
  emit(event);
}

bool Session::execute_tool_call(const ToolCallRequest& call,
                                const CancellationToken& token) {
  {
    AgentEvent event;
    event.kind = EventKind::ToolCallRequested;
    event.session_id = id_;
    event.tool_name = call.name;
    event.tool_call_id = call.id;
    emit(event);
  }

  auto append_tool_message = [&](const NormalizedToolResult& result) {
    Message message;
    message.role = Role::Tool;
    message.content =
        result.ok ? result.content
                  : result.error_code + ": " + result.error_message;
    message.tool_call_id = call.id;
    message.tool_name = call.name;
    message.is_error = !result.ok;
    {
      std::lock_guard<std::mutex> lock(mu_);
      surface_.append(std::move(message));
    }
    AgentEvent event;
    event.session_id = id_;
    event.tool_name = call.name;
    event.tool_call_id = call.id;
    if (result.ok) {
      event.kind = EventKind::ToolResultNormalized;
      event.text = result.content;
    } else {
      event.kind = result.stage == ToolStage::Validation
                       ? EventKind::ToolValidationFailed
                       : EventKind::ToolExecutionFailed;
      event.text = result.error_message;
    }
    emit(event);
  };

  Value arguments = call.arguments;
  const auto descriptor = tools_->find_tool(call.name);
  if (descriptor.has_value() && descriptor->requires_approval) {
    if (token.cancelled()) return true;
    Decision decision;
    if (decision_) {
      try {
        decision = decision_(call, *descriptor);
      } catch (const std::exception& e) {
        decision = Decision::reject(std::string("decision source threw: ") +
                                    e.what());
      } catch (...) {
        decision = Decision::reject("decision source threw");
      }
    } else {
      decision = Decision::reject(
          "approval required but no decision source configured");
    }
    record_decision(decision, call.id);
    if (token.cancelled()) return true;
    if (decision.kind == Decision::Kind::Rejected) {
      auto refused = NormalizedToolResult::failure(
          ToolStage::Validation,
          "rejected by decision: " +
              (decision.reason.empty() ? std::string("rejected")
                                       : decision.reason));
      append_tool_message(refused);
      return token.cancelled();
    }
    if (decision.kind == Decision::Kind::Modified) {
      arguments = decision.modified_arguments;
    }
  }

  if (token.cancelled()) return true;
  ToolCallRequest effective;
  effective.id = call.id;
  effective.name = call.name;
  effective.arguments = arguments;
  const NormalizedToolResult result = tools_->execute(effective, token);
  if (token.cancelled()) return true;
  append_tool_message(result);
  return false;
}

}  // namespace zeta::agent_framework