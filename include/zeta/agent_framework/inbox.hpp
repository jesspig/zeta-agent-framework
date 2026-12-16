#pragma once

#include <array>

#include "zeta/agent_framework/agent.hpp"

namespace zeta::agent_framework::runtime {

struct CallRecord {
  std::string id, name, arguments;
  bool operator==(const CallRecord&) const = default;
};

struct AgentMessage {
  Role role = Role::User;
  Value content;
  std::string tool_call_id, tool_name;
  std::optional<std::string> thinking;
  std::vector<CallRecord> tool_calls;
  std::optional<Value> usage;
  std::optional<double> duration_ms;
  std::optional<std::string> response_id;
  bool operator==(const AgentMessage&) const = default;
};

enum class QueueMode { All, Interrupt, Step };
enum class QueueTarget { NextTurn, NextStep, FollowUp };
struct InboxMessage {
  std::uint64_t id;
  AgentMessage body;
  bool operator==(const InboxMessage&) const = default;
};

class Inbox {
 public:
  explicit Inbox(QueueMode mode = QueueMode::All) : mode_(mode) {}
  InboxMessage inject(AgentMessage body);
  InboxMessage steer(AgentMessage body);
  InboxMessage follow_up(AgentMessage body);
  std::optional<InboxMessage> claim(QueueTarget target);
  std::optional<InboxMessage> peek(QueueTarget target) const;
  std::vector<InboxMessage> poll(QueueTarget target);
  std::size_t size(QueueTarget target) const;
  void clear(QueueTarget target);
  QueueMode mode() const;
  void set_mode(QueueMode mode);

 private:
  InboxMessage push(QueueTarget target, AgentMessage body);
  mutable std::mutex mutex_;
  std::array<std::deque<InboxMessage>, 3> queues_;
  QueueMode mode_;
  std::uint64_t next_id_ = 1;
};

}  // namespace zeta::agent_framework::runtime
