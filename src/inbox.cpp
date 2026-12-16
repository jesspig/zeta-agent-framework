#include "zeta/agent_framework/inbox.hpp"

namespace zeta::agent_framework::runtime {

static constexpr auto index(QueueTarget target) {
  return static_cast<std::size_t>(target);
}

InboxMessage Inbox::push(QueueTarget target, AgentMessage body) {
  std::lock_guard lock(mutex_);
  InboxMessage item{next_id_++, std::move(body)};
  auto& queue = queues_[index(target)];
  if (target == QueueTarget::NextTurn && mode_ == QueueMode::Interrupt) {
    queues_[index(QueueTarget::NextStep)].clear();
    queue.push_front(item);
  } else {
    queue.push_back(item);
  }
  return item;
}

InboxMessage Inbox::inject(AgentMessage body) {
  return push(QueueTarget::NextStep, std::move(body));
}

InboxMessage Inbox::steer(AgentMessage body) {
  return push(QueueTarget::NextTurn, std::move(body));
}

InboxMessage Inbox::follow_up(AgentMessage body) {
  return push(QueueTarget::FollowUp, std::move(body));
}

std::optional<InboxMessage> Inbox::claim(QueueTarget target) {
  std::lock_guard lock(mutex_);
  auto& queue = queues_[index(target)];
  if (queue.empty()) return {};
  auto item = std::move(queue.front());
  queue.pop_front();
  return item;
}

std::optional<InboxMessage> Inbox::peek(QueueTarget target) const {
  std::lock_guard lock(mutex_);
  const auto& queue = queues_[index(target)];
  if (queue.empty()) return {};
  return queue.front();
}

std::vector<InboxMessage> Inbox::poll(QueueTarget target) {
  std::lock_guard lock(mutex_);
  auto& queue = queues_[index(target)];
  std::vector<InboxMessage> result;
  while (!queue.empty()) {
    result.push_back(std::move(queue.front()));
    queue.pop_front();
    if (mode_ == QueueMode::Step) break;
  }
  return result;
}

std::size_t Inbox::size(QueueTarget target) const {
  std::lock_guard lock(mutex_);
  return queues_[index(target)].size();
}

void Inbox::clear(QueueTarget target) {
  std::lock_guard lock(mutex_);
  queues_[index(target)].clear();
}

QueueMode Inbox::mode() const {
  std::lock_guard lock(mutex_);
  return mode_;
}

void Inbox::set_mode(QueueMode mode) {
  std::lock_guard lock(mutex_);
  mode_ = mode;
}

}  // namespace zeta::agent_framework::runtime
