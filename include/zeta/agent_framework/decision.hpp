#pragma once

#include "zeta/agent_framework/events.hpp"

namespace zeta::agent_framework::runtime {

enum class DecisionKind { Reasoning, Acting, Exit };
struct Decision {
  DecisionKind kind = DecisionKind::Reasoning;
  std::string text{};
  std::vector<std::string> tool_call_ids{};
};
Decision next_action(const AgentState& state);
std::string describe_decision(const Decision& decision);

struct DecisionContext {
  const AgentState& state;
  const Event& event;
};

class DecisionWaterfall {
 public:
  using Next = std::function<void(Decision)>;
  using Hook =
      std::function<void(const Decision&, Next, const DecisionContext&)>;
  template <class F>
  SubscriptionId add(F fn) {
    std::lock_guard lock(mutex_);
    auto id = next_id_++;
    hooks_[id] = std::make_shared<Hook>(
        [fn = std::move(fn)](const Decision& value, Next next,
                             const DecisionContext& context) mutable {
          if constexpr (std::is_void_v<std::invoke_result_t<
                            F&, const Decision&, Next, const DecisionContext&>>)
            fn(value, std::move(next), context);
          else
            fn(value, std::move(next), context).get();
        });
    return id;
  }
  bool remove(SubscriptionId id);
  std::size_t size() const;
  Decision run(Decision initial, const DecisionContext& context) const;

 private:
  mutable std::mutex mutex_;
  SubscriptionId next_id_ = 1;
  std::map<SubscriptionId, std::shared_ptr<Hook>> hooks_;
};

}  // namespace zeta::agent_framework::runtime
