#include "zeta/agent_framework/compaction.hpp"

#include <algorithm>
#include <cmath>

#include "zeta/runtime/json.hpp"
namespace zeta::agent_framework {
AgentResult<BudgetDecision> check_budget(const CompactionBudget& b,
                                         double tokens) {
  using Result = AgentResult<BudgetDecision>;
  auto limit = b.total_context_limit, t = b.compaction_threshold,
       p = b.peak_live_context_tokens.value_or(1);
  if (!std::isfinite(limit) || !std::isfinite(t) || !std::isfinite(p) ||
      p <= 0 || t <= 0 || limit <= t || !std::isfinite(tokens) || tokens < 0)
    return Result::failure(kAgentStateError,
                           "invalid budget or live token count");
  return Result::success(tokens > limit ? BudgetDecision::Exceeded
                         : tokens >= t  ? BudgetDecision::Compact
                                        : BudgetDecision::Ok);
}
AgentResult<CompactionBudget> resolve_compaction_budget(
    double limit, std::optional<double> threshold, std::optional<double> bytes,
    CompactionMode mode) {
  using Result = AgentResult<CompactionBudget>;
  if ((mode != CompactionMode::EoCC && mode != CompactionMode::SAC) ||
      !std::isfinite(threshold.value_or(0)) ||
      !std::isfinite(bytes.value_or(0)) || bytes.value_or(0) < 0)
    return Result::failure(kAgentStateError, "invalid compaction settings");
  double requested =
      threshold.value_or(mode == CompactionMode::SAC ? 1 : limit * .75);
  if (bytes) requested = std::min(requested, limit - *bytes);
  CompactionBudget b{limit, std::max(1., std::floor(requested)), {}};
  auto check = check_budget(b, 0);
  if (!check.ok())
    return Result::failure(check.error.code, check.error.message);
  return Result::success(b);
}
AgentResult<BudgetDecision> BudgetTracker::observe(double tokens) {
  auto result = check_budget(budget_, tokens);
  if (result.ok()) {
    peak_ = std::max(peak_, tokens);
    decision_ = *result.value;
  }
  return result;
}
namespace {
double count_default(const SurfaceEntries& entries) {
  double tokens = 0;
  for (auto& entry : entries) {
    auto encoded = SessionSnapshot{{entry}, {}}.to_value();
    auto& item = encoded.find("entries")->as_array()->front();
    auto json = runtime::serialize_json(*item.find(
        std::holds_alternative<Message>(entry) ? "message" : "uris"));
    if (!json.ok()) return -1;
    std::size_t units = 0;
    for (unsigned char c : *json.text)
      if ((c & 192) != 128) units += c >= 240 ? 2 : 1;
    tokens += (units + 3) / 4;
  }
  return tokens;
}
}  // namespace
AgentResult<std::size_t> CompactionListener::on_agent_end(
    SessionSurface& surface, const CancellationToken& token) const {
  using Result = AgentResult<std::size_t>;
  const auto& opt = options_;
  auto count = opt.count_tokens ? opt.count_tokens : count_default;
  SessionSnapshot before;
  std::vector<std::uint64_t> ids;
  std::uint64_t replacement = 0;
  std::size_t lineage_index = 0;
  {
    std::lock_guard lock(surface.mutex_);
    before = surface.state_;
    ids = surface.identities_;
  }
  CompactionEvent event;
  event.threshold = opt.budget.compaction_threshold;
  auto fire = [&](const char* type) {
    event.type = type;
    if (opt.emit) opt.emit(event);
  };
  std::size_t replaced = 0;
  auto fail = [&](std::string code, std::string reason) {
    if (replaced) {
      std::lock_guard lock(surface.mutex_);
      if (!surface.identities_.empty() &&
          surface.identities_.front() == replacement) {
        auto& now = surface.state_;
        now.entries.erase(now.entries.begin());
        now.entries.insert(now.entries.begin(), before.entries.begin(),
                           before.entries.begin() + replaced);
        now.lineage.erase(now.lineage.begin() + lineage_index);
        surface.identities_.erase(surface.identities_.begin());
        surface.identities_.insert(surface.identities_.begin(), ids.begin(),
                                   ids.begin() + replaced);
      }
    }
    event.reason = reason;
    event.code = code;
    try {
      fire(code == "COMPACTION_INTERRUPTED" ? "compaction_interrupted"
                                            : "compaction_failed");
    } catch (...) { /* Preserve the primary error. */
    }
    return Result::failure(code, reason);
  };
  try {
    auto observe = [&](double tokens) {
      auto decision = check_budget(opt.budget, tokens);
      return decision.ok() && opt.tracker ? opt.tracker->observe(tokens)
                                          : decision;
    };
    auto pre = event.pre_token_count = count(before.entries);
    auto decision = check_budget(opt.budget, pre);
    if (!decision.ok())
      return Result::failure(decision.error.code, decision.error.message);
    if (opt.tracker && !opt.tracker->observe(pre).ok())
      return Result::failure(kAgentStateError, "invalid tracker budget");
    bool aborted = token.cancelled();
    fire("compaction_started");
    if (aborted) {
      event.reason = "aborted";
      fire("compaction_interrupted");
      return Result::success(0);
    }
    if (*decision.value != BudgetDecision::Ok && !before.entries.empty()) {
      auto cut =
          safe_cut_index(before.entries, (before.entries.size() + 1) / 2);
      SurfaceEntries block(before.entries.begin(),
                           before.entries.begin() + cut);
      auto encoded = SessionSnapshot{block, {}}.to_value();
      auto uri = Offloader(opt.workspace, opt.max_output_bytes)
                     .offload(*encoded.find("entries"), "compaction");
      if (!uri.ok()) return fail(uri.error.code, uri.error.message);
      if (token.cancelled())
        return fail("COMPACTION_INTERRUPTED", "compaction interrupted");
      event.uris = {*uri.value};
      // Never hold the surface lock across application callbacks or storage
      // I/O.
      auto same_prefix = [&] {
        return surface.identities_.size() >= cut &&
               std::equal(ids.begin(), ids.begin() + cut,
                          surface.identities_.begin());
      };
      bool current;
      {
        std::lock_guard lock(surface.mutex_);
        current = same_prefix();
      }
      if (current) {
        auto recap = opt.build_recap(block, event.uris);
        std::unique_lock lock(surface.mutex_);
        if (same_prefix()) {
          auto status = surface.replace_locked(
              0, cut, {event.threshold, std::move(recap), event.uris, pre});
          if (!status.ok()) {
            lock.unlock();
            return fail(status.error.code, status.error.message);
          }
          replaced = cut;
          replacement = surface.identities_.front();
          lineage_index = surface.state_.lineage.size() - 1;
        }
      }
    }
    if (*decision.value == BudgetDecision::Exceeded) {
      auto recovered = count(surface.snapshot().entries);
      auto observed = observe(recovered);
      if (!observed.ok())
        return fail(observed.error.code, observed.error.message);
      if (recovered > opt.budget.total_context_limit)
        return fail("OVERFLOW_UNRECOVERABLE",
                    "totalContextLimit exceeded after one recovery: " +
                        std::to_string(recovered) + " > " +
                        std::to_string(opt.budget.total_context_limit));
    }
    auto after = surface.snapshot();
    double post = event.post_token_count = count(after.entries);
    auto observed = observe(post);
    if (!observed.ok())
      return fail(observed.error.code, observed.error.message);
    if (opt.persist) {
      auto persisted = opt.persist(after.lineage);
      if (!persisted.ok())
        return fail(persisted.error.code, persisted.error.message);
    }
    double peak = std::max({pre, post, opt.tracker ? opt.tracker->peak() : 0.});
    event.usage = {pre, post, pre + post, peak, after.lineage.size(),
                   pre, post};
    fire("compaction_completed");
    return Result::success(replaced);
  } catch (const std::exception& err) {
    return fail("COMPACTION_FAILED", err.what());
  } catch (...) {
    return fail("COMPACTION_FAILED", "compaction failed");
  }
}
}  // namespace zeta::agent_framework
