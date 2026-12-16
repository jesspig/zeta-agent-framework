#include <zeta/agent_framework/plugins.hpp>
namespace zeta::agent_framework {
AgentPlugin define_agent_plugin(std::string name,
                                std::vector<PluginContribution> contributions) {
  if (name.empty()) throw std::invalid_argument("plugin: name required");
  AgentPlugin p;
  p.name = std::move(name);
  p.contributions = std::move(contributions);
  p.install = [active = std::make_shared<bool>()]() -> Disposer {
    if (*active) throw std::runtime_error("PLUGIN_ALREADY_INSTALLED");
    *active = true;
    return [active] { *active = false; };
  };
  return p;
}
AgentPlugin define_compat_extension(
    std::string name, std::function<void(CompatExtensionApi&)> define) {
  if (!define)
    throw std::invalid_argument("compat extension: expected a builder");
  CompatExtensionApi api;
  define(api);
  return define_agent_plugin(std::move(name), std::move(api.items));
}
AgentPlugin define_durable_extension(std::string name,
                                     const DurableExtensionSpec& spec) {
  std::vector<PluginContribution> items;
  for (auto& v : spec.tools) items.push_back({v});
  for (auto& v : spec.hooks) items.push_back({v});
  for (auto& v : spec.sections) items.push_back({PluginSection{v}});
  for (auto& v : spec.wraps) items.push_back({PluginWrap{v, {}}});
  for (auto& v : spec.tasks) items.push_back({PluginTask{v, {}}});
  return define_agent_plugin(std::move(name), std::move(items));
}
namespace {
template <class... Fs>
struct Dispatch : Fs... {
  using Fs::operator()...;
};
template <class Records>
void dispose_reverse(const Records& records) {
  auto copy = records;
  for (auto it = copy.rbegin(); it != copy.rend(); ++it) it->second.dispose();
}
template <class Records>
Disposer tracked(std::shared_ptr<Records> records, size_t id,
                 Disposer dispose) {
  return [weak = std::weak_ptr(records), id, dispose = std::move(dispose),
          armed = std::make_shared<bool>(true)] {
    if (!std::exchange(*armed, false)) return;
    if (auto entries = weak.lock()) entries->erase(id);
    dispose();
  };
}
}  // namespace
Disposer ContributionHost::apply(const PluginContribution& item,
                                 ContributionContext ctx) {
  if (!ctx.realm) ctx.realm = realm_;
  if (!ctx.generation) ctx.generation = generation();
  auto stop = std::visit(
      Dispatch{
          [&](const PluginTool& v) { return executors_.tool(v, ctx); },
          [&](const PluginHook& v) { return executors_.hook(v, ctx); },
          [&](const PluginSection& v) { return executors_.section(v, ctx); },
          [&](const PluginWrap& v) { return executors_.wrap(v, ctx); },
          [&](const PluginTask& v) { return executors_.task(v, ctx); },
          [&](const PluginService& v) { return executors_.service(v, ctx); },
      },
      item.payload);
  auto id = seq_++;
  auto dispose = tracked(records_, id, std::move(stop));
  records_->emplace(id, AppliedContribution{item, std::move(ctx), dispose});
  return dispose;
}
std::vector<Disposer> ContributionHost::apply_all(
    const std::vector<PluginContribution>& items,
    const ContributionContext& ctx) {
  std::vector<Disposer> result;
  for (auto& item : items) result.push_back(apply(item, ctx));
  return result;
}
std::vector<AppliedContribution> ContributionHost::applied() const {
  std::vector<AppliedContribution> result;
  for (auto& entry : *records_) result.push_back(entry.second);
  return result;
}
void ContributionHost::dispose_all() { dispose_reverse(*records_); }
Disposer ReversalStack::add(Disposer fn) {
  auto id = seq_++;
  auto stop = tracked(entries_, id, std::move(fn));
  entries_->emplace(id, Entry{stop});
  return stop;
}
void ReversalStack::dispose_all() { dispose_reverse(*entries_); }
bool is_fail_closed_hook_chain(std::string_view s) {
  return s == "beforeToolCall" || s == "afterToolCall" ||
         s == "toolPermission" || s.starts_with("security:") ||
         s.starts_with("legacy:security:");
}
HookChain& AgentPluginManager::chain(const std::string& name,
                                     std::optional<bool> rethrow) {
  auto options = options_;
  options.name = name;
  options.rethrow =
      rethrow.value_or(options.rethrow || is_fail_closed_hook_chain(name));
  auto [it, added] = chains_.try_emplace(name, std::move(options));
  if (added) names_.push_back(name);
  return it->second;
}
Disposer AgentPluginManager::add_hook(const std::string& name, HookFn fn,
                                      std::optional<int> priority,
                                      std::optional<std::string> label,
                                      std::vector<std::string> deps) {
  return add_disposer(chain(name).add(std::move(fn), priority, std::move(label),
                                      std::move(deps)));
}
Disposer AgentPluginManager::track_install(const AgentPlugin& p) {
  auto id = seq_++;
  records_->emplace(id, PluginStatusRecord{p, PluginStatus::Active, {}});
  return tracked(records_, id, [] {});
}
Disposer AgentPluginManager::install(const AgentPlugin& p) {
  auto stop = p.install();
  auto forget = track_install(p);
  return add_disposer([stop, forget] {
    stop();
    forget();
  });
}
std::vector<PluginStatusRecord> AgentPluginManager::plugin_statuses() const {
  std::vector<PluginStatusRecord> out;
  for (auto& entry : *records_) out.push_back(entry.second);
  return out;
}
std::vector<AgentPlugin> AgentPluginManager::installed_plugins() const {
  std::vector<AgentPlugin> out;
  for (auto& entry : *records_) out.push_back(entry.second.plugin);
  return out;
}
std::vector<HookCycleFailure> AgentPluginManager::cycle_report() const {
  std::vector<HookCycleFailure> out;
  for (auto& name : names_)
    for (auto& cycle : chains_.at(name).cycles()) out.push_back(cycle);
  return out;
}
PluginStatusRecord AgentPluginManager::sync_plugin_status(
    const AgentPlugin& p) {
  for (auto& [id, r] : *records_)
    if (r.plugin.identity == p.identity) {
      r.status = PluginStatus::Active;
      r.reason.clear();
      for (auto& f : cycle_report())
        if (std::any_of(f.cycle.begin(), f.cycle.end(), [&](auto& n) {
              return n == p.name || n.starts_with(p.name + ":");
            })) {
          r.status = PluginStatus::Failed;
          r.reason = "HOOK_CYCLE: ";
          for (size_t i = 0; i < f.cycle.size(); ++i) {
            if (i) r.reason += " -> ";
            r.reason += f.cycle[i];
          }
          break;
        }
      return r;
    }
  throw std::runtime_error("PLUGIN_NOT_INSTALLED: " + p.name);
}
HookSnapshot AgentPluginManager::snapshot() const {
  HookSnapshot out;
  for (auto& [name, c] : chains_) out.emplace(name, c.snapshot());
  return out;
}
Value AgentPluginManager::run(const std::string& name, Value input,
                              const CancellationToken& token,
                              ManagerRunOptions options) {
  if (options.snapshot)
    return run_snapshot(name, *options.snapshot, std::move(input), token,
                        options);
  return run_snapshot(name, snapshot(), std::move(input), token, options);
}
Value AgentPluginManager::run_snapshot(const std::string& name,
                                       const HookSnapshot& snap, Value input,
                                       const CancellationToken& token,
                                       ManagerRunOptions options) {
  auto& c =
      chain(name, options.fail_closed ? std::optional(true) : std::nullopt);
  auto result = c.run_with(snap.contains(name) ? snap.at(name) : HookEntries{},
                           std::move(input), token, options.reverse);
  if (options.fail_closed) {
    auto failures = c.last_failures();
    if (!failures.empty()) std::rethrow_exception(failures.front().error);
  }
  return result;
}
void AgentPluginManager::run_each(const std::string& name, const Value& input,
                                  const CancellationToken& token,
                                  HookVisitor visitor) {
  run_each_snapshot(name, snapshot(), input, token, std::move(visitor));
}
void AgentPluginManager::run_each_snapshot(const std::string& name,
                                           const HookSnapshot& snap,
                                           const Value& input,
                                           const CancellationToken& token,
                                           HookVisitor visitor) {
  chain(name).run_each_with(snap.contains(name) ? snap.at(name) : HookEntries{},
                            input, token, std::move(visitor));
}
std::any CoreContext::get(const CoreKey& key) const {
  auto local = values_.find(key.symbol);
  if (base_) {
    if (local == values_.end()) return base_->get(key);
    try {
      return base_->get(key);
    } catch (...) {
      return local->second;
    }
  }
  if (local != values_.end()) return local->second;
  throw std::runtime_error("CORE_CONTEXT_KEY_MISSING: " + key.name_space + "/" +
                           key.name);
}
}  // namespace zeta::agent_framework
