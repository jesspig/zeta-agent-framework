#include <algorithm>
#include <future>
#include <map>
#include <queue>
#include <set>
#include <zeta/agent_framework/hooks.hpp>
namespace zeta::agent_framework {
Disposer HookChain::add(HookFn fn, std::optional<int> priority,
                        std::optional<std::string> name,
                        std::vector<std::string> deps) {
  if (!fn) throw std::invalid_argument("HookChain.add: expected a function");
  auto id = sequence_++;
  entries_->push_back({std::move(fn),
                       priority.value_or(options_.default_priority),
                       id,
                       name.value_or(options_.name + "#" + std::to_string(id)),
                       std::move(deps),
                       PluginStatus::Active,
                       {}});
  return [weak = std::weak_ptr(entries_), id] {
    if (auto entries = weak.lock())
      std::erase_if(*entries, [id](auto& e) { return e.order == id; });
  };
}
HookChain::Graph HookChain::resolve() const {
  Graph graph;
  const auto& entries = *entries_;
  const size_t n = entries.size();
  std::map<std::string, size_t> exact, suffix;
  for (size_t i = 0; i < n; ++i) {
    const auto& name = entries[i].name;
    exact.emplace(name, i);
    for (size_t j = 0; j < name.size(); ++j)
      if (name[j] == ':') {
        auto [it, unique] = suffix.emplace(name.substr(j + 1), i);
        if (!unique) it->second = n;
      }
  }
  std::vector<std::vector<size_t>> deps(n), children(n);
  for (size_t i = 0; i < n; ++i)
    for (auto& dep : entries[i].depends_on) {
      if (exact.contains(dep))
        deps[i].push_back(exact.at(dep));
      else if (suffix.contains(dep) && suffix.at(dep) != n)
        deps[i].push_back(suffix.at(dep));
    }
  std::set<std::string> failed;
  std::map<std::string, int> state;
  std::vector<std::string> stack;
  auto visit = [&](auto&& self, size_t i) -> void {
    auto& name = entries[i].name;
    state[name] = 1;
    stack.push_back(name);
    for (auto j : deps[i]) {
      auto& target = entries[j].name;
      if (!state[target])
        self(self, j);
      else if (state[target] == 1) {
        std::vector<std::string> cycle(
            std::find(stack.begin(), stack.end(), target), stack.end());
        cycle.push_back(target);
        failed.insert(cycle.begin(), cycle.end());
        graph.cycles.push_back({options_.name, name, std::move(cycle)});
      }
    }
    stack.pop_back();
    state[name] = 2;
  };
  for (size_t i = 0; i < n; ++i)
    if (!state[entries[i].name]) visit(visit, i);
  auto later = [&](size_t i, size_t j) {
    return std::tie(entries[i].priority, i) > std::tie(entries[j].priority, j);
  };
  std::priority_queue<size_t, std::vector<size_t>, decltype(later)> ready(
      later);
  std::vector<size_t> degree(n);
  for (size_t i = 0; i < n; ++i) {
    if (failed.contains(entries[i].name)) continue;
    for (auto j : deps[i])
      if (!failed.contains(entries[j].name)) {
        ++degree[i];
        children[j].push_back(i);
      }
    if (!degree[i]) ready.push(i);
  }
  while (!ready.empty()) {
    auto i = ready.top();
    ready.pop();
    graph.ordered.push_back(entries[i]);
    for (auto j : children[i])
      if (!--degree[j]) ready.push(j);
  }
  for (size_t i = 0; i < n; ++i)
    if (degree[i] || failed.contains(entries[i].name)) {
      auto& e = graph.failed.emplace_back(entries[i]);
      e.status = PluginStatus::Failed;
      e.failure_reason = "HOOK_CYCLE";
    }
  return graph;
}
void HookChain::record(size_t index, const HookEntry& entry) {
  HookFailure f{index, entry.name, {}, {}};
  try {
    throw;
  } catch (const std::exception& ex) {
    f.error = std::current_exception();
    f.message = ex.what();
  } catch (const std::string& s) {
    f.message = s;
  } catch (const char* s) {
    f.message = s ? s : "null";
  } catch (int i) {
    f.message = std::to_string(i);
  } catch (...) {
    f.message = "unknown hook failure";
  }
  bool normalized = !f.error;
  if (normalized) {
    try {
      throw std::runtime_error(f.message);
    } catch (...) {
      f.error = std::current_exception();
    }
  }
  failures_.push_back(f);
  if (options_.on_error) options_.on_error(f);
}
void HookChain::run_each_with(HookEntries entries, const Value& input,
                              const CancellationToken& token,
                              HookVisitor visit) {
  failures_.clear();
  for (size_t i = 0; i < entries.size(); ++i) {
    auto& e = entries[i];
    try {
      visit(e.fn(input, token), e);
    } catch (...) {
      record(i, e);
    }
    if (options_.rethrow && !failures_.empty())
      std::rethrow_exception(failures_.front().error);
  }
}
Value HookChain::run_with(HookEntries entries, Value input,
                          const CancellationToken& token, bool reverse) {
  failures_.clear();
  if (reverse) std::reverse(entries.begin(), entries.end());
  bool parallel = mode() == HookDispatchMode::Parallel;
  std::vector<std::future<std::optional<Value>>> pending;
  if (parallel)
    for (auto& e : entries)
      pending.push_back(std::async(std::launch::async, e.fn, input, token));
  for (size_t i = 0; i < entries.size(); ++i) {
    auto& e = entries[i];
    try {
      auto v = parallel ? pending[i].get() : e.fn(input, token);
      if (v) input = std::move(*v);
    } catch (...) {
      record(i, e);
    }
    if (!parallel && options_.rethrow && !failures_.empty())
      std::rethrow_exception(failures_.front().error);
  }
  if (parallel && options_.rethrow && !failures_.empty())
    throw HookAggregateError(name(), failures_);
  return input;
}
}  // namespace zeta::agent_framework
