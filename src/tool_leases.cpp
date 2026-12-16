#include "zeta/agent_framework/tool_leases.hpp"

#include <algorithm>
#include <stdexcept>

namespace zeta::agent_framework {

void ToolLease::cancel(std::string reason) const {
  std::lock_guard lock(state_->mu);
  if (!entry_->outcome) entry_->signal.cancel(std::move(reason));
}

void ToolLease::settle(ToolLeaseOutcome outcome) const {
  std::lock_guard lock(state_->mu);
  if (entry_->outcome) return;
  entry_->signal.detach_parents();
  entry_->outcome = outcome;
  std::erase(state_->active, entry_);
  state_->changed.notify_all();
}

std::optional<ToolLeaseOutcome> ToolLease::outcome() const {
  std::lock_guard lock(state_->mu);
  return entry_->outcome;
}

ToolLeaseOutcome ToolLease::wait() const {
  std::unique_lock lock(state_->mu);
  state_->changed.wait(lock, [&] { return entry_->outcome.has_value(); });
  return *entry_->outcome;
}

ToolLease ToolLeaseManager::acquire(std::string id,
                                    std::vector<CancellationToken> parents) {
  std::lock_guard lock(state_->mu);
  if (state_->disposed) throw std::runtime_error("TOOL_LEASE_MANAGER_DISPOSED");
  auto entry = std::make_shared<ToolLease::Entry>();
  entry->id = std::move(id);
  entry->signal = CancellationToken::linked(std::move(parents));
  state_->active.push_back(entry);
  return ToolLease(state_, entry);
}

std::vector<std::string> ToolLeaseManager::active_ids() const {
  std::lock_guard lock(state_->mu);
  std::vector<std::string> ids;
  for (auto& entry : state_->active) ids.push_back(entry->id);
  return ids;
}

std::size_t ToolLeaseManager::active_count() const {
  std::lock_guard lock(state_->mu);
  return state_->active.size();
}

void ToolLeaseManager::wait_for_idle() const {
  std::unique_lock lock(state_->mu);
  state_->changed.wait(lock, [&] { return state_->active.empty(); });
}

void ToolLeaseManager::cancel_all(const std::string& reason) {
  std::lock_guard lock(state_->mu);
  for (auto& entry : state_->active) entry->signal.cancel(reason);
}

std::vector<std::string> ToolLeaseManager::close(
    std::chrono::milliseconds grace) {
  std::unique_lock lock(state_->mu);
  if (state_->disposed) return {};
  state_->disposed = true;
  for (auto& entry : state_->active)
    entry->signal.cancel("TOOL_LEASE_DISPOSED");
  state_->changed.wait_for(lock, grace, [&] { return state_->active.empty(); });
  std::vector<std::string> unknown;
  for (auto& entry : state_->active) {
    entry->signal.detach_parents();
    entry->outcome = ToolLeaseOutcome::Unknown;
    unknown.push_back(entry->id);
  }
  state_->active.clear();
  state_->changed.notify_all();
  return unknown;
}

}  // namespace zeta::agent_framework
