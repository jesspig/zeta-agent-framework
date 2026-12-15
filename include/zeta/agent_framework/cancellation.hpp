#pragma once

// Cancellation token (DR-02): an explicitly shared flag. Long loops and
// waits check it at checkpoints; copies of a token observe the same flag.

#include <atomic>
#include <memory>
#include <optional>
#include <string>

namespace zeta::agent_framework {

struct AgentError {
  std::string code;
  std::string message;
  bool ok() const { return code.empty(); }
};

// Cooperative cancellation surfaced through the structured error channel.
inline constexpr const char* kAgentCancelledError = "E-AGENT-03";

class CancellationToken {
 public:
  CancellationToken() : flag_(std::make_shared<std::atomic<bool>>(false)) {}

  void cancel() const {
    if (flag_) flag_->store(true, std::memory_order_relaxed);
  }

  bool cancelled() const {
    return flag_ && flag_->load(std::memory_order_relaxed);
  }

  // Returns an error when cancelled, std::nullopt otherwise. Callers place
  // this at every long-loop and wait checkpoint.
  std::optional<AgentError> checkpoint() const {
    if (cancelled()) {
      return AgentError{kAgentCancelledError, "cancelled"};
    }
    return std::nullopt;
  }

 private:
  std::shared_ptr<std::atomic<bool>> flag_;
};

}  // namespace zeta::agent_framework
