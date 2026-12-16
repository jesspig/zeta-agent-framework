#pragma once
#include <exception>
#include <functional>
#include <memory>
#include <optional>
#include <stdexcept>
#include <string>
#include <vector>
#include <zeta/agent_framework/cancellation.hpp>
#include <zeta/runtime/value.hpp>
namespace zeta::agent_framework {
using ::zeta::runtime::Value;
using Disposer = std::function<void()>;
using HookFn =
    std::function<std::optional<Value>(const Value&, const CancellationToken&)>;
enum class PluginStatus { Active, Failed };
struct HookEntry {
  HookFn fn;
  int priority;
  size_t order;
  std::string name;
  std::vector<std::string> depends_on;
  PluginStatus status = PluginStatus::Active;
  std::string failure_reason;
};
using HookEntries = std::vector<HookEntry>;
struct HookCycleFailure {
  std::string chain, name;
  std::vector<std::string> cycle;
};
enum class HookDispatchMode { Serial, Parallel };
struct HookFailure {
  size_t index;
  std::string name, message;
  std::exception_ptr error;
};
struct HookAggregateError : std::runtime_error {
  std::vector<HookFailure> failures;
  HookAggregateError(std::string name, std::vector<HookFailure> errors)
      : std::runtime_error(name + ": hook failures"),
        failures(std::move(errors)) {}
};
using HookVisitor =
    std::function<void(const std::optional<Value>&, const HookEntry&)>;
struct HookChainOptions {
  std::string name = "hook";
  int default_priority = 100;
  HookDispatchMode mode = HookDispatchMode::Serial;
  bool rethrow = false;
  std::function<void(const HookFailure&)> on_error;
};
class HookChain {
  struct Graph {
    HookEntries ordered, failed;
    std::vector<HookCycleFailure> cycles;
  };
  Graph resolve() const;
  HookChainOptions options_;
  size_t sequence_ = 0;
  std::shared_ptr<HookEntries> entries_ = std::make_shared<HookEntries>();

 public:
  explicit HookChain(HookChainOptions options = {})
      : options_(std::move(options)) {}
  HookChain(const HookChain&) = delete;
  HookChain& operator=(const HookChain&) = delete;
  Disposer add(HookFn fn, std::optional<int> priority = {},
               std::optional<std::string> name = {},
               std::vector<std::string> depends_on = {});
  size_t size() const { return entries_->size(); }
  size_t active_size() const { return snapshot().size(); }
  HookEntries snapshot() const { return resolve().ordered; }
  HookEntries failed_entries() const { return resolve().failed; }
  std::vector<HookCycleFailure> cycles() const { return resolve().cycles; }
  std::vector<std::string> names() const {
    std::vector<std::string> out;
    for (auto& e : snapshot()) out.push_back(e.name);
    return out;
  }
  auto mode() const { return options_.mode; }
  const auto& name() const { return options_.name; }
  std::vector<HookFailure> last_failures() const { return failures_; }
  Value run(Value input, const CancellationToken& token = {},
            bool reverse = false) {
    return run_with(snapshot(), std::move(input), token, reverse);
  }
  Value run_with(HookEntries entries, Value input,
                 const CancellationToken& token = {}, bool reverse = false);
  void run_each(const Value& input, const CancellationToken& token,
                HookVisitor visit) {
    run_each_with(snapshot(), input, token, std::move(visit));
  }
  void run_each_with(HookEntries entries, const Value& input,
                     const CancellationToken& token, HookVisitor visit);
  void dispose_all() {
    while (!entries_->empty()) entries_->pop_back();
  }
  void clear() {
    dispose_all();
    failures_.clear();
  }

 private:
  std::vector<HookFailure> failures_;
  void record(size_t index, const HookEntry& entry);
};
}  // namespace zeta::agent_framework
