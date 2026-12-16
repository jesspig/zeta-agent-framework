#include "test_support.hpp"
#include "zeta/agent_framework/inbox.hpp"

namespace rt = zeta::agent_framework::runtime;
using zeta::agent_framework::Role;
using zeta::framework::Value;

int main() {
  using Q = rt::QueueTarget;
  rt::Inbox box;
  CHECK(box.mode() == rt::QueueMode::All);
  auto a = box.inject({Role::User, Value::string("one")});
  auto b = box.inject({Role::User, Value::string("two")});
  CHECK(box.peek(Q::NextStep) == a);
  CHECK(box.claim(Q::NextStep) == a);
  CHECK(box.claim(Q::NextStep) == b);
  CHECK(!box.claim(Q::NextStep));
  auto first = box.steer(a.body);
  auto second = box.steer(b.body);
  auto follow = box.follow_up(a.body);
  CHECK(follow.id == 5);
  CHECK(box.poll(Q::NextTurn) ==
        std::vector<rt::InboxMessage>({first, second}));
  box.set_mode(rt::QueueMode::Step);
  box.follow_up(b.body);
  CHECK(box.poll(Q::FollowUp) == std::vector<rt::InboxMessage>{follow});
  CHECK(box.size(Q::FollowUp) == 1);
  box.inject(a.body);
  auto old = box.steer(b.body);
  box.set_mode(rt::QueueMode::Interrupt);
  auto urgent = box.steer(a.body);
  CHECK(box.size(Q::NextStep) == 0);
  CHECK(box.poll(Q::NextTurn) == std::vector<rt::InboxMessage>({urgent, old}));
  CHECK(box.size(Q::FollowUp) == 1);
  box.clear(Q::FollowUp);
  CHECK(!box.peek(Q::FollowUp));
  return ztest::finish("runtime_inbox");
}
