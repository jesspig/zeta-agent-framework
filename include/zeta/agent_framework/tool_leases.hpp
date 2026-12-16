#pragma once

#include <chrono>
#include <condition_variable>

#include "zeta/agent_framework/cancellation.hpp"

namespace zeta::agent_framework {

class TerminationController {
 public:
  void terminate(std::string reason = "terminated") const {
    signal_.cancel(std::move(reason));
  }
  bool terminated() const { return signal_.cancelled(); }
  std::string reason() const { return signal_.reason(); }
  CancellationToken signal() const { return signal_; }

 private:
  CancellationToken signal_;
};

enum class ToolLeaseOutcome { Completed, Cancelled, Unknown };

class ToolLease {
 public:
  const std::string& id() const { return entry_->id; }
  CancellationToken signal() const { return entry_->signal; }
  void cancel(std::string reason = "TOOL_LEASE_CANCELLED") const;
  void settle(ToolLeaseOutcome outcome) const;
  std::optional<ToolLeaseOutcome> outcome() const;
  ToolLeaseOutcome wait() const;

 private:
  friend class ToolLeaseManager;
  struct Entry {
    std::string id;
    CancellationToken signal;
    std::optional<ToolLeaseOutcome> outcome;
  };
  struct State {
    std::mutex mu;
    std::condition_variable changed;
    std::vector<std::shared_ptr<Entry>> active;
    bool disposed = false;
  };
  ToolLease(std::shared_ptr<State> state, std::shared_ptr<Entry> entry)
      : state_(std::move(state)), entry_(std::move(entry)) {}
  std::shared_ptr<State> state_;
  std::shared_ptr<Entry> entry_;
};

class ToolLeaseManager {
 public:
  ToolLease acquire(std::string id,
                    std::vector<CancellationToken> parents = {});
  std::vector<std::string> active_ids() const;
  std::size_t active_count() const;
  void wait_for_idle() const;
  void cancel_all(const std::string& reason = "TOOL_LEASE_CANCELLED");
  std::vector<std::string> close(
      std::chrono::milliseconds grace = std::chrono::milliseconds(50));

 private:
  std::shared_ptr<ToolLease::State> state_ =
      std::make_shared<ToolLease::State>();
};

}  // namespace zeta::agent_framework
