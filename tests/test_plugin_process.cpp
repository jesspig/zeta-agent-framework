#include <cstdlib>
#include <filesystem>
#include <iostream>
#include <thread>
#ifdef _WIN32
#include <process.h>
#include <windows.h>
#else
#include <signal.h>
#include <unistd.h>
#endif
#include <zeta/agent_framework/isolated_plugin.hpp>
#include <zeta/runtime/json.hpp>

#include "test_support.hpp"
using namespace zeta::agent_framework;
namespace {
std::string environment(const char* key) {
#ifdef _WIN32
  auto size = GetEnvironmentVariableA(key, nullptr, 0);
  if (!size) return {};
  std::string value(size, 0);
  value.resize(GetEnvironmentVariableA(key, value.data(), size));
  return value;
#else
  auto value = std::getenv(key);
  return value ? value : "";
#endif
}
int pid() {
#ifdef _WIN32
  return _getpid();
#else
  return getpid();
#endif
}
bool gone(int child) {
#ifdef _WIN32
  auto process = OpenProcess(SYNCHRONIZE, FALSE, child);
  if (!process) return GetLastError() == ERROR_INVALID_PARAMETER;
  auto status = WaitForSingleObject(process, 0);
  CloseHandle(process);
  return status == WAIT_OBJECT_0;
#else
  return kill(child, 0) == -1 && errno == ESRCH;
#endif
}
int loopback(std::string memory) {
  std::string line;
  Value init;
  while (std::getline(std::cin, line)) {
    auto frame = zeta::runtime::parse_json(line).value.value();
    if (*frame.find("t") == Value::string("init")) {
      init = frame;
      std::cout << R"({"t":"result","ok":true})" << std::endl;
      continue;
    }
    if (*frame.find("t") != Value::string("invoke")) return 2;
    auto action = *frame.find("handlerId")->as_string();
    if (action == "exit") return 7;
    if (action == "wrong-id") {
      std::cout << R"({"t":"invokeResult","id":"unknown","ok":true})"
                << std::endl;
      continue;
    }
    if (action == "long") std::cout << std::string(4097, 'x') << std::flush;
    if (action == "stall" || action == "long")
      std::this_thread::sleep_for(std::chrono::seconds(10));
    auto value = Value::object(
        {{"pid", Value::i64(pid())},
         {"init", init},
         {"memory", Value::string(memory)},
         {"request", frame},
         {"filtered", Value::boolean(environment("PRIVATE").empty() &&
                                     environment("LANG") == "C")}});
    auto reply = Value::object({{"t", Value::string("invokeResult")},
                                {"id", *frame.find("id")},
                                {"ok", Value::boolean(true)},
                                {"value", value}});
    std::cout << *zeta::runtime::serialize_json(reply).text << std::endl;
  }
  return 0;
}
}  // namespace
int main(int argc, char** argv) {
  if (argc == 2) return loopback(argv[1]);
  auto source = create_plugin_source("probe", "literal\ntext");
  source.trusted = true;
  source.limits = {3210, 1234, 4096, 7, 100, 43};
  EvaluateOptions opts;
  opts.launch = plugin_process_launcher(std::filesystem::absolute(argv[0]));
  opts.env = {{"LANG", "C"}, {"PRIVATE", "ignored"}};
  for (auto key : {"PATH", "SystemRoot"})
    if (auto val = environment(key); !val.empty()) opts.env[key] = val;
  auto plugin = evaluate_plugin_source(source, opts);
  auto reply = plugin.invoke("tool:1", Value::string("hello"));
  CHECK(reply.ok);
  if (!reply.ok) return ztest::finish("test_plugin_process");
  auto child = *reply.value.find("pid")->as_i64();
  CHECK(child > 0 && child != pid());
  CHECK(*reply.value.find("filtered")->as_bool());
  CHECK(*reply.value.find("memory") ==
        Value::string("--max-old-space-size=43"));
  auto init = reply.value.find("init");
  CHECK(*init->find("source") == Value::string(source.source));
  CHECK(*init->find("digest") == Value::string(source.digest));
  auto limits = init->find("limits");
  CHECK(*limits->find("timeoutMs")->as_i64() == 3210);
  CHECK(*limits->find("invokeTimeoutMs")->as_i64() == 1234);
  CHECK(*limits->find("maxContributions")->as_i64() == 7);
  CHECK(*limits->find("maxOutputBytes")->as_i64() == 4096);
  CHECK(*reply.value.find("request")->find("event") == Value::string("hello"));
  CHECK(plugin.report().system_sandbox.state == "unsupported");
  CHECK(plugin.report().top_level_execution == "child-process");
  plugin.terminate();
  CHECK(plugin.report().termination == "confirmed");
  CHECK(gone(child));
  auto failure = [&](std::string action, std::string error,
                     bool cancel = false) {
    auto session = evaluate_plugin_source(source, opts);
    auto probe = session.invoke("probe");
    CHECK(probe.ok);
    if (!probe.ok) return;
    auto worker = *probe.value.find("pid")->as_i64();
    CancellationToken token;
    std::jthread interrupter;
    if (cancel)
      interrupter = std::jthread([&] {
        std::this_thread::sleep_for(std::chrono::milliseconds(40));
        token.cancel();
      });
    auto outcome = session.invoke(action, {}, token);
    CHECK(!outcome.ok && outcome.error == error);
    CHECK(session.closed());
    CHECK(gone(worker));
  };
  failure("long", "PLUGIN_OUTPUT_LIMIT");
  failure("exit", "PLUGIN_WORKER_EXITED");
  failure("wrong-id", "PLUGIN_RESULT_INVALID");
  failure("stall", "PLUGIN_INVOKE_ABORTED", true);
  failure("stall", "PLUGIN_INVOKE_TIMEOUT");
  source.trusted = false;
  opts.allow_untrusted_evaluation = true;
  try {
    evaluate_plugin_source(source, opts);
    CHECK(false);
  } catch (const PluginEvaluationError& e) {
    CHECK(e.code == "PLUGIN_UNTRUSTED_EVALUATION_DENIED");
  }
  return ztest::finish("test_plugin_process");
}
