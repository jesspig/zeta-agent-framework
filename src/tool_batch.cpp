#include <algorithm>
#include <set>

#include "zeta/agent_framework/tool_pipeline.hpp"

namespace zeta::agent_framework {

ToolDeclarationDelta declare_tool_changes(
    const std::vector<std::string>& previous,
    const std::vector<std::string>& next, std::string prompt) {
  std::set<std::string> before(previous.begin(), previous.end()), after;
  ToolDeclarationDelta delta;
  for (const auto& name : next)
    if (after.insert(name).second && !before.contains(name))
      delta.tools_added.push_back(name);
  for (const auto& name : previous)
    if (before.erase(name) && !after.contains(name))
      delta.tools_removed.push_back(name);
  if (!delta.tools_added.empty() || !delta.tools_removed.empty() ||
      !prompt.empty()) {
    if (!prompt.empty()) prompt += "\n";
    prompt += "tools: ";
    for (auto it = after.begin(); it != after.end(); ++it) {
      if (it != after.begin()) prompt += ", ";
      prompt += *it;
    }
    delta.messages.push_back(std::move(prompt));
  }
  return delta;
}

bool should_terminate_tool_batch(
    const std::vector<NormalizedToolResult>& results) {
  return !results.empty() &&
         std::all_of(results.begin(), results.end(),
                     [](const auto& item) { return item.terminate; });
}

ToolExecutionMode ToolRegistry::resolve_tool_execution_mode(
    const std::vector<ToolCallRequest>& batch, const BatchContext& ctx) const {
  if (ctx.tool_execution) return *ctx.tool_execution;
  for (const auto& call : batch) {
    if (call.execution_mode == ToolExecutionMode::Sequential)
      return ToolExecutionMode::Sequential;
    auto tool = find_tool(call.name);
    if (tool && tool->execution_mode == ToolExecutionMode::Sequential)
      return ToolExecutionMode::Sequential;
  }
  return ToolExecutionMode::Parallel;
}

namespace {
NormalizedToolResult blocked(ToolCallRequest call, const std::string& reason,
                             bool budget = false) {
  auto result = NormalizedToolResult::failure(
      ToolStage::Validation, reason, reason.substr(0, reason.find(':')));
  if (budget) call.arguments = normalize_tool_args(call.arguments);
  result.output = budget ? Value::string(reason)
                         : Value::object({{"error", Value::string(reason)}});
  return create_tool_result_message(call, std::move(result));
}

// Tasks finish independently. Serialize callbacks into the host event stream.
std::vector<NormalizedToolResult> run_level(
    const ToolRegistry& registry, const std::vector<ToolCallRequest>& calls,
    const std::vector<Preparation>& prepared, const CancellationToken& token,
    const BatchContext& ctx, bool sequential) {
  std::mutex publication;
  auto run = [&](std::size_t i) {
    try {
      const auto& item = prepared[i];
      NormalizedToolResult result;
      if (auto p = std::get_if<PreparedToolCall>(&item)) {
        auto executed = registry.execute_prepared_tool_call(*p, token, ctx);
        result = registry.finalize_executed_tool_call(std::move(executed),
                                                      token, ctx);
      } else {
        result = std::get<NormalizedToolResult>(item);
      }
      std::lock_guard lock(publication);
      return registry.publish_result(std::move(result), ctx);
    } catch (const std::exception& e) {
      return blocked(calls[i], std::string("TOOL_BATCH_REJECTED: ") + e.what());
    } catch (...) {
      return blocked(calls[i], "TOOL_BATCH_REJECTED: unknown exception");
    }
  };
  std::vector<std::future<NormalizedToolResult>> pending;
  std::vector<NormalizedToolResult> results;
  for (std::size_t i = 0; i < prepared.size(); ++i) {
    if (sequential)
      results.push_back(run(i));
    else
      pending.push_back(std::async(std::launch::async, run, i));
  }
  for (auto& item : pending) results.push_back(item.get());
  return results;
}
}  // namespace

std::vector<NormalizedToolResult> ToolRegistry::execute_batch(
    const std::vector<ToolCallRequest>& batch, const CancellationToken& token,
    const BatchContext& ctx) const {
  const bool sequential =
      resolve_tool_execution_mode(batch, ctx) == ToolExecutionMode::Sequential;
  std::vector<Preparation> prepared;
  std::vector<NormalizedToolResult> results;
  for (std::size_t i = 0; i < batch.size(); ++i) {
    const auto& call = batch[i];
    if (ctx.max_tool_calls && i >= *ctx.max_tool_calls)
      prepared.emplace_back(blocked(call, "TOOL_CALL_BUDGET_EXCEEDED", true));
    else
      prepared.push_back(prepare_tool_call(call, token, ctx));
    if (sequential) {
      results.push_back(
          run_level(*this, {call}, prepared, token, ctx, true).front());
      prepared.clear();
    }
  }
  if (sequential) return results;
  return run_level(*this, batch, prepared, token, ctx, false);
}

std::vector<NormalizedToolResult> ToolRegistry::execute_conditional_batch(
    const std::vector<ToolCallRequest>& batch, const CancellationToken& token,
    const BatchContext& ctx) const {
  const bool stopped = ctx.controller && ctx.controller->terminated();
  const bool sequential =
      resolve_tool_execution_mode(batch, ctx) == ToolExecutionMode::Sequential;
  std::map<std::string, NormalizedToolResult> done;
  std::map<std::string, const ToolCallRequest*> remaining;
  std::vector<std::string> order;
  for (const auto& call : batch) {
    if (!remaining.contains(call.id)) order.push_back(call.id);
    remaining[call.id] = &call;
  }
  while (!remaining.empty()) {
    std::vector<ToolCallRequest> level;
    for (const auto& id : order) {
      if (!remaining.contains(id)) continue;
      const auto& call = *remaining.at(id);
      if (std::none_of(
              call.depends_on.begin(), call.depends_on.end(),
              [&](const auto& dep) { return remaining.contains(dep); }))
        level.push_back(call);
    }
    if (level.empty())
      for (const auto& id : order)
        if (remaining.contains(id)) level.push_back(*remaining.at(id));
    std::vector<Preparation> prepared;
    for (const auto& call : level) {
      remaining.erase(call.id);
      auto unmet = [&](const auto& dep) {
        return !done.contains(dep) || !done.at(dep).ok;
      };
      if (stopped)
        prepared.emplace_back(blocked(call, "BATCH_TERMINATED"));
      else if (std::any_of(call.depends_on.begin(), call.depends_on.end(),
                           unmet))
        prepared.emplace_back(blocked(call, "TOOL_DEPENDENCY_UNSATISFIED"));
      else
        prepared.push_back(prepare_tool_call(call, token, ctx));
    }
    auto settled = run_level(*this, level, prepared, token, ctx, sequential);
    for (std::size_t i = 0; i < level.size(); ++i)
      done[level[i].id] = std::move(settled[i]);
  }
  std::vector<NormalizedToolResult> results;
  for (const auto& call : batch) results.push_back(done.at(call.id));
  if (ctx.controller && should_terminate_tool_batch(results))
    ctx.controller->terminate("all-terminated");
  return results;
}

}  // namespace zeta::agent_framework
