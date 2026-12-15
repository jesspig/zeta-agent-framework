// AC-01: echo model end to end, multi-round order, tool result reflux.
#include "test_support.hpp"

using namespace ztest;

namespace {
std::shared_ptr<ToolRegistry> make_upper_registry(int& executions) {
  auto tools = std::make_shared<ToolRegistry>();
  ToolDescriptor d;
  d.name = "upper";
  d.description = "uppercases text";
  d.arguments = zeta::framework::Contract("upper-args", 1)
                    .field("text", zeta::framework::FieldType::String, true);
  auto r = tools->register_tool(d, [&executions](const Value& args,
                                const CancellationToken&) {
    ++executions;
    std::string text;
    if (const auto* v = args.find("text")) {
      if (const auto* s = v->as_string()) text = *s;
    }
    for (auto& c : text) {
      if (c >= 'a' && c <= 'z') c = static_cast<char>(c - 'a' + 'A');
    }
    return ToolHandlerResult::success(Value::string(text));
  });
  CHECK(r.accepted);
  return tools;
}
}  // namespace

int main() {
  CancellationToken token;

  // Single echo round.
  {
    auto model = std::make_shared<EchoModel>();
    auto session = Session::create(
        "s1", SessionOptions{}, SessionDeps{model, nullptr, nullptr});
    CHECK(session.ok());
    CHECK(session.value != nullptr);
    CHECK((*session.value)->submit_prompt("hello").ok());
    RunResult run = (*session.value)->run_until_idle(token);
    CHECK(run.status == RunStatus::Finished);
    CHECK(run.turns == 1);
    auto history = (*session.value)->history();
    CHECK(history.size() == 2);
    if (history.size() == 2) {
      CHECK(history[0].role == Role::User);
      CHECK(history[0].content == "hello");
      CHECK(history[1].role == Role::Assistant);
      CHECK(history[1].content == "echo:hello");
    }
  }

  // Two prompts keep FIFO order: echo of the first completes before the
  // second prompt is appended.
  {
    auto model = std::make_shared<EchoModel>();
    auto session = Session::create(
        "s2", SessionOptions{}, SessionDeps{model, nullptr, nullptr});
    CHECK(session.ok());
    CHECK((*session.value)->submit_prompt("one").ok());
    CHECK((*session.value)->submit_prompt("two").ok());
    RunResult run = (*session.value)->run_until_idle(token);
    CHECK(run.status == RunStatus::Finished);
    CHECK(model->calls == 2);
    auto history = (*session.value)->history();
    int user_one = history_index(history, Role::User, "one");
    int echo_one = history_index(history, Role::Assistant, "echo:one");
    int user_two = history_index(history, Role::User, "two");
    int echo_two = history_index(history, Role::Assistant, "echo:two");
    CHECK(user_one >= 0 && echo_one > user_one);
    CHECK(user_two > echo_one && echo_two > user_two);
    CHECK((*session.value)->pending_count() == 0);
    // A second run with an empty inbox is Idle, not an error.
    RunResult again = (*session.value)->run_until_idle(token);
    CHECK(again.status == RunStatus::Idle);
    CHECK(model->calls == 2);
  }

  // Tool call round trip: the normalized tool result is appended and the
  // next model turn observes it.
  {
    int executions = 0;
    auto tools = make_upper_registry(executions);
    auto model = std::make_shared<EchoModel>();
    auto session = Session::create(
        "s3", SessionOptions{}, SessionDeps{model, tools, nullptr});
    CHECK(session.ok());
    CHECK((*session.value)->submit_prompt("call:upper:abc").ok());
    RunResult run = (*session.value)->run_until_idle(token);
    CHECK(run.status == RunStatus::Finished);
    CHECK(run.turns == 2);
    CHECK(executions == 1);
    auto history = (*session.value)->history();
    int tool_at = history_index(history, Role::Tool, "ABC");
    CHECK(tool_at >= 0);
    if (tool_at >= 0) {
      CHECK(history[tool_at].tool_name == "upper");
      CHECK(!history[tool_at].tool_call_id.empty());
    }
    CHECK(history_contains(history, Role::Assistant, "saw-tool:ABC"));
    CHECK(model->seen.size() == 2);
    if (model->seen.size() == 2) {
      CHECK(history_contains(model->seen[1], Role::Tool, "ABC"));
    }
  }

  // Unfinished text turns are bounded by max_turns and fail closed.
  {
    std::vector<ModelTurn> script;
    for (int i = 0; i < 10; ++i) {
      script.push_back(ModelTurn{"chunk", {}, false});
    }
    auto model = std::make_shared<ScriptedModel>(script);
    SessionOptions options;
    options.max_turns = 3;
    auto session = Session::create(
        "s4", options, SessionDeps{model, nullptr, nullptr});
    CHECK(session.ok());
    CHECK((*session.value)->submit_prompt("stream").ok());
    RunResult run = (*session.value)->run_until_idle(token);
    CHECK(run.status == RunStatus::Failed);
    CHECK(run.error.code == kAgentStateError);
    CHECK(run.turns == 3);
    CHECK(model->calls == 3);
  }


  // A throwing tool surfaces as a structured tool message the model
  // sees on its next turn, and the run still finishes.
  {
    auto tools = std::make_shared<ToolRegistry>();
    ToolDescriptor d;
    d.name = "explode";
    d.arguments = zeta::framework::Contract("explode-args", 1)
                      .field("text", zeta::framework::FieldType::String, true);
    auto reg = tools->register_tool(
        d, [](const Value&, const CancellationToken&) -> ToolHandlerResult {
          throw std::runtime_error("kaboom");
        });
    CHECK(reg.accepted);
    auto model = std::make_shared<EchoModel>();
    auto session = Session::create(
        "s5", SessionOptions{}, SessionDeps{model, tools, nullptr});
    CHECK(session.ok());
    CHECK((*session.value)->submit_prompt("call:explode:x").ok());
    RunResult run = (*session.value)->run_until_idle(token);
    CHECK(run.status == RunStatus::Finished);
    auto history = (*session.value)->history();
    CHECK(history_contains(history, Role::Tool, "kaboom"));
    CHECK(history_contains(history, Role::Assistant, "saw-tool:"));
    CHECK(history_contains(history, Role::Assistant, kToolError));
  }

  // Validation failure inside the loop: the handler never runs, the
  // structured error goes back to the model, and the model recovers.
  {
    int executions = 0;
    auto tools = make_upper_registry(executions);
    ToolCallRequest bad;
    bad.id = "bad-1";
    bad.name = "upper";
    bad.arguments = Value::object({});  // missing required text
    std::vector<ModelTurn> script = {
        ModelTurn{"", {bad}, false},
        ModelTurn{"recovered", {}, true},
    };
    auto model = std::make_shared<ScriptedModel>(script);
    auto session = Session::create(
        "s6", SessionOptions{}, SessionDeps{model, tools, nullptr});
    CHECK(session.ok());
    CHECK((*session.value)->submit_prompt("go").ok());
    RunResult run = (*session.value)->run_until_idle(token);
    CHECK(run.status == RunStatus::Finished);
    CHECK(executions == 0);
    auto history = (*session.value)->history();
    CHECK(history_contains(history, Role::Tool, kToolError));
    CHECK(history_contains(history, Role::Tool, "text"));
    CHECK(history_contains(history, Role::Assistant, "recovered"));
    CHECK(model->seen.size() == 2);
    if (model->seen.size() == 2) {
      CHECK(history_contains(model->seen[1], Role::Tool, "text"));
    }
  }

  return ztest::finish("test_echo_loop");
}