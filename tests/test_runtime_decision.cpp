#include "test_support.hpp"
#include "zeta/agent_framework/decision.hpp"

namespace rt = zeta::agent_framework::runtime;
using zeta::agent_framework::Role;
using zeta::framework::Value;

int main() {
  rt::AgentState state;
  CHECK(rt::describe_decision(rt::next_action(state)) ==
        "reasoning:messages:0");
  state.pending_tool_calls = {"z", "a"};
  CHECK(rt::describe_decision(rt::next_action(state)) == "acting:a,z");
  state.error_message = "failed";
  auto initial = rt::next_action(state);
  CHECK(rt::describe_decision(initial) == "exit:failed");
  rt::DecisionWaterfall chain;
  auto id = chain.add([](const auto&, auto next, const auto&) {
    return std::async(std::launch::async,
                      [next] { next({rt::DecisionKind::Reasoning, "again"}); });
  });
  chain.add([](const auto& current, auto next, const auto&) {
    next({rt::DecisionKind::Exit, rt::describe_decision(current)});
  });
  rt::Event event{rt::EventType::TurnEnd};
  CHECK(chain.run(initial, {state, event}).text == "reasoning:again");
  chain.remove(id);
  CHECK(chain.size() == 1);
  CHECK(chain.run(initial, {state, event}).text == "exit:failed");
  chain.add([](const auto& value, auto next, const auto&) {
    next(value);
    next(value);
  });
  bool failed = false;
  try {
    chain.run(initial, {state, event});
  } catch (const std::logic_error&) {
    failed = true;
  }
  CHECK(failed);
  return ztest::finish("runtime_decision");
}
