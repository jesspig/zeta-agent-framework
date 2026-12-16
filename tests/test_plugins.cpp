#include <zeta/runtime/json.hpp>

#include "test_support.hpp"
#include "zeta/agent_framework/isolated_plugin.hpp"
using namespace zeta::agent_framework;
HookFn append(std::string s) {
  return [s](const Value& v, const CancellationToken&) {
    return Value::string(*v.as_string() + s);
  };
}
template <class F>
bool throws_message(F f, std::string message) {
  try {
    f();
  } catch (const std::exception& e) {
    return std::string(e.what()).find(message) != std::string::npos;
  }
  return false;
}
namespace {

void hook_order() {
  HookChain c;
  c.add(append("c"), 1, "c", {"a", "b"});
  c.add(append("b"), 200, "b");
  c.add(append("a"), {}, "plugin:a");
  CHECK(c.run(Value::string("x")) == Value::string("xabc"));
  auto remove = c.add(append("z"), 1, "z", {"w"});
  c.add(append("w"), 2, "w", {"z"});
  CHECK(c.cycles().size() == 1);
  CHECK(c.failed_entries().at(0).failure_reason == "HOOK_CYCLE");
  CHECK(c.active_size() == 3);
  remove();
  remove();
  CHECK(c.active_size() == 4);
}
void hook_dispatch() {
  HookFn broken = [](auto&, auto&) -> Value { throw "oops"; };
  int errors = 0;
  HookChain serial({.on_error = [&](auto& e) {
    ++errors;
    CHECK(e.message == "oops");
  }});
  serial.add(append("a"));
  serial.add(broken);
  serial.add(append("b"));
  CHECK(serial.run(Value::string(""), {}, true) == Value::string("ba"));
  CHECK(errors == 1);
  std::string seen;
  serial.run_each(Value::string("x"), {},
                  [&](auto& v, auto&) { seen += *v->as_string(); });
  CHECK(seen == "xaxb");
  HookChain parallel({.mode = HookDispatchMode::Parallel, .rethrow = true});
  parallel.add(append("1"));
  parallel.add(append("2"));
  CHECK(parallel.run(Value::string("x")) == Value::string("x2"));
  parallel.add(broken);
  parallel.add(broken);
  try {
    parallel.run(Value::string(""));
    CHECK(false);
  } catch (const HookAggregateError& e) {
    CHECK(e.failures.size() == 2);
    CHECK(e.failures[1].index == 3);
  }
}
void registry_lifecycle() {
  PluginRegistry<std::string> registry;
  PluginRealm realm;
  auto old = registry.add({"x", "first"});
  registry.add({"x", "second", {}, 20});
  old();
  old();
  registry.add({"x", "other", realm, 5});
  CHECK(registry.snapshot()[0].value == "other");
  CHECK(registry.resolve("x") == "second");
  CHECK(registry.resolve("x", realm) == "other");
  CHECK(throws_message([&] { registry.add({"loader", "bad"}); },
                       "REQUIRED_ROOT_REPLACED"));
  registry.add({"loader", "root", {}, 100, true, false, "builtin"});
  CHECK(throws_message(
      [&] { registry.add({"loader", "bad", {}, 1, true, true}); },
      "REQUIRED_ROOT_REPLACED"));
  auto locked = registry.add({"fixed", "v", {}, 10, false});
  CHECK(throws_message([&] { registry.add({"fixed", "x"}); },
                       "REPLACE_REJECTED"));
  locked();
  CHECK(registry.generation() == 5);
}
void contribution_lifecycle() {
  std::string order;
  auto executor = [&](char tag) {
    return [&, tag](const auto&, const ContributionContext& ctx) {
      CHECK(ctx.order == 100 && ctx.generation == 7 && !ctx.trusted);
      order += tag;
      return [&, tag] { order += tag; };
    };
  };
  ContributionHost host({executor('t'), executor('h'), executor('s'),
                         executor('w'), executor('a'), executor('v')},
                        [] { return 7; });
  auto plugin =
      define_durable_extension("p", {{PluginTool{"tool", append("x")}},
                                     {{"event", [](auto&) {}}},
                                     {"text"},
                                     {"wrap"},
                                     {"task"}});
  auto items = plugin.contributions;
  items.push_back({PluginService{"service", 42}});
  auto stops = host.apply_all(items);
  CHECK(order == "thswav");
  stops.front()();
  stops.front()();
  CHECK(host.applied().size() == 5);
  host.dispose_all();
  stops.back()();
  CHECK(order == "thswavtvawsh");
  auto compat =
      define_compat_extension("x", [](auto& api) { api.add_section("s"); });
  CHECK(AgentPlugin::is(compat));
  auto uninstall = compat.install();
  CHECK(throws_message([&] { compat.install(); }, "PLUGIN_ALREADY_INSTALLED"));
  uninstall();
}
void manager_lifecycle() {
  auto plugin = define_agent_plugin("p");
  HookFn broken = [](auto&, auto&) -> Value { throw "oops"; };
  AgentPluginManager m;
  m.install(plugin);
  auto stop = m.add_hook("wrap", append("a"), 1, "p:a", {"b"});
  m.add_hook("wrap", append("b"), 2, "q:b", {"a"});
  CHECK(m.sync_plugin_status(plugin).reason == "HOOK_CYCLE: p:a -> q:b -> p:a");
  stop();
  CHECK(m.sync_plugin_status(plugin).status == PluginStatus::Active);
  for (auto name : {"beforeToolCall", "afterToolCall", "toolPermission",
                    "security:a", "legacy:security:x"}) {
    m.add_hook(name, broken);
    CHECK(throws_message([&] { m.run(name, {}); }, "oops"));
  }
  m.add_hook("normal", broken);
  CHECK(m.run("normal", {}).is_null());
  CHECK(throws_message([&] { m.run("normal", {}, {}, {.fail_closed = true}); },
                       "oops"));
  m.chain("security:override", false).add(broken);
  CHECK(m.run("security:override", {}).is_null());
  m.add_hook(
      "toolPermission",
      [](auto&, auto&) -> Value { throw std::logic_error("strict"); }, 0);
  try {
    m.run("toolPermission", {});
    CHECK(false);
  } catch (const std::logic_error& e) {
    CHECK(std::string(e.what()) == "strict");
  }
  auto snap = m.snapshot();
  m.dispose_all();
  CHECK(m.installed_plugins().empty());
  CHECK(m.run_snapshot("wrap", snap, Value::string("x")) ==
        Value::string("xb"));
  CHECK(m.run("wrap", Value::string("x")) == Value::string("x"));
  auto external = m.track_install(plugin);
  m.dispose_all();
  CHECK(m.installed_plugins().size() == 1);
  external();
  CHECK(throws_message([&] { m.sync_plugin_status(plugin); },
                       "PLUGIN_NOT_INSTALLED"));
}
void context_reversal() {
  CoreContext base_context;
  CoreContext core(&base_context);
  auto key = kPluginContributionKeys[0];
  core.set(key, 2);
  CHECK(std::any_cast<int>(core.get(key)) == 2);
  base_context.set(key, 3);
  CHECK(std::any_cast<int>(core.get(key)) == 3);
  CHECK(throws_message([&] { core.get({"ns", "missing"}); },
                       "CORE_CONTEXT_KEY_MISSING: ns/missing"));
  std::string rev;
  core.on_dispose([&] { rev += "1"; });
  auto early = core.use([&] { return [&] { rev += "2"; }; });
  core.on_dispose([&] { rev += "3"; });
  early();
  early();
  core.dispose();
  CHECK(rev == "231");
}
void source_integrity() {
  auto source = create_plugin_source("demo", "abc");
  CHECK(source.digest ==
        "sha256:"
        "ba7816bf8f01cfea414140de5dae2223b00361a396177a9cb410ff61f20015ad");
  verify_plugin_source_digest(source);
  source.source = "bad";
  CHECK(throws_message([&] { verify_plugin_source_digest(source); },
                       "PLUGIN_DIGEST_MISMATCH"));
  source.source = "abc";
  source.limits.max_source_chars = 2;
  CHECK(throws_message([&] { verify_plugin_source_digest(source); },
                       "PLUGIN_SOURCE_LENGTH_INVALID"));
  source.limits = {};
  CHECK(plugin_system_sandbox("win32").platform_limited);
  CHECK(plugin_system_sandbox("linux").state == "unsupported");
}
void worker_protocol() {
  auto source = create_plugin_source("demo", "abc");
  int requests = 0, stopped = 0;
  EvaluateOptions opts;
  std::string initial =
      R"json({"t":"result","ok":true,"installRegistered":true,"contributions":[{"kind":"tool","tool":{"name":"echo","parameters":[],"handlerId":"tool:1"}},{"kind":"section","text":"s"},{"kind":"task","name":"job","handlerId":"task:2"},{"kind":"wrap","name":"w","handlerId":"wrap:3"},{"kind":"service","name":"svc","value":3},{"kind":"hook","event":"turn","handlerId":"hook:4"}]})json";
  opts.env = {{"Path", "allowed"}, {"PRIVATE", "no"}};
  opts.launch = [&](auto& config) {
    CHECK(config.env.size() == 1 && config.env.contains("PATH"));
    CHECK(config.max_old_space_mb == 128);
    return PluginWorker{
        [&](std::string line, WorkerReply reply) {
          ++requests;
          auto frame = zeta::runtime::parse_json(line).value.value();
          if (!frame.find("id"))
            reply(initial);
          else
            reply(*zeta::runtime::serialize_json(
                       Value::object({{"t", Value::string("invokeResult")},
                                      {"ok", Value::boolean(true)},
                                      {"id", *frame.find("id")},
                                      {"value", *frame.find("event")}}))
                       .text);
        },
        [&](size_t) {
          ++stopped;
          return true;
        }};
  };
  CHECK(throws_message([&] { evaluate_plugin_source(source, opts); },
                       "PLUGIN_UNTRUSTED_EVALUATION_DENIED"));
  CHECK(requests == 0);
  opts.allow_untrusted_evaluation = true;
  auto untrusted = evaluate_plugin_source(source, opts);
  CHECK(untrusted.report().system_sandbox.state == "unsupported");
  CHECK(untrusted.report().capabilities.front().reason ==
        "UNTRUSTED_HOST_EXECUTION_BLOCKED");
  auto stop_untrusted = untrusted.plugin.install();
  CHECK(requests == 1);
  stop_untrusted();
  opts.allow_untrusted_evaluation = false;
  requests = 0;
  stopped = 0;
  source.trusted = true;
  source.version = "2";
  auto isolated = evaluate_plugin_source(source, opts);
  CHECK(isolated.plugin.version == "2");
  CHECK(isolated.report().capabilities.size() == 7);
  CHECK(isolated.plugin.contributions.size() == 6);
  auto& tool =
      std::get<PluginTool>(isolated.plugin.contributions.front().payload);
  CHECK(tool.execute(Value::string("echo"), {}) == Value::string("echo"));
  isolated.set_invocation_gate(
      [](auto&) { throw std::runtime_error("denied"); });
  CHECK(throws_message([&] { tool.execute({}, {}); }, "denied"));
  CHECK(requests == 2);
  isolated.terminate();
  CHECK(stopped == 1);
  CHECK(!isolated.invoke("tool:1").ok);
  source.limits.max_contributions = 5;
  CHECK(throws_message([&] { evaluate_plugin_source(source, opts); },
                       "PLUGIN_CONTRIBUTION_LIMIT"));
  source.limits = {};
  source.limits.max_output_bytes = 12;
  CHECK(throws_message([&] { evaluate_plugin_source(source, opts); },
                       "PLUGIN_OUTPUT_LIMIT"));
  source.limits = {};
  CHECK(throws_message([&] { evaluate_plugin_source(source); },
                       "PLUGIN_WORKER_UNAVAILABLE"));
  opts.before_evaluate = [](auto&) { throw std::runtime_error("precheck"); };
  CHECK(throws_message([&] { evaluate_plugin_source(source, opts); },
                       "precheck"));
  opts.before_evaluate = {};
  auto trusted = evaluate_plugin_source(source, opts);
  auto rollback = trusted.plugin.install();
  CHECK(requests == 6);
  rollback();
  CHECK(trusted.closed() && trusted.report().termination == "confirmed");
  opts.launch = [&](auto&) {
    return PluginWorker{[&](std::string line, WorkerReply reply) {
                          if (line.find("\"init\"") != std::string::npos)
                            reply(initial);
                        },
                        [](size_t) { return true; }};
  };
  source.limits.invoke_timeout_ms = 5;
  auto stalled = evaluate_plugin_source(source, opts);
  auto result = stalled.invoke("task:2");
  CHECK(result.error == "PLUGIN_INVOKE_TIMEOUT");
  CHECK_CONTAINS(result.reconciliation, "DO_NOT_RETRY");
  CHECK(stalled.closed());
  CancellationToken cancelled;
  cancelled.cancel();
  auto abortable = evaluate_plugin_source(source, opts);
  CHECK(abortable.invoke("task:2", {}, cancelled).error ==
        "PLUGIN_INVOKE_ABORTED");
  CHECK(abortable.report().termination == "unknown");
  opts.terminate_grace_ms = 1;
  source.limits.timeout_ms = 5;
  opts.launch = [](auto&) {
    return PluginWorker{[](std::string, WorkerReply) {},
                        [](size_t) { return false; }};
  };
  try {
    evaluate_plugin_source(source, opts);
    CHECK(false);
  } catch (const PluginEvaluationError& ex) {
    CHECK(ex.code == "PLUGIN_EVAL_TIMEOUT");
    CHECK_CONTAINS(ex.reconciliation, "DO_NOT_RETRY");
  }
}
}  // namespace
int main() {
  hook_order();
  hook_dispatch();
  registry_lifecycle();
  contribution_lifecycle();
  manager_lifecycle();
  context_reversal();
  source_integrity();
  worker_protocol();
  return ztest::finish("plugins");
}
