#pragma once
#include <filesystem>
#include <zeta/agent_framework/plugins.hpp>
namespace zeta::agent_framework {
struct EvaluateLimits {
  size_t timeout_ms = 2000, invoke_timeout_ms = 2000,
         max_output_bytes = 1024 * 1024, max_contributions = 200,
         max_source_chars = 256 * 1024, max_old_space_mb = 128;
};
struct PluginSource {
  std::string name, source, digest;
  bool trusted = false;
  std::string version, origin;
  std::vector<std::string> capabilities;
  EvaluateLimits limits;
};
std::string plugin_source_digest(std::string_view);
PluginSource create_plugin_source(std::string name, std::string source);
void verify_plugin_source_digest(const PluginSource&);
struct PluginSystemSandbox {
  std::string state = "unsupported", platform;
  bool platform_limited = false;
  std::optional<std::string> mechanism;
  std::string reason;
};
PluginSystemSandbox plugin_system_sandbox(std::string platform = {});
using WorkerReply = std::function<void(std::string)>;
// Transport queues one JSON line without blocking and routes replies by request
// id. Memory enforcement depends on the selected executable.
struct PluginWorker {
  std::function<void(std::string, WorkerReply)> send;
  std::function<bool(size_t)> stop;
  bool child_process = false;
};
using WorkerEnvironment = std::map<std::string, std::string>;
struct WorkerConfig {
  WorkerEnvironment env;
  size_t max_old_space_mb;
  size_t max_output_bytes = 1024 * 1024;
  bool trusted = false;
};
// Explicit trusted executable, launched without a shell. The heap flag is a
// request to the worker. This transport provides no system sandbox.
std::function<PluginWorker(const WorkerConfig&)> plugin_process_launcher(
    std::filesystem::path executable);
struct InvocationRequest {
  std::string plugin, handler_id;
  Value event;
  bool trusted;
  std::string kind;
};
using InvocationGate = std::function<void(const InvocationRequest&)>;
struct EvaluateOptions {
  std::function<PluginWorker(const WorkerConfig&)> launch;
  WorkerEnvironment env;
  CancellationToken signal;
  InvocationGate invocation_gate;
  std::function<void(const PluginSource&)> before_evaluate;
  bool allow_untrusted_evaluation = false;
  size_t terminate_grace_ms = 200;
};
struct InvokeResult {
  bool ok = false;
  Value value;
  std::string error, reconciliation;
};
struct CapabilityRecord {
  std::string kind, name, event, handler_id, execution_path, reason;
  bool executable_in_host = false;
};
struct IsolationReport {
  std::string top_level_execution = "injected-worker";
  bool digest_verified = false;
  std::string termination = "unknown", reconciliation;
  std::vector<CapabilityRecord> capabilities;
  PluginSystemSandbox system_sandbox = plugin_system_sandbox();
};
struct PluginEvaluationError : std::runtime_error {
  std::string code, termination, reconciliation;
  explicit PluginEvaluationError(std::string code, std::string reason = {},
                                 std::string detail = {});
};
class IsolatedPlugin {
  struct State;
  std::shared_ptr<State> state_;
  explicit IsolatedPlugin(std::shared_ptr<State> state)
      : state_(std::move(state)) {}
  friend IsolatedPlugin evaluate_plugin_source(const PluginSource&,
                                               const EvaluateOptions&);

 public:
  AgentPlugin plugin;
  bool install_registered = false;
  bool closed() const;
  IsolationReport report() const;
  void set_invocation_gate(InvocationGate);
  InvokeResult invoke(std::string handler_id, Value event = {},
                      const CancellationToken& token = {}) const;
  void terminate() const;
};
IsolatedPlugin evaluate_plugin_source(const PluginSource&,
                                      const EvaluateOptions& options = {});
}  // namespace zeta::agent_framework
