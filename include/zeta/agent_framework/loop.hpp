#pragma once

#include "zeta/agent_framework/decision.hpp"

namespace zeta::agent_framework::runtime {

inline constexpr std::array<std::string_view, 11> run_loop_steps{
    "prepareNextTurn",
    "declareToolChanges",
    "prepareRequest",
    "streamAssistant",
    "hardExitCheck",
    "executeToolCalls",
    "appendToolResultsAndFinishTurn",
    "decisionEnd",
    "decisionContinue",
    "outerFollowUpOrBreak",
    "emitAgentEnd"};

enum class StopReason { Stop, Length, Error, Aborted };
enum class Action { Continue, End };
enum class SourcePollPhase { PrepareNextTurn, FinishTurn };
using Messages = std::vector<AgentMessage>;
using Calls = std::vector<ToolCallRequest>;
struct AssistantResult {
  AgentMessage message{};
  Calls tool_calls{};
  StopReason stop_reason = StopReason::Stop;
  std::vector<Value> updates{};
  AgentError error{};
  std::optional<Value> usage{};
  std::optional<double> duration_ms{};
  std::optional<std::string> response_id{};
};
struct LastTurn {
  AgentMessage message;
  Messages tool_results;
};
struct NextTurnUpdate {
  std::optional<Value> context;
  Messages messages;
  std::optional<std::string> model, thinking_level;
};
struct Request : NextTurnUpdate {
  std::optional<Value> payload;
};
struct ToolResult {
  std::string call_id;
  AgentMessage message;
  std::string tool{};
  std::optional<Value> args{};
  bool is_error = false, terminate = false;
  std::vector<Value> updates{};
  std::optional<double> duration_ms{};
};
using ToolResults = std::vector<ToolResult>;
using CompletionSink = std::function<void(const ToolResult&)>;
using PartialSink = std::function<void(const AgentMessage&)>;

// Callers may supply synchronous hooks or futures. Consume futures at the
// stage boundary so all borrowed arguments live through completion.
template <class R, class... Args>
class Stage {
 public:
  Stage() = default;
  template <class F>
    requires(!std::is_same_v<std::decay_t<F>, Stage>)
  Stage(F fn)
      : fn_([fn = std::move(fn)](Args... args) mutable -> R {
          using T = std::invoke_result_t<F&, Args...>;
          if constexpr (std::is_void_v<T>) {
            fn(args...);
            return R();
          } else if constexpr (requires(T value) { value.get(); }) {
            if constexpr (std::is_void_v<decltype(std::declval<T>().get())>) {
              fn(args...).get();
              return R();
            } else
              return fn(args...).get();
          } else
            return fn(args...);
        }) {}
  explicit operator bool() const { return bool(fn_); }
  R operator()(Args... args) const { return fn_(args...); }

 private:
  std::function<R(Args...)> fn_;
};

struct LoopRuntime {
  using Signal = const CancellationToken&;
  Inbox& inbox;
  EventStream& events;
  CancellationToken signal{};
  Stage<NextTurnUpdate, const LastTurn&, Signal> prepare_next_turn;
  Stage<void, SourcePollPhase, Signal> poll_sources;
  Stage<Messages, Signal> declare_tool_changes;
  Stage<std::optional<Request>, const Request&, Signal> prepare_request;
  Stage<AssistantResult, const Request&, const PartialSink&, Signal>
      stream_assistant;
  Stage<ToolResults, const Calls&, Signal> execute_tool_calls;
  Stage<ToolResults, const Calls&, Signal, const CompletionSink&> tool_pipeline;
  Stage<std::optional<Action>, const LastTurn&, Signal> finish_turn;
  std::function<std::optional<Action>(const AgentState&, const LastTurn&)>
      decide;
  std::function<Decision(const AgentState&, const LastTurn&)> decision;
  DecisionWaterfall* waterfall = nullptr;
  Stage<Messages, Signal> poll_follow_up;
  std::optional<std::size_t> turn_budget;
  std::function<void(std::string_view)> on_step;
};

AgentState run_loop(LoopRuntime& runtime);

}  // namespace zeta::agent_framework::runtime
