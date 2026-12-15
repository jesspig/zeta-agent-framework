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
#include <map>
#include <mutex>
#include <optional>
#include <string>
#include <vector>

#include "zeta/agent_framework/cancellation.hpp"
#include "zeta/framework/contribution.hpp"
#include "zeta/framework/objects.hpp"

namespace zeta::agent_framework {

using framework::Value;

inline constexpr const char* kToolError = "E-TOOL-01";

// Pipeline stage a result or rejection belongs to.
enum class ToolStage { Discovery, Validation, Execution, Normalization };

const char* tool_stage_name(ToolStage stage);

struct ToolCallRequest {
  std::string id;
  std::string name;
  Value arguments = Value::object({});
};

// What an injected handler returns before normalization.
struct ToolHandlerResult {
  bool ok = true;
  Value output;
  std::string error_code;
  std::string error_message;
  explicit operator bool() const { return ok; }
  static ToolHandlerResult success(Value output) {
    ToolHandlerResult r;
    r.ok = true;
    r.output = std::move(output);
    return r;
  }
  static ToolHandlerResult failure(std::string message,
                                   std::string code = "") {
    ToolHandlerResult r;
    r.ok = false;
    r.error_code = std::move(code);
    r.error_message = std::move(message);
    return r;
  }
};

using ToolHandler =
    std::function<ToolHandlerResult(const Value&, const CancellationToken&)>;

// Discovery record for one tool. The argument contract is the upstream
// framework Contract: handlers are only invoked with arguments that
// validate against it.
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
  // Cooperative deadline: a handler finishing after this budget has its
  // result discarded and reported as a timeout. Zero disables the budget.
  std::chrono::milliseconds timeout{0};
};

struct RegisterToolResult {
  bool accepted = false;
  std::string code;
  std::string error;
  ToolStage stage = ToolStage::Discovery;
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

// Discovery, replacement and dependency checking over injected tools.
// Every tool is mirrored into the upstream framework contribution
// registry (kind Service, owner agent-tool-registry), so tools and the
// six framework contribution kinds share one discoverable surface.
class ToolRegistry {
 public:
  ToolRegistry() = default;
  ToolRegistry(const ToolRegistry&) = delete;
  ToolRegistry& operator=(const ToolRegistry&) = delete;

  // Discovery stage. Rejects (stage Discovery, code E-TOOL-01) when the
  // name is empty, the handler is empty, a named dependency is not yet
  // discoverable, or the name already exists and is not replaceable.
  RegisterToolResult register_tool(ToolDescriptor descriptor, ToolHandler handler);

  // Registers any of the six framework contribution kinds after upstream
  // validation. A payload field depends_on (array of strings) names
  // entries that must already be discoverable, otherwise rejected.
  RegisterToolResult register_contribution(framework::Contribution contribution);

  std::optional<ToolDescriptor> find_tool(const std::string& name) const;
  // All discoverable tools, ordered by name.
  std::vector<ToolDescriptor> list_tools() const;
  std::vector<framework::Contribution> list_contributions() const;
  framework::ContributionRegistry& contributions() { return contributions_; }
  const framework::ContributionRegistry& contributions() const {
    return contributions_;
  }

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

  mutable std::mutex mu_;
  std::map<std::string, Entry> tools_;
  framework::ContributionRegistry contributions_;
  std::size_t max_result_chars_ = 8192;
};

}  // namespace zeta::agent_framework
