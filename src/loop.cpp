#include "zeta/agent_framework/loop.hpp"

#include <algorithm>

namespace zeta::agent_framework::runtime {

namespace {
using enum EventType;

void emit(LoopRuntime& r, Event event) {
  r.events.emit(std::move(event), r.signal).get();
}

Event turn_end(const LastTurn& turn) {
  Event e{TurnEnd, turn.message};
  e.tool_results = turn.tool_results;
  return e;
}

std::optional<Action> resolve(LoopRuntime& r, const LastTurn& turn,
                              bool tools) {
  if (r.finish_turn) {
    if (auto action = r.finish_turn(turn, r.signal)) return action;
  }
  if (r.decide) {
    if (auto action = r.decide(r.events.get_state(), turn)) return action;
  }
  if (r.decision || r.waterfall) {
    auto state = r.events.get_state();
    auto d = r.decision ? r.decision(state, turn) : next_action(state);
    if (r.waterfall) {
      try {
        d = r.waterfall->run(d, {state, turn_end(turn)});
      } catch (...) {
        d = next_action(state);
      }
    }
    return d.kind == DecisionKind::Exit ? Action::End : Action::Continue;
  }
  if (tools) return Action::Continue;
  return {};
}

AssistantResult stream(LoopRuntime& r, const Request& request) {
  AgentMessage empty;
  empty.role = Role::Assistant;
  empty.content = Value::string("");
  emit(r, {MessageStart, empty});
  AssistantResult result;
  AgentError error;
  try {
    result = r.stream_assistant(
        request,
        [&](const AgentMessage& message) {
          Event e{MessageUpdate, message};
          e.assistant_message_event =
              Value::object({{"type", Value::string("text_delta")},
                             {"delta", message.content}});
          emit(r, std::move(e));
        },
        r.signal);
  } catch (const AgentError& e) {
    error = e;
  } catch (const std::exception& e) {
    error = {"AGENT_RUN_FAILED", e.what()};
  } catch (const std::string& e) {
    error = {"AGENT_RUN_FAILED", e};
  } catch (const char* e) {
    error = {"AGENT_RUN_FAILED", e};
  } catch (...) {
    error = {"AGENT_RUN_FAILED", "unknown error"};
  }
  if (!error.ok() || !error.message.empty()) {
    if (error.code.empty()) error.code = "AGENT_RUN_FAILED";
    Event e{RunError};
    e.error = error;
    emit(r, std::move(e));
    result = {empty, {}, StopReason::Error, {}, error};
  }
  for (const auto& update : result.updates) {
    Event e{MessageUpdate, result.message};
    e.assistant_message_event = update;
    emit(r, std::move(e));
  }
  emit(r, {MessageEnd, result.message});
  return result;
}

ToolResults execute(LoopRuntime& r, const AssistantResult& response) {
  const auto& calls = response.tool_calls;
  if (calls.empty()) return {};
  auto starts = [&] {
    for (const auto& call : calls) {
      Event e{ToolExecutionStart};
      e.tool_call_id = call.id;
      e.tool_name = call.name;
      e.args = call.arguments;
      emit(r, std::move(e));
    }
  };
  auto complete = [&](const ToolResult& result, bool pipeline) {
    Event e{ToolExecutionUpdate};
    e.tool_call_id = result.call_id;
    e.tool_name = result.tool;
    e.args = Value::object({});
    if (pipeline) {
      for (const auto& call : calls)
        if (call.id == result.call_id) {
          if (result.tool.empty()) e.tool_name = call.name;
          e.args = call.arguments;
        }
      if (result.args) e.args = result.args;
    }
    for (const auto& update : result.updates) {
      e.partial_result = update;
      emit(r, e);
    }
    e.type = ToolExecutionEnd;
    e.partial_result = {};
    if (!pipeline) e.args.reset();
    e.result = result.message.content;
    e.is_error = result.is_error;
    e.duration_ms = result.duration_ms;
    emit(r, std::move(e));
  };
  ToolResults results;
  if (response.stop_reason == StopReason::Length) {
    for (const auto& call : calls) {
      ToolResult truncated;
      truncated.call_id = call.id;
      truncated.is_error = true;
      truncated.message.role = Role::Tool;
      truncated.message.content = Value::string("truncated");
      truncated.message.tool_call_id = call.id;
      truncated.message.tool_name = call.name;
      results.push_back(std::move(truncated));
    }
  } else if (r.tool_pipeline) {
    starts();
    return r.tool_pipeline(calls, r.signal, [&](const ToolResult& result) {
      complete(result, true);
    });
  } else if (r.execute_tool_calls)
    results = r.execute_tool_calls(calls, r.signal);
  starts();
  for (const auto& result : results) complete(result, false);
  return results;
}

Messages ordered(const Calls& calls, const ToolResults& results) {
  std::map<std::string, const AgentMessage*> by_id;
  for (const auto& result : results) by_id[result.call_id] = &result.message;
  Messages messages;
  for (const auto& call : calls) {
    auto it = by_id.find(call.id);
    if (it != by_id.end()) messages.push_back(*it->second);
  }
  if (messages.size() != results.size()) {
    messages.clear();
    for (const auto& result : results) messages.push_back(result.message);
  }
  return messages;
}
}  // namespace

AgentState run_loop(LoopRuntime& r) {
  const auto initial = r.events.get_state().messages.size();
  auto step = [&](std::size_t i) {
    if (r.on_step) r.on_step(run_loop_steps[i]);
  };
  auto announce = [&](const AgentMessage& m) {
    emit(r, {MessageStart, m});
    emit(r, {MessageEnd, m});
  };
  Messages pending;
  auto poll = [&](QueueTarget target) {
    for (auto& item : r.inbox.poll(target))
      pending.push_back(std::move(item.body));
  };
  poll(QueueTarget::NextTurn);
  std::optional<LastTurn> last;
  Request base;
  std::size_t count = 0;
  emit(r, {TurnStart});
  while (true) {
    if (last) {
      step(0);
      if (r.prepare_next_turn) {
        auto update = r.prepare_next_turn(*last, r.signal);
        if (update.context) base.context = std::move(update.context);
        if (update.model) base.model = std::move(update.model);
        if (update.thinking_level)
          base.thinking_level = std::move(update.thinking_level);
        for (auto& message : update.messages)
          pending.push_back(std::move(message));
      }
      if (r.poll_sources)
        r.poll_sources(SourcePollPhase::PrepareNextTurn, r.signal);
      poll(QueueTarget::NextTurn);
      poll(QueueTarget::NextStep);
      emit(r, {TurnStart});
    }
    step(1);
    if (r.declare_tool_changes)
      for (const auto& m : r.declare_tool_changes(r.signal)) announce(m);
    for (const auto& m : pending) announce(m);
    pending.clear();
    if (r.turn_budget && ++count > *r.turn_budget) break;
    step(2);
    base.messages = r.events.get_state().messages;
    std::optional<Request> request;
    if (r.prepare_request) request = r.prepare_request(base, r.signal);
    step(3);
    auto response = stream(r, request ? *request : base);
    step(4);
    if (response.stop_reason == StopReason::Error ||
        response.stop_reason == StopReason::Aborted) {
      LastTurn turn{response.message, {}};
      resolve(r, turn, false);
      emit(r, turn_end(turn));
      break;
    }
    step(5);
    auto results = execute(r, response);
    bool terminating =
        !results.empty() &&
        std::all_of(results.begin(), results.end(),
                    [](const auto& result) { return result.terminate; });
    step(6);
    last = LastTurn{response.message, ordered(response.tool_calls, results)};
    for (const auto& m : last->tool_results) announce(m);
    bool tools = !response.tool_calls.empty();
    auto action = terminating ? Action::End : resolve(r, *last, tools);
    emit(r, turn_end(*last));
    if (action == Action::Continue && r.poll_sources)
      r.poll_sources(SourcePollPhase::FinishTurn, r.signal);
    step(7);
    step(8);
    step(9);
    if (action == Action::End) break;
    if ((action == Action::Continue && tools) ||
        r.inbox.size(QueueTarget::NextTurn) ||
        r.inbox.size(QueueTarget::NextStep))
      continue;
    step(9);
    if (r.poll_follow_up)
      pending = r.poll_follow_up(r.signal);
    else
      poll(QueueTarget::FollowUp);
    if (pending.empty() && action != Action::Continue) break;
  }
  step(10);
  auto state = r.events.get_state();
  Event done{AgentEnd};
  if (initial < state.messages.size())
    done.messages.assign(state.messages.begin() + initial,
                         state.messages.end());
  emit(r, std::move(done));
  return r.events.get_state();
}

}  // namespace zeta::agent_framework::runtime
