#include "zeta/agent_framework/agent.hpp"

#include <algorithm>
#include "zeta/agent_framework/loop.hpp"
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
      options_(std::move(options)),
      deps_(std::move(deps)),
      inbox_(options_.inbox_capacity) {
  if (!deps_.tools) deps_.tools = std::make_shared<ToolRegistry>();
}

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

namespace rt = runtime;

namespace {
rt::AgentMessage to_runtime(const Message& message) {
  rt::AgentMessage out;
  out.role = message.role;
  out.content =
      message.structured_content.value_or(Value::string(message.content));
  out.tool_call_id = message.tool_call_id;
  out.tool_name = message.tool_name;
  for (const auto& c : message.tool_calls)
    out.tool_calls.push_back({c.id, c.name, c.arguments});
  return out;
}

rt::ToolResult tool_result(const NormalizedToolResult& result) {
  rt::ToolResult out;
  out.call_id = result.call_id;
  out.tool = result.tool;
  out.args = result.args;
  out.duration_ms = result.duration_ms;
  out.terminate = result.terminate;
  out.is_error = !result.ok;
  auto& message = out.message;
  message.role = Role::Tool;
  message.tool_call_id = result.call_id;
  message.tool_name = result.tool;
  if (result.ok) {
    message.content = result.truncated || result.output.is_string() ||
                              result.output.is_bytes()
                          ? Value::string(result.content)
                          : result.output;
  } else {
    std::string reason = result.error_message;
    if (result.error_code == "TOOL_NOT_FOUND")
      reason = "unknown tool: " + result.tool + " (TOOL_NOT_FOUND)";
    if (reason.empty()) reason = "tool failed";
    const auto& code = result.error_code;
    if (!code.empty() && code != kToolError &&
        reason.find(code) == std::string::npos)
      reason = code + ": " + reason;
    message.content = Value::string(std::string(kToolError) + ": " + reason);
  }
  return out;
}
}  // namespace

struct Session::Bridge {
  Session& session;
  const CancellationToken& token;
  RunResult& run;
  rt::Inbox inbox;
  rt::EventStream events;
  std::map<std::string, ToolStage> errors;
  bool finished = false;
  std::size_t turns = 0;

  Bridge(Session& owner, const CancellationToken& signal, RunResult& result)
      : session(owner), token(signal), run(result) {
    rt::AgentState state;
    for (const auto& message : session.history())
      state.messages.push_back(to_runtime(message));
    events.reset(std::move(state));
  }

  Value approve(const Value& input) {
    auto deny = [](std::string reason) {
      return Value::object({{"block", Value::boolean(true)},
                            {"reason", Value::string(std::move(reason))}});
    };
    if (token.cancelled()) return deny("cancelled");
    const auto& name = *input.find("tool")->as_string();
    auto descriptor = session.deps_.tools->find_tool(name);
    if (!descriptor) return deny("unknown tool: " + name);
    if (!descriptor->requires_approval) return {};
    ToolCallRequest call{*input.find("call")->find("id")->as_string(), name,
                         *input.find("args")};
    Decision decision;
    try {
      decision =
          session.deps_.decision
              ? session.deps_.decision(call, *descriptor)
              : Decision::reject(
                    "approval required but no decision source configured");
    } catch (const std::exception& e) {
      decision =
          Decision::reject(std::string("decision source threw: ") + e.what());
    } catch (...) {
      decision = Decision::reject("decision source threw");
    }
    session.record_decision(decision, call.id);
    if (token.cancelled()) return deny("cancelled");
    if (decision.kind == Decision::Kind::Approved) return {};
    if (decision.kind == Decision::Kind::Modified &&
        decision.modified_arguments.is_object())
      return Value::object({{"args", decision.modified_arguments}});
    return deny("rejected by decision: " + decision.reason);
  }

  rt::ToolResults execute(const rt::Calls& calls,
                          const rt::CompletionSink& sink) {
    if (token.cancelled()) return {};
    errors.clear();
    auto batch = session.deps_.batch;
    std::map<std::string, const ToolCallRequest*> by_id;
    for (const auto& call : calls) by_id.emplace(call.id, &call);
    // Approval sees the effective arguments and cannot be undone by a later
    // hook.
    batch.before_tool_call.emplace_back(
        [&](const Value& input, const CancellationToken&) {
          return approve(input);
        });
    std::mutex dispatch;
    batch.on_update = [&](const ToolUpdate& update) {
      if (token.cancelled()) return;
      {
        std::lock_guard lock(dispatch);
        rt::Event event{rt::EventType::ToolExecutionUpdate};
        event.tool_name = update.tool;
        event.tool_call_id = update.call_id;
        event.args = by_id.at(update.call_id)->arguments;
        event.partial_result = update.partial_result;
        events.emit(std::move(event), token).get();
      }
      if (session.deps_.batch.on_update) session.deps_.batch.on_update(update);
    };
    std::set<std::string> published;
    auto complete = [&](const NormalizedToolResult& result) {
      std::lock_guard lock(dispatch);
      published.insert(result.call_id);
      if (!result.ok) errors[result.call_id] = result.stage;
      sink(tool_result(result));
    };
    batch.completion_sink = [&](const NormalizedToolResult& result) {
      if (session.deps_.batch.completion_sink)
        session.deps_.batch.completion_sink(result);
      complete(result);
    };
    auto settled = session.deps_.tools->execute_batch(calls, token, batch);
    rt::ToolResults ordered;
    for (const auto& result : settled) {
      // Publication failures are returned without a sink notification.
      if (!published.contains(result.call_id)) complete(result);
      ordered.push_back(tool_result(result));
    }
    if (token.cancelled()) return {};
    return ordered;
  }

  void observe(const rt::Event& e, const InboundMessage& item) {
    using enum rt::EventType;
    AgentEvent event;
    event.session_id = session.id_;
    event.tool_call_id = e.tool_call_id;
    event.tool_name = e.tool_name;
    switch (e.type) {
      case TurnStart:
        if (turns >= session.options_.max_turns) {
          run.error = state_error("max turns exceeded");
          return;
        }
        event.kind = EventKind::TurnStarted;
        event.count = session.stats().turns + 1;
        break;
      case ToolExecutionStart:
        event.kind = EventKind::ToolCallRequested;
        break;
      case ToolExecutionEnd: {
        if (token.cancelled()) return;
        event.kind = !e.is_error ? EventKind::ToolResultNormalized
                     : errors.at(e.tool_call_id) == ToolStage::Validation
                         ? EventKind::ToolValidationFailed
                         : EventKind::ToolExecutionFailed;
        if (auto text = e.result.as_string())
          event.text = *text;
        else
          event.text =
              zeta::runtime::serialize_json(e.result).text.value_or("");
        break;
      }
      case MessageEnd: {
        const auto& m = e.message;
        if (m.role == Role::Decision) {
          session.record_decision(item.decision, "");
          return;
        }
        Message message;
        message.role = m.role;
        message.pinned = m.role == Role::User && item.pinned;
        message.tool_call_id = m.tool_call_id;
        message.tool_name = m.tool_name;
        message.is_error =
            m.role == Role::Tool && errors.contains(m.tool_call_id);
        if (auto text = m.content.as_string())
          message.content = *text;
        else {
          auto json = zeta::runtime::serialize_json(m.content);
          if (!json.ok()) throw state_error("invalid message content");
          message.structured_content = m.content;
          if (!m.content.is_null()) message.content = *json.text;
        }
        for (const auto& c : m.tool_calls)
          message.tool_calls.push_back({c.id, c.name, c.arguments});
        if (m.role == Role::Assistant && message.content.empty() &&
            message.tool_calls.empty())
          return;
        event.text = message.content;
        auto status = session.surface_.append(std::move(message));
        if (!status.ok()) throw status.error;
        if (m.role != Role::Assistant ||
            (event.text.empty() && !session.options_.compaction))
          return;
        event.kind = EventKind::AssistantText;
        break;
      }
      case AgentEnd: {
        if (!session.options_.compaction || !run.error.ok() ||
            token.cancelled() || session.pending_count())
          return;
        auto result = CompactionListener(*session.options_.compaction)
                          .on_agent_end(session.surface_, token);
        if (!result.ok()) {
          run.error = result.error;
        } else if (*result.value) {
          std::lock_guard lock(session.mu_);
          ++session.stats_.compressions;
          session.stats_.dropped_messages += *result.value;
        }
        return;
      }
      case RunError:
        run.error = e.error;
        return;
      case TurnEnd:
        if (run.error.ok() && !token.cancelled() &&
            !session.options_.compaction)
          session.compress_if_needed();
        return;
      default:
        return;
    }
    session.emit(std::move(event));
  }

  rt::AssistantResult stream(const rt::PartialSink& partial) {
    rt::AssistantResult response;
    response.message.role = Role::Assistant;
    response.message.content = Value::string("");
    if (token.cancelled()) {
      response.stop_reason = rt::StopReason::Aborted;
      return response;
    }
    ModelResult result;
    try {
      ModelContext context{session.history()};
      context.on_partial = [&](std::string text) {
        if (token.cancelled()) return;
        rt::AgentMessage snapshot;
        snapshot.role = Role::Assistant;
        snapshot.content = Value::string(std::move(text));
        partial(snapshot);
      };
      result = session.deps_.model->next_turn(context, token);
    } catch (const std::exception& e) {
      throw state_error(std::string("model threw: ") + e.what());
    } catch (...) {
      throw state_error("model threw an unknown exception");
    }
    if (!result.ok())
      throw result.error.ok() ? state_error("model failed") : result.error;
    ++turns;
    ++run.turns;
    {
      std::lock_guard lock(session.mu_);
      ++session.stats_.turns;
    }
    auto& turn = *result.turn;
    finished = turn.finished && turn.tool_calls.empty();
    response.message.content = Value::string(turn.text);
    if (token.cancelled())
      response.stop_reason = rt::StopReason::Aborted;
    else {
      std::set<std::string> ids;
      for (auto& c : turn.tool_calls) {
        if (c.id.empty()) c.id = "call-" + std::to_string(ids.size() + 1);
        if (!ids.insert(c.id).second)
          throw state_error("duplicate tool call id");
        auto json = zeta::runtime::serialize_json(c.arguments);
        if (!json.ok()) throw state_error("invalid tool arguments");
        response.message.tool_calls.push_back({c.id, c.name, *json.text});
      }
      response.tool_calls = std::move(turn.tool_calls);
    }
    return response;
  }

  void drive(const InboundMessage& item) {
    rt::AgentMessage input;
    input.role =
        item.kind == InboundMessage::Kind::Prompt ? Role::User : Role::Decision;
    std::string text = item.text;
    if (input.role == Role::Decision) {
      text = decision_kind_name(item.decision.kind);
      if (!item.decision.reason.empty()) text += ": " + item.decision.reason;
    }
    input.content = Value::string(std::move(text));
    inbox.steer(std::move(input));
    events.subscribe([&](const rt::Event& event, const CancellationToken&) {
      observe(event, item);
    });
    if (session.deps_.on_event) {
      events.subscribe([&](const rt::Event& event, const CancellationToken&) {
        try {
          session.deps_.on_event(event);
        } catch (...) {
          // Observers cannot interrupt the session.
        }
      });
    }
    events.emit({rt::EventType::AgentStart}, token).get();
    rt::LoopRuntime loop{.inbox = inbox,
                         .events = events,
                         .signal = token,
                         .prepare_next_turn = {},
                         .poll_sources = {},
                         .declare_tool_changes = {},
                         .prepare_request = {},
                         .stream_assistant = {},
                         .execute_tool_calls = {},
                         .tool_pipeline = {},
                         .finish_turn = {},
                         .decide = {},
                         .decision = {},
                         .waterfall = session.deps_.waterfall.get(),
                         .poll_follow_up = {},
                         .turn_budget = session.options_.max_turns,
                         .on_step = {}};
    loop.stream_assistant = [&](const auto&, const auto& partial, auto&) {
      return stream(partial);
    };
    loop.tool_pipeline = [&](const auto& calls, auto&, const auto& sink) {
      return execute(calls, sink);
    };
    loop.finish_turn = [&](const auto&, auto&) -> std::optional<rt::Action> {
      if (token.cancelled() || !run.error.ok()) return rt::Action::End;
      return {};
    };
    loop.decision = [&](const auto&, const auto&) {
      return rt::Decision{finished ? rt::DecisionKind::Exit
                                   : rt::DecisionKind::Reasoning};
    };
    rt::run_loop(loop);
  }
};

RunResult Session::run_until_idle(const CancellationToken& token) {
  if (running_.test_and_set())
    return {RunStatus::Failed, state_error("session already running")};
  struct Release {
    std::atomic_flag& flag;
    ~Release() { flag.clear(); }
  } release{running_};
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

    try {
      Bridge(*this, token, out).drive(*item);
    } catch (const AgentError& error) {
      out.error = error;
    } catch (const std::exception& e) {
      out.error = state_error(e.what());
    } catch (...) {
      out.error = state_error("session run failed");
    }
    if (token.cancelled() || out.error.code == kAgentCancelledError ||
        out.error.code == "COMPACTION_INTERRUPTED")
      return finish_cancelled();
    if (!out.error.ok()) return finish_failed(out.error);
  }

  out.status = did_work ? RunStatus::Finished : RunStatus::Idle;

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


}  // namespace zeta::agent_framework