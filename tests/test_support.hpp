#pragma once

// Minimal test harness and test doubles. Doubles live only in tests;
// the library itself never ships a model or tool implementation.

#include <cstdio>
#include <deque>
#include <string>
#include <vector>

#include "zeta/agent_framework/agent_framework.hpp"

namespace ztest {

inline int checks = 0;
inline int failures = 0;

inline void report_failure(const char* expr, const char* file, int line) {
  ++failures;
  std::printf("FAIL %s:%d: %s\n", file, line, expr);
}

inline int finish(const char* name) {
  std::printf("%s: %d checks, %d failures\n", name, checks, failures);
  return failures == 0 ? 0 : 1;
}

}  // namespace ztest

#define CHECK(expr)                                                        \
  do {                                                                     \
    ++::ztest::checks;                                                     \
    if (!(expr)) ::ztest::report_failure(#expr, __FILE__, __LINE__);       \
  } while (0)

#define CHECK_CONTAINS(text, needle)                                       \
  do {                                                                     \
    ++::ztest::checks;                                                     \
    if ((text).find(needle) == std::string::npos) {                        \
      ::ztest::report_failure("contains: " #text " ~ " #needle, __FILE__,  \
                              __LINE__);                                   \
      std::printf("  text: %s\n  needle: %s\n", (text).c_str(), (needle)); \
    }                                                                      \
  } while (0)

namespace ztest {

using namespace zeta::agent_framework;

// Deterministic model double.
// - last message User "echo..." -> finished text "echo:<content>"
// - User "call:<tool>:<argtext>" -> one tool call with {"text": argtext}
// - last message Tool -> finished "saw-tool:<content>"
// - last message Decision -> finished "saw-decision:<content>"
class EchoModel final : public IModel {
 public:
  int calls = 0;
  std::vector<std::vector<Message>> seen;

  ModelResult next_turn(const ModelContext& context,
                        const CancellationToken& token) override {
    ++calls;
    seen.push_back(context.messages);
    if (token.cancelled()) {
      return ModelResult::failure(kAgentCancelledError, "cancelled");
    }
    if (context.messages.empty()) {
      return ModelResult::success(ModelTurn{"empty-context", {}, true});
    }
    const Message& last = context.messages.back();
    if (last.role == Role::User) {
      const std::string prefix = "call:";
      if (last.content.rfind(prefix, 0) == 0) {
        std::string rest = last.content.substr(prefix.size());
        std::string tool = rest;
        std::string arg;
        const auto sep = rest.find(':');
        if (sep != std::string::npos) {
          tool = rest.substr(0, sep);
          arg = rest.substr(sep + 1);
        }
        ToolCallRequest call;
        call.id = "call-" + std::to_string(++tool_calls_);
        call.name = tool;
        call.arguments = Value::object({{"text", Value::string(arg)}});
        return ModelResult::success(ModelTurn{"", {call}, false});
      }
      return ModelResult::success(
          ModelTurn{"echo:" + last.content, {}, true});
    }
    if (last.role == Role::Tool) {
      return ModelResult::success(
          ModelTurn{"saw-tool:" + last.content, {}, true});
    }
    if (last.role == Role::Decision) {
      return ModelResult::success(
          ModelTurn{"saw-decision:" + last.content, {}, true});
    }
    return ModelResult::success(ModelTurn{"done:" + last.content, {}, true});
  }

 private:
  int tool_calls_ = 0;
};

// Returns queued turns in order, then a finished marker turn.
class ScriptedModel final : public IModel {
 public:
  explicit ScriptedModel(std::vector<ModelTurn> script)
      : script_(script.begin(), script.end()) {}
  int calls = 0;
  std::vector<std::vector<Message>> seen;

  ModelResult next_turn(const ModelContext& context,
                        const CancellationToken&) override {
    ++calls;
    seen.push_back(context.messages);
    if (script_.empty()) {
      return ModelResult::success(ModelTurn{"script-exhausted", {}, true});
    }
    ModelTurn turn = script_.front();
    script_.pop_front();
    return ModelResult::success(turn);
  }

 private:
  std::deque<ModelTurn> script_;
};

inline bool history_contains(const std::vector<Message>& history,
                             Role role, const std::string& needle) {
  for (const auto& m : history) {
    if (m.role == role &&
        m.content.find(needle) != std::string::npos) {
      return true;
    }
  }
  return false;
}

inline int history_index(const std::vector<Message>& history, Role role,
                         const std::string& needle) {
  for (std::size_t i = 0; i < history.size(); ++i) {
    if (history[i].role == role &&
        history[i].content.find(needle) != std::string::npos) {
      return static_cast<int>(i);
    }
  }
  return -1;
}

}  // namespace ztest
