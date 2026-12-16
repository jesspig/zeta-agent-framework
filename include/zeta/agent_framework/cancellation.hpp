#pragma once

// Cancellation token (DR-02): an explicitly shared flag. Long loops and
// waits check it at checkpoints; copies of a token observe the same flag.

#include <atomic>
#include <memory>
#include <mutex>
#include <optional>
#include <string>
#include <vector>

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
  CancellationToken() = default;

  CancellationToken child() const { return linked({*this}); }
  static CancellationToken linked(std::vector<CancellationToken> parents) {
    CancellationToken token;
    token.state_->parents = std::move(parents);
    return token;
  }

  void cancel(std::string reason = "ABORTED") const {
    if (!state_) return;
    std::lock_guard lock(state_->mu);
    if (!state_->flag.exchange(true)) state_->reason = std::move(reason);
  }

  bool cancelled() const {
    if (!state_) return false;
    if (!state_->flag.load()) {
      std::lock_guard lock(state_->mu);
      observe_parents();
    }
    return state_->flag.load();
  }

  std::string reason() const {
    if (!cancelled()) return {};
    std::lock_guard lock(state_->mu);
    return state_->reason;
  }

  void detach_parents() const {
    std::lock_guard lock(state_->mu);
    observe_parents();
    state_->parents.clear();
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
  struct State {
    std::atomic<bool> flag{false};
    std::mutex mu;
    std::string reason;
    std::vector<CancellationToken> parents;
  };
  void observe_parents() const {
    if (state_->flag.load()) return;
    for (const auto& parent : state_->parents) {
      if (!parent.cancelled()) continue;
      state_->reason = parent.reason();
      state_->flag.store(true);
      break;
    }
  }
  std::shared_ptr<State> state_ = std::make_shared<State>();
};

}  // namespace zeta::agent_framework
