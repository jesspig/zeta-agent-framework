#include "test_support.hpp"
#include "zeta/agent_framework/loop.hpp"

using namespace ztest;
namespace rt = zeta::agent_framework::runtime;

namespace {
void parallel_round() {
  auto tools = std::make_shared<ToolRegistry>();
  std::promise<void> released;
  auto ready = released.get_future();
  ToolDescriptor slow;
  slow.name = "slow";
  slow.execute = [&](const Value&, const ToolExecuteContext&) {
    return Value::string(ready.wait_for(std::chrono::seconds(2)) ==
                                 std::future_status::ready
                             ? "after"
                             : "timeout");
  };
  ToolDescriptor fast;
  fast.name = "fast";
  fast.execute = [](const Value&, const ToolExecuteContext&) {
    return Value::string("first");
  };
  CHECK(tools->register_tool(slow));
  CHECK(tools->register_tool(fast));
  auto model = std::make_shared<ScriptedModel>(std::vector<ModelTurn>{
      {"", {{"a", "slow"}, {"b", "fast"}}, false}, {"done", {}, true}});
  auto created = Session::create("batch", {}, {model, tools, {}});
  auto& session = **created.value;
  std::vector<std::string> completed;
  session.subscribe([&](const AgentEvent& event) {
    if (event.kind != EventKind::ToolResultNormalized) return;
    completed.push_back(event.tool_call_id);
    if (event.tool_call_id == "b") released.set_value();
  });
  CHECK(session.submit_prompt("work"));
  CHECK(session.run_until_idle({}).turns == 2);
  CHECK((completed == std::vector<std::string>{"b", "a"}));
  const auto& messages = model->seen.at(1);
  CHECK(messages.size() == 4);
  CHECK(messages.at(1).tool_calls.size() == 2);
  CHECK(messages.at(2).content == "after");
  CHECK(messages.back().tool_call_id == "b");
}

void streaming_round() {
  struct StreamModel final : IModel {
    ModelResult next_turn(const ModelContext& ctx,
                          const CancellationToken&) override {
      ctx.on_partial("one");
      ctx.on_partial("one two");
      return ModelResult::success({"one two", {{"id", "report"}}, false});
    }
  };
  auto tools = std::make_shared<ToolRegistry>();
  ToolDescriptor report;
  report.name = "report";
  std::vector<std::string> trace;
  report.execute = [&](const Value&, const ToolExecuteContext& ctx) {
    ctx.on_update(Value::string("progress"));
    trace.push_back("return");
    ctx.terminate();
    return Value::string("result");
  };
  CHECK(tools->register_tool(report));
  SessionDeps deps{std::make_shared<StreamModel>(), tools, {}};
  deps.on_event = [&](const rt::Event& e) {
    using enum rt::EventType;
    if (e.type == MessageUpdate)
      trace.push_back(*e.message.content.as_string());
    if (e.type == ToolExecutionUpdate) {
      if (!e.args || !e.args->is_object() || e.tool_call_id != "id")
        trace.push_back("missing call context");
      trace.push_back(*e.partial_result.as_string());
    }
    if (e.type == ToolExecutionEnd) trace.push_back(*e.result.as_string());
    if (e.type == AgentEnd) trace.push_back("end");
  };
  deps.batch.manager = [&](std::string phase, Value, const CancellationToken&) {
    trace.push_back(phase);
    return Value{};
  };
  auto session = Session::create("stream", {}, std::move(deps));
  CHECK((*session.value)->submit_prompt("start"));
  CHECK((*session.value)->run_until_idle({}).turns == 1);
  CHECK((trace == std::vector<std::string>{"one", "one two", "beforeToolCall",
                                           "progress", "return",
                                           "afterToolCall", "result", "end"}));
  CHECK((*session.value)->history().size() == 3);
}

void turn_decisions() {
  auto model = std::make_shared<EchoModel>();
  SessionDeps deps{model, {}, {}};
  deps.waterfall = std::make_shared<rt::DecisionWaterfall>();
  std::vector<std::size_t> lengths;
  deps.waterfall->add(
      [&](const rt::Decision&, auto next, const rt::DecisionContext& ctx) {
        lengths.push_back(ctx.state.messages.size());
        next(rt::Decision{lengths.size() == 1 ? rt::DecisionKind::Reasoning
                                              : rt::DecisionKind::Exit});
      });
  auto created = Session::create("decisions", {}, deps);
  auto& session = **created.value;
  CHECK(session.submit_decision(Decision::reject("retry")));
  CHECK(session.run_until_idle({}).turns == 2);
  CHECK((lengths == std::vector<std::size_t>{2, 3}));
  CHECK(session.history().back().content ==
        "done:saw-decision:rejected: retry");
}

void compact_restore() {
  auto tools = std::make_shared<ToolRegistry>();
  ToolDescriptor tool;
  tool.name = "lookup";
  tool.execute = [](const Value&, const ToolExecuteContext&) {
    return Value::object({{"result", Value::i64(7)}});
  };
  CHECK(tools->register_tool(tool));
  auto model = std::make_shared<EchoModel>();
  SessionOptions options;
  auto& policy = options.compaction.emplace();
  policy.budget = {100, 20};
  policy.count_tokens = [](const auto&) { return 30; };
  SessionDeps deps{model, tools, {}};
  std::vector<std::string> trace;
  policy.persist = [&](const Lineage& lineage) {
    trace.push_back("persist-" + std::to_string(lineage.size()));
    return AgentStatus::success();
  };
  deps.on_event = [&](const rt::Event& event) {
    if (event.type == rt::EventType::AgentEnd) trace.push_back("end");
  };
  auto session = Session::create("compact", options, deps);
  CHECK((*session.value)->submit_prompt("call:lookup:first"));
  CHECK((*session.value)->run_until_idle({}).turns == 2);
  CHECK(model->seen.at(1).back().structured_content.has_value());
  CHECK((*session.value)->submit_prompt("call:lookup:next"));
  auto snapshot = (*session.value)->snapshot();
  CHECK(snapshot.ok());
  auto restored = Session::restore(*snapshot.value, options, deps);
  CHECK(restored.ok());
  CHECK((*restored.value)->run_until_idle({}).turns == 2);
  CHECK_CONTAINS(model->seen.at(2).front().content, "workspace:///");
  CHECK((*restored.value)->stats().compressions == 2);
  CHECK((*restored.value)->stats().turns == 4);
  CHECK((trace ==
         std::vector<std::string>{"persist-1", "end", "persist-2", "end"}));
}

void approval_and_cancel() {
  auto tools = std::make_shared<ToolRegistry>();
  ToolDescriptor guarded;
  guarded.name = "guarded";
  guarded.requires_approval = true;
  std::atomic<int> executions{0};
  guarded.execute = [&](const Value&, const ToolExecuteContext&) {
    ++executions;
    return Value::string("unexpected");
  };
  CHECK(tools->register_tool(guarded));
  auto model = std::make_shared<ScriptedModel>(std::vector<ModelTurn>{
      {"", {{"a", "guarded"}, {"b", "missing"}, {"c", "guarded"}}, false},
      {"corrected", {}, true}});
  SessionDeps deps{model, tools, {}};
  deps.decision = [](const ToolCallRequest& call, const ToolDescriptor&) {
    if (call.id == "a") return Decision::reject("refused");
    throw std::runtime_error("approval failed");
  };
  deps.batch.manager = [](auto, auto, auto&) {
    return Value::object({{"block", Value::boolean(false)}});
  };
  auto created = Session::create("deny", {}, deps);
  CHECK((*created.value)->submit_prompt("go"));
  CHECK((*created.value)->run_until_idle({}).turns == 2);
  CHECK(executions == 0);
  const auto& seen = model->seen.at(1);
  CHECK(history_contains(seen, Role::Tool, "refused"));
  CHECK(history_contains(seen, Role::Tool, "TOOL_NOT_FOUND"));
  CHECK(history_contains(seen, Role::Tool, "approval failed"));
  CHECK(seen.at(4).is_error && seen.at(5).is_error && seen.at(6).is_error);
  CancellationToken token;
  deps.model = std::make_shared<EchoModel>();
  deps.decision = [&](auto&, auto&) {
    token.cancel();
    return Decision::approve();
  };
  auto interrupted = Session::create("cancel", {}, deps);
  auto& session = **interrupted.value;
  CHECK(session.submit_prompt("call:guarded:test"));
  CHECK(session.submit_prompt("later"));
  CHECK(session.run_until_idle(token).status == RunStatus::Cancelled);
  CHECK(session.pending_count() == 1);
  CHECK(executions == 0);
  CHECK(!history_contains(session.history(), Role::Tool, "cancelled"));
  CHECK(session.run_until_idle({}).ok());
  CHECK(session.history().back().content == "echo:later");
}

void plugin_manager_round() {
  auto tools = std::make_shared<ToolRegistry>();
  int executions = 0;
  ToolDescriptor tool;
  tool.name = "controlled";
  tool.execute = [&](auto&, auto&) {
    ++executions;
    return Value::string("accepted");
  };
  CHECK(tools->register_tool(tool));
  AgentPluginManager manager;
  int checks_run = 0;
  auto revoke = manager.add_hook("beforeToolCall",
      [&](const Value&, const CancellationToken&) -> std::optional<Value> {
        ++checks_run;
        throw std::runtime_error("strict rejection");
      });
  auto model = std::make_shared<EchoModel>();
  SessionDeps deps{model, tools, {}};
  deps.batch.manager = [&](std::string phase, Value input, const CancellationToken& token) {
    return manager.run(phase, std::move(input), token);
  };
  auto created = Session::create("strict-hook", {}, deps);
  CHECK(created.ok());
  if (!created.ok()) return;
  auto& session = **created.value;
  CHECK(session.submit_prompt("call:controlled:test"));
  CHECK(session.run_until_idle({}).turns == 2);
  CHECK(checks_run == 1 && executions == 0);
  CHECK(model->seen.size() == 2 && !model->seen[1].empty() && model->seen[1].back().is_error);
  revoke();
  CHECK(session.submit_prompt("call:controlled:test"));
  CHECK(session.run_until_idle({}).turns == 2);
  CHECK(checks_run == 1 && executions == 1);
  CHECK(model->seen.size() == 4 && !model->seen.back().empty() && !model->seen.back().back().is_error);
}

void manager_failures() {
  auto tools = std::make_shared<ToolRegistry>();
  int runs = 0;
  ToolDescriptor d;
  d.name = "safe";
  d.execute = [&](auto&, auto&) {
    ++runs;
    return Value::string("ok");
  };
  CHECK(tools->register_tool(d));
  for (std::string phase : {"beforeToolCall", "afterToolCall", "publish"}) {
    auto model = std::make_shared<EchoModel>();
    SessionDeps deps{model, tools, {}};
    deps.batch.manager = [&](std::string name, Value,
                             const CancellationToken&) {
      if (name == phase) throw std::runtime_error("hook failure");
      return Value{};
    };
    deps.batch.publisher = [&](const NormalizedToolResult& result) {
      if (phase == "publish") throw std::runtime_error("publish failure");
      return result;
    };
    int failures = 0;
    deps.on_event = [&](const rt::Event& event) {
      if (event.type == rt::EventType::ToolExecutionEnd && event.is_error)
        ++failures;
    };
    auto created = Session::create("errors", {}, deps);
    CHECK((*created.value)->submit_prompt("call:safe:x"));
    CHECK((*created.value)->run_until_idle({}).turns == 2);
    CHECK(failures == 1);
    CHECK(model->seen.at(1).back().is_error);
    CHECK_CONTAINS(model->seen.at(1).back().content, "failure");
    if (phase == "beforeToolCall") CHECK(runs == 0);
  }
  CHECK(runs == 2);
}
}  // namespace

int main() {
  parallel_round();
  streaming_round();
  turn_decisions();
  compact_restore();
  approval_and_cancel();
  manager_failures();
  plugin_manager_round();
  return ztest::finish("test_session_bridge");
}
