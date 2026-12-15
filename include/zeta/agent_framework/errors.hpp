#pragma once

// Structured result types shared by the session surface (IF-01).
// Expected failures are values, never exceptions across this boundary.

#include <optional>
#include <string>
#include <utility>

#include "zeta/agent_framework/cancellation.hpp"

namespace zeta::agent_framework {

// Session state is illegal, or a snapshot cannot be restored.
inline constexpr const char* kAgentStateError = "E-AGENT-01";
// The bounded inbox is full, or the session is already closed to input.
inline constexpr const char* kAgentBackpressureError = "E-AGENT-02";

struct AgentStatus {
  AgentError error;
  bool ok() const { return error.ok(); }
  explicit operator bool() const { return ok(); }
  static AgentStatus success() { return AgentStatus{}; }
  static AgentStatus failure(std::string code, std::string message) {
    AgentStatus s;
    s.error = AgentError{std::move(code), std::move(message)};
    return s;
  }
};

template <typename T>
struct AgentResult {
  std::optional<T> value;
  AgentError error;
  bool ok() const { return value.has_value() && error.ok(); }
  explicit operator bool() const { return ok(); }
  static AgentResult failure(std::string code, std::string message) {
    AgentResult r;
    r.error = AgentError{std::move(code), std::move(message)};
    return r;
  }
  static AgentResult success(T v) {
    AgentResult r;
    r.value = std::move(v);
    return r;
  }
};

}  // namespace zeta::agent_framework
