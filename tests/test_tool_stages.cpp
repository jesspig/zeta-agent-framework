#include <atomic>
#include <future>
#include <thread>

#include "test_support.hpp"

using namespace ztest;
using namespace std::chrono_literals;

int main() {
  using B = PermissionBehavior;
  PermissionVerdict ask{B::Ask, "first"}, also{B::Ask, "last"};
  CHECK(evaluate_permission({}).behavior == B::Passthrough);
  CHECK(evaluate_permission({ask, also}).reason == "first");
  CHECK(stricter_of(ask, also).reason == "last");
  CHECK(evaluate_permission({ask, {B::Allow}}, true).behavior == B::Allow);
  CHECK(evaluate_permission({{B::Ask, "immune", true}}, true).behavior ==
        B::Ask);
  CHECK(evaluate_permission({{B::Deny}, {B::Allow}}, true).behavior == B::Deny);

  ToolRegistry registry;
  auto echo = from_plugin_tool("echo", "Echo",
                               [](const Value& input) { return input; });
  CHECK(echo.label == "Echo");
  echo.replaceable = true;
  auto registration = registry.register_tool(echo);
  CHECK(registration && registry.size() == 1);
  CHECK(registry.register_tool(echo).code == "TOOL_DUPLICATE");
  registration.dispose();
  CHECK(registry.size() == 0 && !registry.find_tool("echo"));
  auto hidden = echo;
  hidden.name = "hidden";
  hidden.exposure = ToolExposure::Hidden;
  echo.default_active = false;
  LoadoutOptions options;
  options.exposure_overrides["hidden"] = ToolExposure::Direct;
  options.active_overrides["hidden"] = true;
  auto loadout = prepare_loadout(
      {hidden, echo, codemode_tool_declaration(), tool_search_declaration()},
      options);
  CHECK(loadout.model_visible().empty());
  CHECK(loadout.by_namespace().at("builtin").size() == 2);
  CHECK(loadout.activate("hidden").model_visible().empty());
  CHECK(loadout.activate("echo").model_visible() ==
        std::vector<std::string>{"echo"});
  CHECK(loadout.model_visible().empty());

  ToolLeaseManager leases;
  CancellationToken parent;
  auto first = leases.acquire("one", {parent});
  auto left = leases.acquire("two");
  parent.cancel();
  CHECK(first.signal().cancelled() && !left.signal().cancelled());
  first.settle(ToolLeaseOutcome::Cancelled);
  first.settle(ToolLeaseOutcome::Completed);
  CHECK(first.outcome() == ToolLeaseOutcome::Cancelled);
  CHECK(leases.active_ids() == std::vector<std::string>{"two"});
  auto idle = std::async(std::launch::async, [&] { leases.wait_for_idle(); });
  CHECK(idle.wait_for(2ms) == std::future_status::timeout);
  CHECK(leases.close(1ms) == std::vector<std::string>{"two"});
  idle.get();
  CHECK(left.signal().cancelled() &&
        left.outcome() == ToolLeaseOutcome::Unknown);
  CHECK(leases.close().empty());
  TerminationController stop;
  stop.terminate();
  stop.terminate("later");
  CHECK(stop.reason() == "terminated" && stop.signal().cancelled());

  BatchContext ctx;
  std::vector<std::string> audits;
  ctx.audit = [&](const ToolAuditEvent& event) {
    audits.push_back(event.reason);
  };
  echo.input_schema = input_schema_from_parameters({{"q", "string", true}});
  CHECK(registry.register_tool(echo));
  ToolCallRequest q{"q1", "echo", Value::string(R"({"q":"ok"})")};
  auto prepared = registry.prepare_tool_call(q, {}, ctx);
  CHECK(std::get<PreparedToolCall>(prepared).args.find("q") != nullptr);
  CHECK(normalize_tool_args(Value::string("bad")).size() == 0);
  CHECK(normalize_tool_args(Value::string("[]")).size() == 0);
  CHECK(normalize_tool_args(Value::string(R"({},"x":1)")).size() == 0);
  ctx.before_tool_call.push_back([](const Value&, const CancellationToken&) {
    return Value::object({{"args", Value::object({{"q", Value::i64(7)}})}});
  });
  auto rejected = registry.prepare_tool_call(q, {}, ctx);
  CHECK(!std::get<NormalizedToolResult>(rejected).ok);
  CHECK(audits.at(0) == "TOOL_PREPARE_ERROR: TOOL_INPUT_TYPE: q");
  ctx.before_tool_call.clear();
  ctx.manager = [](std::string, Value, const CancellationToken&) {
    return Value::object(
        {{"block", Value::boolean(true)}, {"terminate", Value::boolean(true)}});
  };
  CHECK(std::get<NormalizedToolResult>(registry.prepare_tool_call(q, {}, ctx))
            .terminate);
  ctx.manager = {};
  CHECK(std::get<NormalizedToolResult>(
            registry.prepare_tool_call({"x", "missing"}, {}, ctx))
            .error_message == "TOOL_NOT_FOUND");
  CHECK(audits.size() == 3);

  ToolLeaseManager live;
  ctx.tool_leases = &live;
  auto run = [&](ToolDescriptor tool) {
    auto reg = registry.register_tool(tool);
    auto p = registry.prepare_tool_call({"x", tool.name}, {}, ctx);
    auto e = registry.execute_prepared_tool_call(std::get<PreparedToolCall>(p),
                                                 {}, ctx);
    reg.dispose();
    return e.result;
  };
  ToolDescriptor task;
  task.name = "task";
  task.retry = {3, 1ms};
  int count = 0;
  ToolExecuteContext captured;
  task.execute = [&](const Value&, const ToolExecuteContext& exec) {
    if (++count < 3) throw std::runtime_error("transient");
    captured = exec;
    exec.on_update(Value::string("early"));
    exec.terminate();
    return Value::string("好");
  };
  std::vector<Value> updates;
  ctx.on_update = [&](const ToolUpdate& update) {
    updates.push_back(update.partial_result);
  };
  ctx.max_output_chars = 3;
  auto retried = run(task);
  captured.on_update(Value::string("late"));
  CHECK(retried.ok && retried.terminate && count == 3 && updates.size() == 1);
  ctx.max_output_chars = 2;
  CHECK(run(task).error_code == "TOOL_OUTPUT_BUDGET_EXCEEDED");
  ctx.max_output_chars.reset();
  task.execute = [](const Value&, const auto&) { return Value{}; };
  CHECK(run(task).error_code == "TOOL_OUTPUT_MISSING");
  task.execute = [](const Value&, const auto&) {
    return Value::object({{"ok", Value::boolean(false)}});
  };
  CHECK(run(task).error_code == "TOOL_OUTPUT_ERROR");
  task.output_schema = std::vector<std::string>{};
  CHECK(run(task).error_code == "TOOL_OUTPUT_EXTRA_FIELD");
  task.timeout = 10ms;
  ctx.timeout_confirmation = 200ms;
  task.execute = [](const Value&, const ToolExecuteContext& exec) {
    while (!exec.signal.cancelled()) std::this_thread::yield();
    return Value{};
  };
  auto confirmed = run(task);
  CHECK(confirmed.error_code == "TOOL_TIMEOUT" &&
        confirmed.outcome == ToolLeaseOutcome::Cancelled);
  auto gate = std::make_shared<std::promise<void>>();
  auto done = std::make_shared<std::promise<void>>();
  auto attempts = std::make_shared<std::atomic<int>>(0);
  task.execute = [gate, done, attempts](const Value&,
                                        const ToolExecuteContext& exec) {
    ++*attempts;
    gate->get_future().wait();
    exec.on_update(Value::string("late"));
    done->set_value();
    return Value{};
  };
  ctx.timeout_confirmation = 1ms;
  auto unknown = run(task);
  CHECK(unknown.reconciliation && unknown.outcome == ToolLeaseOutcome::Unknown);
  CHECK(unknown.error_code == "TOOL_TIMEOUT_UNKNOWN" &&
        live.active_count() == 0);
  gate->set_value();
  done->get_future().wait();
  CHECK(*attempts == 1 && updates.size() == 2);

  std::vector<std::string> trace;
  ToolDescriptor chain;
  chain.name = "chain";
  chain.prepare_arguments = [&](Value input) {
    trace.push_back("prepare");
    return input;
  };
  chain.execute = [&](const Value&, const ToolExecuteContext&) {
    trace.push_back("execute");
    return Value::object({{"structuredContent", Value::boolean(true)}});
  };
  bool cleanup_failure = false;
  chain.cleanup = [&](const ToolCleanupContext& cleanup) {
    trace.push_back("cleanup");
    if (cleanup_failure) throw std::runtime_error("cleanup");
    CHECK(cleanup.output == Value::string("after"));
  };
  CHECK(registry.register_tool(chain));
  BatchContext hooks;
  hooks.before_tool_call.push_back([&](const auto&, const auto&) {
    trace.push_back("before");
    return Value{};
  });
  hooks.after_tool_call.push_back([&](const auto&, const auto&) {
    trace.push_back("after");
    return Value::object({{"content", Value::string("after")},
                          {"usage", Value::i64(3)},
                          {"details", Value::boolean(true)},
                          {"terminate", Value::boolean(true)}});
  });
  hooks.publisher = [&](const auto& result) {
    trace.push_back("publish");
    return result;
  };
  hooks.completion_sink = [&](const auto&) { trace.push_back("sink"); };
  ToolCallRequest request{"id", "chain"};
  auto nested = registry.run_tool_call(request, {}, hooks);
  CHECK(nested.ok && nested.terminate && nested.structured_content.is_null());
  CHECK(nested.details == Value::boolean(true) &&
        nested.usage == Value::i64(3));
  CHECK(!nested.message && nested.output == Value::string("after"));
  CHECK((trace == std::vector<std::string>{"prepare", "before", "execute",
                                           "after", "cleanup", "publish"}));
  cleanup_failure = true;
  CHECK(registry.execute(request, {}).error_code == "TOOL_CLEANUP_FAILED");
  hooks.after_tool_call.push_back([](const auto&, const auto&) -> Value {
    throw std::runtime_error("no");
  });
  CHECK(registry.execute_call(request, {}, hooks).error_code ==
        "TOOL_FINALIZE_ERROR");
  hooks.publisher = [](const auto&) -> NormalizedToolResult {
    throw std::runtime_error("drop");
  };
  CHECK(registry.run_tool_call(request, {}, hooks).error_code ==
        "TOOL_PUBLISH_ERROR");

  BatchContext batch;
  auto release = std::make_shared<std::promise<void>>();
  auto wait = release->get_future().share();
  ToolDescriptor slow;
  slow.name = "slow";
  slow.execution_mode = ToolExecutionMode::Sequential;
  slow.execute = [wait](const Value&, const auto&) {
    return Value::boolean(wait.wait_for(3s) == std::future_status::ready);
  };
  CHECK(registry.register_tool(slow));
  ToolCallRequest a{"a", "slow"},
      b{"b", "echo", Value::object({{"q", Value::string("fast")}})};
  CHECK(registry.resolve_tool_execution_mode({a, b}, batch) ==
        ToolExecutionMode::Sequential);
  batch.tool_execution = ToolExecutionMode::Parallel;
  std::vector<std::string> completed;
  batch.completion_sink = [&](const auto& result) {
    completed.push_back(result.call_id);
    if (result.call_id == "b") release->set_value();
  };
  auto output = registry.execute_batch({a, b}, {}, batch);
  CHECK((completed == std::vector<std::string>{"b", "a"}));
  CHECK(output.at(0).call_id == "a" &&
        output.at(0).output == Value::boolean(true));
  CHECK(output.at(1).message->find("content")->is_object());
  batch.completion_sink = {};
  batch.max_tool_calls = 1;
  CHECK(registry.execute_batch({b, a}, {}, batch).at(1).error_code ==
        "TOOL_CALL_BUDGET_EXCEEDED");
  batch.max_tool_calls.reset();
  a.depends_on = {"b"};
  auto wave = registry.execute_conditional_batch({a, b}, {}, batch);
  CHECK(wave.at(0).ok && wave.at(0).call_id == "a");
  CHECK(registry.execute_conditional_batch({a}).front().error_code ==
        "TOOL_DEPENDENCY_UNSATISFIED");
  b.depends_on = {"a"};
  auto cycle = registry.execute_conditional_batch({a, b});
  CHECK(!cycle.at(0).ok && !cycle.at(1).ok);
  TerminationController controller;
  batch.controller = &controller;
  batch.after_tool_call.push_back([](const Value&, const auto&) {
    return Value::object({{"terminate", Value::boolean(true)}});
  });
  a.depends_on.clear();
  CHECK(!should_terminate_tool_batch({}));
  auto all = registry.execute_conditional_batch({b, a}, {}, batch);
  CHECK(should_terminate_tool_batch(all) && all.front().output.is_object());
  CHECK(controller.reason() == "all-terminated");
  CHECK(registry.execute_conditional_batch({a}, {}, batch)[0].error_code ==
        "BATCH_TERMINATED");
  auto delta =
      declare_tool_changes({"gone"}, {"write", "edit", "write"}, "sys");
  CHECK(delta.tools_added.size() == 2 && delta.tools_removed.at(0) == "gone");
  CHECK(delta.messages.at(0) == "sys\ntools: edit, write");

  ToolDescriptor detailed;
  detailed.name = "detailed";
  detailed.execute_detailed = [](const std::string& id, const Value&,
                                 const CancellationToken&,
                                 const std::function<void(Value)>& update) {
    update(Value::string(id));
    AgentToolResult result;
    result.content = Value::string("done");
    result.details = Value::i64(4);
    result.structured_content = Value::boolean(true);
    result.usage = Value::i64(5);
    result.terminate = true;
    return result;
  };
  CHECK(registry.register_tool(detailed));
  BatchContext detail_ctx;
  bool flushed = false;
  int elapsed = 0;
  detail_ctx.clock = [&] {
    elapsed += 5;
    return elapsed;
  };
  detail_ctx.on_update_async = [&](const ToolUpdate& u) {
    return std::async(std::launch::deferred, [&, value = u.partial_result] {
      flushed = value == Value::string("det");
      elapsed += 20;
    });
  };
  auto detail = registry.execute_call({"det", "detailed"}, {}, detail_ctx);
  CHECK(detail.ok && detail.terminate && detail.duration_ms == 5 && flushed);
  CHECK(detail.usage == Value::i64(5) && detail.details == Value::i64(4));
  CHECK(detail.structured_content == Value::boolean(true) &&
        detail.output == Value::string("done"));

  CHECK(registry.execute(q, {}).ok);
  CHECK(registry.execute({"typed", "echo"}, {}).error_code ==
        "TOOL_PREPARE_ERROR");
  BatchContext never;
  never.tool_leases = &leases;
  CHECK(registry.execute_conditional_batch({q}, {}, never).at(0).error_code ==
        "TOOL_BATCH_REJECTED");
  ToolLeaseManager exception_leases;
  BatchContext exceptional;
  exceptional.tool_leases = &exception_leases;
  exceptional.clock = []() -> double { throw std::runtime_error("clock"); };
  CHECK(registry.execute_conditional_batch({q}, {}, exceptional)
            .at(0)
            .error_code == "TOOL_BATCH_REJECTED");
  CHECK(exception_leases.active_count() == 0);
  auto array =
      from_plugin_tool("array", "", [](const Value& input) { return input; });
  array.input_schema = normalize_tool_args(Value::string(
      R"({"properties":{"x":{"type":"array","items":{"type":"number"}}},"required":["x"]})"));
  CHECK(registry.register_tool(array));
  CHECK(registry
            .execute_call(
                {"1", "array", Value::string(R"({"x":[1,2],"extra":1})")})
            .ok);
  CHECK_CONTAINS(
      registry.execute_call({"1", "array", Value::string(R"({"x":[false]})")})
          .error_message,
      "TOOL_INPUT_TYPE");
  auto whitelist = echo;
  whitelist.name = "whitelist";
  whitelist.input_schema = Value::array({Value::string("x")});
  CHECK(registry.register_tool(whitelist));
  CHECK(registry.execute_call({"1", "whitelist", Value::string("bad")}).ok);
  CHECK_CONTAINS(
      registry.execute_call({"1", "whitelist", b.arguments}).error_message,
      "TOOL_INPUT_EXTRA_FIELD");
  auto mixed = registry.execute_conditional_batch({{"1", "detailed"}, q});
  CHECK(mixed.at(0).terminate && !should_terminate_tool_batch(mixed));
  CHECK(registry
            .execute_conditional_batch(
                {{"b", "bad"}, {"a", "echo", q.arguments, {}, {"b"}}})
            .at(1)
            .error_code == "TOOL_DEPENDENCY_UNSATISFIED");

  trace.clear();
  cleanup_failure = false;
  hooks.after_tool_call.pop_back();
  hooks.publisher = [&](const auto& result) {
    trace.push_back("publish");
    return result;
  };
  hooks.tool_execution = ToolExecutionMode::Sequential;
  auto ordered = registry.execute_batch({request, request}, {}, hooks);
  CHECK(ordered[0].ok && ordered[1].ok);
  CHECK((trace == std::vector<std::string>{
                      "prepare", "before", "execute", "after", "cleanup",
                      "publish", "sink", "prepare", "before", "execute",
                      "after", "cleanup", "publish", "sink"}));
  hooks.manager = [](std::string, Value, const CancellationToken&) -> Value {
    throw std::runtime_error("policy");
  };
  CHECK(registry.execute_batch({request}, {}, hooks)[0].error_code ==
        "TOOL_PREPARE_ERROR");
  auto preset = NormalizedToolResult{};
  preset.message = Value::string("original");
  preset.call_id = "preserved";
  CHECK(create_tool_result_message(q, preset).call_id == "preserved");
  auto model = echo;
  model.exposure = ToolExposure::ModelOnly;
  options.active_overrides[model.name] = true;
  CHECK(prepare_loadout({model}, options).model_visible().size() == 1);
  CHECK(normalize_tool_args(Value::string(R"({"q":"a}b"})")).size() == 1);
  CHECK(normalize_tool_args(Value::string(R"({"q":1},"other":{})")).size() ==
        0);
  return finish("test_tool_stages");
}
