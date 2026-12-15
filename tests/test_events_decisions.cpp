// IF-01 remainder: event subscription order and the decision surface
// (approval approve / reject / modify, fail-closed default, reflux).
#include "test_support.hpp"

using namespace ztest;

namespace {
std::shared_ptr<ToolRegistry> make_registry(int& executions,
                                            bool guarded) {
  auto tools = std::make_shared<ToolRegistry>();
  ToolDescriptor d;
  d.name = "worker";
  d.arguments = zeta::framework::Contract("worker-args", 1)
                    .field("text", zeta::framework::FieldType::String, true);
  d.requires_approval = guarded;
  auto r = tools->register_tool(d, [&executions](const Value& args,
                                const CancellationToken&) {
    ++executions;
    std::string text;
    if (const auto* v = args.find("text")) {
      if (const auto* s = v->as_string()) text = *s;
    }
    return ToolHandlerResult::success(Value::string("worked:" + text));
  });
  CHECK(r.accepted);
  return tools;
}

std::vector<EventKind> kinds_of(const std::vector<AgentEvent>& events) {
  std::vector<EventKind> kinds;
  for (const auto& e : events) kinds.push_back(e.kind);
  return kinds;
}
}  // namespace

int main() {
  CancellationToken token;

  // Event order across a tool round trip.
  {
    int executions = 0;
    auto tools = make_registry(executions, false);
    auto model = std::make_shared<EchoModel>();
    auto session = Session::create(
        "e1", SessionOptions{}, SessionDeps{model, tools, nullptr});
    CHECK(session.ok());
    std::vector<AgentEvent> events;
    auto sub = (*session.value)->subscribe(
        [&events](const AgentEvent& e) { events.push_back(e); });
    CHECK((*session.value)->submit_prompt("call:worker:job").ok());
    CHECK((*session.value)->run_until_idle(token).status ==
          RunStatus::Finished);
    auto got = kinds_of(events);
    std::vector<EventKind> want = {
        EventKind::TurnStarted, EventKind::ToolCallRequested,
        EventKind::ToolResultNormalized, EventKind::TurnStarted,
        EventKind::AssistantText, EventKind::RunFinished};
    CHECK(got == want);
    CHECK(!events.empty());
    if (!events.empty()) CHECK(events[0].session_id == "e1");
    CHECK(executions == 1);

    // Unsubscribed handlers stop receiving events.
    CHECK((*session.value)->unsubscribe(sub));
    CHECK(!(*session.value)->unsubscribe(sub));
    CHECK(!(*session.value)->unsubscribe(99999));
    const std::size_t before = events.size();
    CHECK((*session.value)->submit_prompt("again").ok());
    CHECK((*session.value)->run_until_idle(token).status ==
          RunStatus::Finished);
    CHECK(events.size() == before);
  }

  // Approval approved: the decision is recorded and the tool runs.
  {
    int executions = 0;
    auto tools = make_registry(executions, true);
    auto model = std::make_shared<EchoModel>();
    std::string approved_tool;
    DecisionFn decide = [&approved_tool](const ToolCallRequest& call,
                                         const ToolDescriptor& d) {
      approved_tool = call.name + ":" + d.name;
      return Decision::approve();
    };
    auto session = Session::create(
        "e2", SessionOptions{}, SessionDeps{model, tools, decide});
    CHECK(session.ok());
    std::vector<AgentEvent> events;
    CHECK((*session.value)->subscribe(
              [&events](const AgentEvent& e) { events.push_back(e); }) != 0);
    CHECK((*session.value)->submit_prompt("call:worker:job").ok());
    CHECK((*session.value)->run_until_idle(token).status ==
          RunStatus::Finished);
    CHECK(executions == 1);
    CHECK(approved_tool == "worker:worker");
    auto history = (*session.value)->history();
    CHECK(history_contains(history, Role::Decision, "approved"));
    bool saw_decision_event = false;
    for (const auto& e : events) {
      if (e.kind == EventKind::DecisionRecorded) saw_decision_event = true;
    }
    CHECK(saw_decision_event);
    CHECK(history_contains(history, Role::Assistant, "saw-tool:worked:job"));
  }

  // Approval rejected: the handler never runs and the model receives the
  // structured refusal so it can correct course.
  {
    int executions = 0;
    auto tools = make_registry(executions, true);
    auto model = std::make_shared<EchoModel>();
    DecisionFn decide = [](const ToolCallRequest&, const ToolDescriptor&) {
      return Decision::reject("not allowed");
    };
    auto session = Session::create(
        "e3", SessionOptions{}, SessionDeps{model, tools, decide});
    CHECK(session.ok());
    std::vector<AgentEvent> events;
    CHECK((*session.value)->subscribe(
              [&events](const AgentEvent& e) { events.push_back(e); }) != 0);
    CHECK((*session.value)->submit_prompt("call:worker:job").ok());
    CHECK((*session.value)->run_until_idle(token).status ==
          RunStatus::Finished);
    CHECK(executions == 0);
    auto history = (*session.value)->history();
    CHECK(history_contains(history, Role::Decision, "not allowed"));
    CHECK(history_contains(history, Role::Tool, kToolError));
    CHECK(history_contains(history, Role::Tool, "not allowed"));
    bool saw_validation_event = false;
    for (const auto& e : events) {
      if (e.kind == EventKind::ToolValidationFailed) {
        saw_validation_event = true;
      }
    }
    CHECK(saw_validation_event);
  }

  // Approval modified: the replacement arguments are validated and run.
  {
    int executions = 0;
    auto tools = make_registry(executions, true);
    auto model = std::make_shared<EchoModel>();
    DecisionFn decide = [](const ToolCallRequest&, const ToolDescriptor&) {
      return Decision::modify(
          Value::object({{"text", Value::string("changed")}}), "rewritten");
    };
    auto session = Session::create(
        "e4", SessionOptions{}, SessionDeps{model, tools, decide});
    CHECK(session.ok());
    CHECK((*session.value)->submit_prompt("call:worker:orig").ok());
    CHECK((*session.value)->run_until_idle(token).status ==
          RunStatus::Finished);
    CHECK(executions == 1);
    CHECK(history_contains((*session.value)->history(), Role::Tool,
                           "worked:changed"));
  }

  // Guarded tool with no decision source fails closed.
  {
    int executions = 0;
    auto tools = make_registry(executions, true);
    auto model = std::make_shared<EchoModel>();
    auto session = Session::create(
        "e5", SessionOptions{}, SessionDeps{model, tools, nullptr});
    CHECK(session.ok());
    CHECK((*session.value)->submit_prompt("call:worker:job").ok());
    CHECK((*session.value)->run_until_idle(token).status ==
          RunStatus::Finished);
    CHECK(executions == 0);
    CHECK(history_contains((*session.value)->history(), Role::Tool,
                           "no decision source"));
  }

  // Standalone inbox decision: recorded, then the model reacts to it.
  {
    auto model = std::make_shared<EchoModel>();
    auto session = Session::create(
        "e6", SessionOptions{}, SessionDeps{model, nullptr, nullptr});
    CHECK(session.ok());
    CHECK((*session.value)->submit_prompt("hello").ok());
    CHECK((*session.value)
              ->submit_decision(Decision::reject("stop-that"))
              .ok());
    CHECK((*session.value)->run_until_idle(token).status ==
          RunStatus::Finished);
    auto history = (*session.value)->history();
    CHECK(history_contains(history, Role::Decision, "stop-that"));
    CHECK(history_contains(history, Role::Assistant, "saw-decision:"));
    CHECK(history_contains(history, Role::Assistant, "stop-that"));
  }

  return ztest::finish("test_events_decisions");
}
