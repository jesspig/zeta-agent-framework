#pragma once

#include <future>
#include <set>
#include <string_view>
#include <type_traits>

#include "zeta/agent_framework/inbox.hpp"

namespace zeta::agent_framework::runtime {

enum class EventType {
  AgentStart,
  AgentEnd,
  TurnStart,
  TurnEnd,
  MessageStart,
  MessageUpdate,
  MessageEnd,
  ToolExecutionStart,
  ToolExecutionUpdate,
  ToolExecutionEnd,
  RunError
};
inline constexpr std::array<std::string_view, 11> event_types{
    "agent_start",
    "agent_end",
    "turn_start",
    "turn_end",
    "message_start",
    "message_update",
    "message_end",
    "tool_execution_start",
    "tool_execution_update",
    "tool_execution_end",
    "run_error"};

struct Event {
  EventType type;
  AgentMessage message{};
  std::vector<AgentMessage> messages{}, tool_results{};
  Value assistant_message_event{};
  std::string tool_call_id{}, tool_name{};
  std::optional<Value> args{};
  Value partial_result{}, result{};
  bool is_error = false;
  std::optional<double> duration_ms{};
  AgentError error{};
};

struct AgentState {
  std::string system_prompt;
  bool is_streaming = false;
  std::optional<AgentMessage> streaming_message;
  std::set<std::string> pending_tool_calls;
  std::vector<AgentMessage> messages;
  std::optional<std::string> error_message;
  std::optional<Value> usage;
  std::optional<double> duration_ms;
  std::optional<std::string> response_id;
  std::optional<Value> model;
  std::optional<std::string> thinking_level;
  std::vector<Value> tools;
};

std::optional<Value> merge_usage(std::optional<Value> base,
                                 const std::optional<Value>& next);
std::optional<Value> aggregate_usage(const std::vector<AgentMessage>& messages);
std::string replay_system_prompt(const std::vector<AgentMessage>& messages);
AgentState reduce_state(AgentState state, const Event& event);

class EventStream {
 public:
  explicit EventStream(AgentState initial = {});
  AgentState get_state() const;
  template <class F>
  SubscriptionId subscribe(F fn) {
    return add([fn = std::move(fn)](const Event& event,
                                    const CancellationToken& token) mutable
                   -> std::shared_future<void> {
      using Result =
          std::invoke_result_t<F&, const Event&, const CancellationToken&>;
      if constexpr (std::is_void_v<Result>) {
        fn(event, token);
        return {};
      } else {
        return fn(event, token);
      }
    });
  }
  bool unsubscribe(SubscriptionId id);
  std::size_t listener_count() const;
  std::shared_future<void> emit(Event event, CancellationToken token = {});
  std::shared_future<void> wait_for_idle() const;
  void reset(AgentState next = {});

 private:
  using Listener = std::function<std::shared_future<void>(
      const Event&, const CancellationToken&)>;
  SubscriptionId add(Listener listener);
  struct Barrier;
  mutable std::mutex mutex_;
  AgentState state_;
  std::map<SubscriptionId, std::shared_ptr<Listener>> listeners_;
  SubscriptionId next_id_ = 1;
  std::shared_ptr<Barrier> barrier_;
};

}  // namespace zeta::agent_framework::runtime
