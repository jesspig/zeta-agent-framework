#pragma once
#include <functional>

#include "zeta/agent_framework/workspace.hpp"
namespace zeta::agent_framework {
struct CompactionBudget {
  double total_context_limit = 0, compaction_threshold = 0;
  std::optional<double> peak_live_context_tokens;
};
enum class CompactionMode { EoCC, SAC };
enum class BudgetDecision { Ok, Compact, Exceeded };
AgentResult<CompactionBudget> resolve_compaction_budget(
    double limit, std::optional<double> threshold = {},
    std::optional<double> max_output_bytes = {},
    CompactionMode mode = CompactionMode::EoCC);
AgentResult<BudgetDecision> check_budget(const CompactionBudget&,
                                         double tokens);
class BudgetTracker {
 public:
  explicit BudgetTracker(CompactionBudget budget) : budget_(budget) {}
  AgentResult<BudgetDecision> observe(double tokens);
  double peak() const { return peak_; }
  BudgetDecision decision() const { return decision_; }

 private:
  CompactionBudget budget_;
  double peak_ = 0;
  BudgetDecision decision_ = BudgetDecision::Ok;
};
struct CompactionUsage {
  double input_tokens = 0, output_tokens = 0, total_tokens = 0, peak_tokens = 0;
  std::size_t compaction_count = 0;
  double pre_token_count = 0, post_token_count = 0;
};
struct CompactionEvent {
  std::string type;
  double threshold = 0, pre_token_count = 0, post_token_count = 0;
  Uris uris;
  CompactionUsage usage;
  std::string reason, code;
};
struct CompactionOptions {
  CompactionBudget budget;
  Workspace workspace = create_memory_workspace_store();
  ByteLimit max_output_bytes;
  std::function<AgentStatus(const Lineage&)> persist;
  std::function<double(const SurfaceEntries&)> count_tokens;
  std::function<SemanticRecap(const SurfaceEntries&, const Uris&)> build_recap =
      classify_recap;
  std::function<void(const CompactionEvent&)> emit;
  std::shared_ptr<BudgetTracker> tracker;
};
class CompactionListener {
 public:
  explicit CompactionListener(CompactionOptions options)
      : options_(std::move(options)) {}
  // Returns the replaced prefix length, or zero for a skipped replacement.
  AgentResult<std::size_t> on_agent_end(SessionSurface& surface,
                                        const CancellationToken& token) const;

 private:
  CompactionOptions options_;
};
}  // namespace zeta::agent_framework
