#pragma once

// Tool pipeline framework (IF-02, DR-01): discovery, validation,
// execution and result normalization. Tool implementations are injected
// by the application; this header only defines the pipeline contract.
//
// Error semantics (E-TOOL-01): a validation failure never executes the
// handler; an execution failure is reported as a structured value the
// model can see and correct. Nothing throws across this boundary.

#include <chrono>
#include <cstddef>
#include <functional>
#include <future>
#include <map>
#include <memory>
#include <mutex>
#include <optional>
#include <string>
#include <variant>
#include <vector>

#include "zeta/agent_framework/cancellation.hpp"
#include "zeta/agent_framework/tool_leases.hpp"
#include "zeta/framework/contribution.hpp"
#include "zeta/framework/objects.hpp"

namespace zeta::agent_framework {

using framework::Value;

inline constexpr const char* kToolError = "E-TOOL-01";

// Pipeline stage a result or rejection belongs to.
enum class ToolStage { Discovery, Validation, Execution, Normalization };

const char* tool_stage_name(ToolStage stage);

enum class PermissionBehavior { Passthrough, Allow, Ask, Deny };
struct PermissionVerdict {
  PermissionBehavior behavior = PermissionBehavior::Passthrough;
  std::optional<std::string> reason;
  bool bypass_immune = false;
};
PermissionVerdict stricter_of(PermissionVerdict left, PermissionVerdict right);
PermissionVerdict evaluate_permission(
    const std::vector<PermissionVerdict>& verdicts, bool bypass = false);

enum class ToolExposure { Direct, ModelOnly, Codemode, Deferred, Hidden };
enum class ToolExecutionMode { Sequential, Parallel };
struct ToolRetryPolicy {
  int max_attempts = 1;
  std::chrono::milliseconds delay{0};
};
struct ToolUpdate {
  std::string call_id, tool;
  Value partial_result;
  std::function<void()> terminate;
  std::string phase = "update";
};
struct ToolExecuteContext {
  CancellationToken signal;
  std::function<void(Value)> on_update;
  std::function<void()> terminate;
  std::function<bool()> terminated;
};
using ToolExecutor =
    std::function<Value(const Value&, const ToolExecuteContext&)>;

struct ToolCallRequest {
  std::string id;
  std::string name;
  Value arguments = Value::object({});
  std::optional<ToolExecutionMode> execution_mode = {};
  std::vector<std::string> depends_on = {};
};

struct AgentToolResult {
  Value content, details, structured_content, usage;
  bool is_error = false;
  bool terminate = false;
};
using DetailedToolExecutor = std::function<AgentToolResult(
    const std::string&, const Value&, const CancellationToken&,
    const std::function<void(Value)>&)>;

// What an injected handler returns before normalization.
struct ToolHandlerResult {
  bool ok = true;
  Value output;
  std::string error_code;
  std::string error_message;
  std::optional<AgentToolResult> detailed;
  explicit operator bool() const { return ok; }
  static ToolHandlerResult success(Value output) {
    ToolHandlerResult r;
    r.ok = true;
    r.output = std::move(output);
    return r;
  }
  static ToolHandlerResult failure(std::string message, std::string code = "") {
    ToolHandlerResult r;
    r.ok = false;
    r.error_code = std::move(code);
    r.error_message = std::move(message);
    return r;
  }
};

using ToolHandler =
    std::function<ToolHandlerResult(const Value&, const CancellationToken&)>;

struct ToolCleanupContext {
  std::string call_id, tool;
  Value output;
};
struct ToolDescriptor {
  std::string name;
  std::string description;
  framework::Contract arguments;
  // When true, a later registration under the same name replaces this
  // entry. When false, duplicate registration is rejected.
  bool replaceable = false;
  // When true, the session loop must obtain an approval decision before
  // execution; without a decision source the call is denied (fail-closed).
  bool requires_approval = false;
  // Names that must already be discoverable (as tools or as framework
  // contributions) at registration time, otherwise registration rejects.
  std::vector<std::string> dependencies;
  // Timed handlers can outlive a call after unconfirmed cancellation.
  // Capture owned state and observe the supplied cancellation token.
  std::chrono::milliseconds timeout{0};
  std::function<void(const ToolCleanupContext&)> cleanup;
  std::optional<ToolExecutionMode> execution_mode;
  ToolRetryPolicy retry;
  std::optional<std::vector<std::string>> output_schema;
  ToolExecutor execute;
  DetailedToolExecutor execute_detailed;
  Value input_schema;
  std::function<Value(const Value&)> prepare_arguments;
  std::string label;
  Value declared_output_schema;
  std::optional<std::string> replay;
  ToolExposure exposure = ToolExposure::Direct;
  std::string name_space = "default";
  bool default_active = true;
};

ToolDescriptor from_plugin_tool(std::string name, std::string description,
                                std::function<Value(const Value&)> execute,
                                Value output_schema = {});
ToolDescriptor codemode_tool_declaration();
ToolDescriptor tool_search_declaration();

struct LoadoutOptions {
  std::map<std::string, bool> active_overrides;
  std::map<std::string, ToolExposure> exposure_overrides;
};
struct LoadoutEntry {
  ToolDescriptor tool;
  ToolExposure exposure;
  bool active;
};
class Loadout {
 public:
  explicit Loadout(std::vector<LoadoutEntry> entries)
      : entries_(std::move(entries)) {}
  const auto& entries() const { return entries_; }
  std::vector<std::string> model_visible() const;
  std::map<std::string, std::vector<std::string>> by_namespace() const;
  Loadout activate(const std::string& name) const;

 private:
  std::vector<LoadoutEntry> entries_;
};
Loadout prepare_loadout(const std::vector<ToolDescriptor>& tools,
                        const LoadoutOptions& options = {});

struct RegisterToolResult {
  bool accepted = false;
  std::string code;
  std::string error;
  ToolStage stage = ToolStage::Discovery;
  std::function<void()> dispose;
  explicit operator bool() const { return accepted; }
};

// Output of the execution and normalization stages.
struct NormalizedToolResult {
  bool ok = false;
  // Normalized text payload on success; empty on failure (the error
  // fields carry the failure, the session loop composes the transcript).
  std::string content;
  Value output;
  std::string error_code;
  std::string error_message;
  ToolStage stage = ToolStage::Discovery;
  bool truncated = false;
  std::string call_id;
  std::string tool;
  Value args, details, structured_content, usage;
  bool terminate = false;
  bool reconciliation = false;
  std::optional<ToolLeaseOutcome> outcome;
  std::vector<Value> updates;
  double duration_ms = 0;
  std::optional<Value> message;
  explicit operator bool() const { return ok; }

  static NormalizedToolResult failure(ToolStage stage, std::string message,
                                      std::string code = kToolError) {
    NormalizedToolResult r;
    r.ok = false;
    r.stage = stage;
    r.error_code = std::move(code);
    r.error_message = std::move(message);
    return r;
  }
};

struct ToolParameter {
  std::string name, type;
  bool required = false;
};
Value input_schema_from_parameters(
    const std::vector<ToolParameter>& parameters);
Value normalize_tool_args(const Value& input);
void validate_input(const ToolDescriptor& tool, const Value& input);

struct ToolAuditEvent {
  ToolCallRequest call;
  std::string tool;
  Value args;
  std::string reason, phase;
};
using ToolHook = std::function<Value(const Value&, const CancellationToken&)>;
struct BatchContext {
  std::optional<ToolExecutionMode> tool_execution;
  std::optional<std::size_t> max_tool_calls;
  ToolLeaseManager* tool_leases = nullptr;
  TerminationController* controller = nullptr;
  std::chrono::milliseconds timeout_confirmation{25};
  std::optional<std::chrono::milliseconds> timeout;
  std::optional<std::size_t> max_output_chars;
  std::function<void(const ToolUpdate&)> on_update;
  std::function<std::future<void>(const ToolUpdate&)> on_update_async;
  std::function<void(const ToolAuditEvent&)> audit;
  std::function<Value(std::string, Value, const CancellationToken&)> manager;
  std::vector<ToolHook> before_tool_call, after_tool_call;
  std::function<NormalizedToolResult(const NormalizedToolResult&)> publisher;
  std::function<void(const NormalizedToolResult&)> completion_sink;
  std::function<double()> clock;
};
struct PreparedToolCall {
  ToolCallRequest call;
  ToolDescriptor tool;
  Value args;
  bool terminate = false;
  ToolHandler handler;
};
struct ExecutedToolCall {
  PreparedToolCall prepared;
  NormalizedToolResult result;
};
using Preparation = std::variant<PreparedToolCall, NormalizedToolResult>;

struct ToolDeclarationDelta {
  std::vector<std::string> tools_added, tools_removed, messages;
};
ToolDeclarationDelta declare_tool_changes(
    const std::vector<std::string>& previous,
    const std::vector<std::string>& next, std::string system_prompt = {});
bool should_terminate_tool_batch(
    const std::vector<NormalizedToolResult>& results);
NormalizedToolResult create_tool_result_message(const ToolCallRequest& call,
                                                NormalizedToolResult result);

// Descriptor registration is strict. The two-argument overload preserves
// dependency checks, replacement and contribution mirroring for legacy callers.
class ToolRegistry {
 public:
  ToolRegistry() = default;
  RegisterToolResult register_tool(ToolDescriptor descriptor);
  std::size_t size() const;
  ToolRegistry(const ToolRegistry&) = delete;
  ToolRegistry& operator=(const ToolRegistry&) = delete;

  // Discovery stage. Rejects (stage Discovery, code E-TOOL-01) when the
  // name is empty, the handler is empty, a named dependency is not yet
  // discoverable, or the name already exists and is not replaceable.
  RegisterToolResult register_tool(ToolDescriptor descriptor,
                                   ToolHandler handler);

  // Registers any of the six framework contribution kinds after upstream
  // validation. A payload field depends_on (array of strings) names
  // entries that must already be discoverable, otherwise rejected.
  RegisterToolResult register_contribution(
      framework::Contribution contribution);

  std::optional<ToolDescriptor> find_tool(const std::string& name) const;
  // All discoverable tools, ordered by name.
  std::vector<ToolDescriptor> list_tools() const;
  std::vector<framework::Contribution> list_contributions() const;
  framework::ContributionRegistry& contributions() { return contributions_; }
  const framework::ContributionRegistry& contributions() const {
    return contributions_;
  }

  Preparation prepare_tool_call(ToolCallRequest call,
                                const CancellationToken& token = {},
                                const BatchContext& ctx = {}) const;

  ExecutedToolCall execute_prepared_tool_call(
      const PreparedToolCall& prepared, const CancellationToken& token = {},
      const BatchContext& ctx = {}) const;

  NormalizedToolResult finalize_executed_tool_call(
      ExecutedToolCall executed, const CancellationToken& token = {},
      const BatchContext& ctx = {}) const;
  NormalizedToolResult execute_call(const ToolCallRequest& call,
                                    const CancellationToken& token = {},
                                    const BatchContext& ctx = {}) const;
  NormalizedToolResult publish_result(NormalizedToolResult result,
                                      const BatchContext& ctx,
                                      bool sink = true) const;
  NormalizedToolResult run_tool_call(const ToolCallRequest& call,
                                     const CancellationToken& token = {},
                                     const BatchContext& ctx = {}) const;

  ToolExecutionMode resolve_tool_execution_mode(
      const std::vector<ToolCallRequest>& batch,
      const BatchContext& ctx = {}) const;
  std::vector<NormalizedToolResult> execute_batch(
      const std::vector<ToolCallRequest>& batch,
      const CancellationToken& token = {}, const BatchContext& ctx = {}) const;
  std::vector<NormalizedToolResult> execute_conditional_batch(
      const std::vector<ToolCallRequest>& batch,
      const CancellationToken& token = {}, const BatchContext& ctx = {}) const;

  // Validation, execution and normalization stages for one call.
  NormalizedToolResult execute(const ToolCallRequest& call,
                               const CancellationToken& token) const;

  // Normalized content is cut to this many bytes (plus a marker) when
  // longer; zero means unlimited. Default 8192, an application policy.
  void set_max_result_chars(std::size_t limit) { max_result_chars_ = limit; }
  std::size_t max_result_chars() const { return max_result_chars_; }

 private:
  struct Entry {
    ToolDescriptor descriptor;
    ToolHandler handler;
  };
  bool dependency_satisfied_locked(const std::string& name) const;
  framework::Contribution tool_contribution(const ToolDescriptor& d) const;

  struct Store {
    std::mutex mu;
    std::map<std::string, Entry> tools;
  };
  std::shared_ptr<Store> store_ = std::make_shared<Store>();
  framework::ContributionRegistry contributions_;
  std::size_t max_result_chars_ = 8192;
};

}  // namespace zeta::agent_framework
