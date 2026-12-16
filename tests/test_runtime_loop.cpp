#include "zeta/agent_framework/agent_framework.hpp"
#include "test_support.hpp"

namespace rt = zeta::agent_framework::runtime;
using zeta::agent_framework::Role;
using zeta::framework::Value;

int main() {
  using K = rt::EventType;
  using A = rt::Action;
  rt::AgentMessage msg{Role::User, Value::string("question")};
  rt::AgentMessage answer{Role::Assistant, Value::string("reply")};
  rt::Inbox box;
  rt::EventStream stream;
  rt::LoopRuntime loop{box, stream};
  std::vector<rt::Event> events;
  std::vector<std::string_view> steps;
  stream.subscribe(
      [&](const auto& event, const auto&) { events.push_back(event); });
  loop.on_step = [&](auto name) { steps.push_back(name); };
  box.steer(msg);
  box.inject(msg);
  box.follow_up(msg);
  int calls = 0;
  loop.turn_budget = 3;
  loop.prepare_next_turn = [&](const auto& last, const auto&) {
    CHECK(last.message == answer);
    return std::async(std::launch::async, [&] {
      rt::NextTurnUpdate update;
      update.messages = {msg};
      update.model = "next";
      return update;
    });
  };
  loop.stream_assistant = [&](const rt::Request& request, const auto&,
                              const auto&) {
    ++calls;
    if (calls == 1)
      CHECK(request.messages.size() == 1);
    else
      CHECK(request.model == "next" && request.messages.size() == 5);
    return rt::AssistantResult{answer,
                               {{"id", "tool"}},
                               rt::StopReason::Stop,
                               {Value::string("delta")}};
  };
  loop.execute_tool_calls = [&](const auto&, const auto&) {
    rt::ToolResult result{"id", {Role::Tool, Value::string("ok")}};
    result.updates = {Value::string("progress")};
    return std::vector{result};
  };
  loop.finish_turn = [&](const auto&, const auto&) {
    return calls == 1 ? A::Continue : A::End;
  };
  auto state = rt::run_loop(loop);
  CHECK(calls == 2);
  CHECK(box.size(rt::QueueTarget::FollowUp) == 1);
  std::vector<std::string_view> expected(rt::run_loop_steps.begin() + 1,
                                         rt::run_loop_steps.end() - 1);
  expected.insert(expected.end(), rt::run_loop_steps.begin(),
                  rt::run_loop_steps.end());
  CHECK(steps == expected);
  CHECK(events.back().type == K::AgentEnd &&
        events.back().messages == state.messages);
  std::vector<K> order{
      K::TurnStart,          K::MessageStart,        K::MessageEnd,
      K::MessageStart,       K::MessageUpdate,       K::MessageEnd,
      K::ToolExecutionStart, K::ToolExecutionUpdate, K::ToolExecutionEnd,
      K::MessageStart,       K::MessageEnd,          K::TurnEnd};
  CHECK(events.size() >= order.size());
  for (std::size_t i = 0; i < order.size() && i < events.size(); ++i)
    CHECK(events[i].type == order[i]);
  {
    rt::Inbox q(rt::QueueMode::Step);
    rt::EventStream s;
    rt::LoopRuntime r{q, s};
    q.inject(msg);
    q.inject(answer);
    q.follow_up(msg);
    auto urgent = msg;
    urgent.content = Value::string("urgent");
    std::vector<rt::SourcePollPhase> phases;
    std::vector<rt::Request> requests;
    r.poll_sources = [&](auto phase, const auto&) {
      phases.push_back(phase);
      if (phase == rt::SourcePollPhase::FinishTurn) q.steer(urgent);
    };
    r.prepare_next_turn = [&](const auto&, const auto&) {
      rt::NextTurnUpdate u;
      u.model = "m";
      u.context = Value::i64(2);
      u.thinking_level = "high";
      u.messages = {msg};
      return u;
    };
    r.declare_tool_changes = [](const auto&) {
      return rt::Messages{{Role::System, Value::string("system")}};
    };
    r.prepare_request = [&](auto request, const auto&) {
      return std::async(std::launch::async, [request]() mutable {
        request.payload = Value::boolean(true);
        return request;
      });
    };
    r.stream_assistant = [&](const auto& req, const auto& partial,
                             const auto&) {
      requests.push_back(req);
      partial(answer);
      return rt::AssistantResult{answer};
    };
    r.finish_turn = [&](const auto&, const auto&) {
      return std::async(std::launch::async, [&] {
        return requests.size() == 1 ? A::Continue : A::End;
      });
    };
    r.decide = [](const auto&, const auto&) {
      CHECK(false);
      return A::End;
    };
    rt::run_loop(r);
    CHECK(requests.size() == 2 && requests[0].messages.size() == 1);
    CHECK(requests.back().payload == Value::boolean(true));
    CHECK(requests.back().messages ==
          rt::Messages({requests.front().messages.front(), answer,
                        requests.front().messages.front(), msg, urgent, msg}));
    CHECK(requests.back().model == "m" &&
          requests.back().thinking_level == "high" &&
          requests.back().context == Value::i64(2));
    CHECK(phases == std::vector<rt::SourcePollPhase>(
                        {rt::SourcePollPhase::FinishTurn,
                         rt::SourcePollPhase::PrepareNextTurn}));
    CHECK(q.size(rt::QueueTarget::NextStep) == 1 &&
          q.size(rt::QueueTarget::FollowUp) == 1);
  }
  {
    rt::Inbox q;
    rt::EventStream s;
    rt::LoopRuntime r{q, s};
    s.emit({K::MessageEnd, msg}).get();
    q.follow_up(answer);
    int count = 0;
    s.subscribe([&](const auto& e, const auto&) {
      if (e.type == K::AgentEnd)
        CHECK(e.messages ==
              rt::Messages({answer, msg, answer, answer, answer}));
    });
    r.stream_assistant = [&](const auto& req, const auto&, const auto&) {
      if (++count == 1) q.steer(msg);
      if (count == 2)
        CHECK(req.messages.back() == msg &&
              q.size(rt::QueueTarget::FollowUp) == 1);
      if (count == 3)
        CHECK(req.messages.back() == answer &&
              q.size(rt::QueueTarget::FollowUp) == 0);
      return rt::AssistantResult{answer};
    };
    CHECK(rt::run_loop(r).messages.size() == 6);
    CHECK(count == 3);
  }
  for (auto stop : {rt::StopReason::Error, rt::StopReason::Aborted}) {
    rt::Inbox q;
    rt::EventStream s;
    rt::LoopRuntime r{q, s};
    int finished = 0;
    r.turn_budget = 2;
    q.follow_up(msg);
    r.stream_assistant = [&](const auto&, const auto&, const auto&) {
      return rt::AssistantResult{answer, {{"x", "t"}}, stop};
    };
    r.finish_turn = [&](const auto&, const auto&) {
      ++finished;
      return A::Continue;
    };
    CHECK(rt::run_loop(r).messages.size() == 1);
    CHECK(finished == 1 && q.size(rt::QueueTarget::FollowUp) == 1);
  }
  for (bool coded : {true, false}) {
    rt::Inbox q;
    rt::EventStream s;
    rt::LoopRuntime r{q, s};
    int errors = 0;
    s.subscribe([&](const auto& e, const auto&) {
      if (e.type == K::RunError) {
        ++errors;
        CHECK(e.error.code == (coded ? "provider" : "AGENT_RUN_FAILED"));
      }
    });
    r.stream_assistant = [&](const auto&, const auto&,
                             const auto&) -> rt::AssistantResult {
      if (coded) throw zeta::agent_framework::AgentError{"provider", "boom"};
      throw std::runtime_error("boom");
    };
    auto failed = rt::run_loop(r);
    CHECK(failed.error_message == "boom" && errors == 1);
    CHECK(failed.messages.back().content == Value::string(""));
  }
  for (bool truncated : {false, true}) {
    rt::Inbox q;
    rt::EventStream s;
    rt::LoopRuntime r{q, s};
    r.turn_budget = 1;
    q.inject(msg);
    std::vector<std::string> ends;
    s.subscribe([&](const auto& e, const auto&) {
      if (e.type != K::ToolExecutionEnd) return;
      ends.push_back(e.tool_call_id);
      if (!truncated)
        CHECK(e.tool_name == "t" && e.args == Value::object({}) &&
              e.duration_ms == 2);
    });
    r.stream_assistant = [&](const auto&, const auto&, const auto&) {
      return rt::AssistantResult{
          answer,
          {{"a", "t"}, {"b", "t"}},
          truncated ? rt::StopReason::Length : rt::StopReason::Stop};
    };
    r.tool_pipeline = [&](const auto&, const auto&, const auto& sink) {
      CHECK(!truncated);
      CHECK(s.get_state().pending_tool_calls.size() == 2);
      rt::ToolResults results;
      for (auto id : {"b", "a"}) {
        rt::ToolResult t{id, {Role::Tool, Value::string(id)}};
        t.duration_ms = 2;
        t.terminate = true;
        results.push_back(t);
        sink(t);
      }
      return results;
    };
    r.finish_turn = [&](const auto&, const auto&) { CHECK(truncated); };
    auto out = rt::run_loop(r);
    if (truncated) {
      CHECK(out.error_message == "truncated" && out.messages.size() == 4);
      CHECK(out.messages.back() == msg && out.messages[1].tool_call_id == "a");
    } else {
      CHECK(ends == std::vector<std::string>({"b", "a"}));
      CHECK(out.messages.size() == 3 &&
            out.messages[1].content == Value::string("a") &&
            out.messages[2].content == Value::string("b"));
      CHECK(q.size(rt::QueueTarget::NextStep) == 1);
    }
  }
  {
    rt::Inbox q;
    rt::EventStream s;
    rt::LoopRuntime r{q, s};
    r.turn_budget = 2;
    rt::DecisionWaterfall waterfall;
    r.waterfall = &waterfall;
    waterfall.add([](const auto&, auto, const auto&) {
      throw std::runtime_error("bad hook");
    });
    r.decision = [](const auto&, const auto&) {
      return rt::Decision{rt::DecisionKind::Exit, "exit"};
    };
    r.stream_assistant = [&](const auto&, const auto&, const auto&) {
      return rt::AssistantResult{answer};
    };
    CHECK(rt::run_loop(r).messages.size() == 2);
    r.decide = [](const auto&, const auto&) { return A::End; };
    q.inject(msg);
    CHECK(rt::run_loop(r).messages.size() == 3);
    CHECK(q.size(rt::QueueTarget::NextStep) == 1);
  }
  return ztest::finish("runtime_loop");
}
