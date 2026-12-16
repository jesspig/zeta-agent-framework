#include "zeta/agent_framework/decision.hpp"

#include <stdexcept>

namespace zeta::agent_framework::runtime {

Decision next_action(const AgentState& state) {
  if (state.error_message) return {DecisionKind::Exit, *state.error_message};
  const auto& pending = state.pending_tool_calls;
  if (!pending.empty())
    return {DecisionKind::Acting, {}, {pending.begin(), pending.end()}};
  return {DecisionKind::Reasoning,
          "messages:" + std::to_string(state.messages.size())};
}

std::string describe_decision(const Decision& decision) {
  if (decision.kind == DecisionKind::Exit) return "exit:" + decision.text;
  if (decision.kind == DecisionKind::Reasoning)
    return "reasoning:" + decision.text;
  std::string out = "acting:";
  for (const auto& id : decision.tool_call_ids) {
    if (&id != &decision.tool_call_ids.front()) out += ",";
    out += id;
  }
  return out;
}

bool DecisionWaterfall::remove(SubscriptionId id) {
  std::lock_guard lock(mutex_);
  return hooks_.erase(id) != 0;
}

std::size_t DecisionWaterfall::size() const {
  std::lock_guard lock(mutex_);
  return hooks_.size();
}

Decision DecisionWaterfall::run(Decision current,
                                const DecisionContext& context) const {
  std::vector<std::shared_ptr<Hook>> snapshot;
  {
    std::lock_guard lock(mutex_);
    for (const auto& [id, hook] : hooks_) snapshot.push_back(hook);
  }
  for (const auto& hook : snapshot) {
    auto next = std::make_shared<std::optional<Decision>>();
    (*hook)(
        current,
        [next](Decision value) {
          if (*next) throw std::logic_error("waterfall next() 重复调用");
          *next = std::move(value);
        },
        context);
    if (*next) current = std::move(**next);
  }
  return current;
}

}  // namespace zeta::agent_framework::runtime
