#include <zeta/agent_framework/agent_framework.hpp>
#include <zeta/framework/framework.hpp>
int main() {
  namespace rt = zeta::agent_framework::runtime;
  rt::Inbox queue(rt::QueueMode::Interrupt);
  queue.inject({});
  auto next = queue.steer({});
  auto item = queue.claim(rt::QueueTarget::NextTurn);
  auto link = zeta::framework::objects::memory_link_pair();
  link.first.close();
  return item && item->id == next.id && !queue.size(rt::QueueTarget::NextStep) ? 0 : 1;
}
