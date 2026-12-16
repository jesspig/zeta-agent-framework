#pragma once
#include <algorithm>
#include <any>
#include <map>
#include <set>
#include <tuple>
#include <variant>
#include <zeta/agent_framework/hooks.hpp>
namespace zeta::agent_framework {
class PluginRealm {
  std::shared_ptr<char> identity_ = std::make_shared<char>();

 public:
  auto operator<=>(const PluginRealm&) const = default;
};
inline const PluginRealm kDefaultPluginRealm{};
inline const std::set<std::string> kRequiredRoots{"loader", "hmr", "fiber-core",
                                                  "capability-gate"};
template <class T>
struct PluginSlot {
  std::string name;
  T value;
  std::optional<PluginRealm> realm;
  int order = 100;
  bool replaceable = true, required = false;
  std::string source;
  size_t seq = 0;
};
template <class T>
class PluginRegistry {
  using Key = std::pair<PluginRealm, std::string>;
  using Slots = std::map<Key, PluginSlot<T>>;
  struct State {
    Slots slots;
    size_t generation = 0;
  };
  std::shared_ptr<State> state_ = std::make_shared<State>();
  PluginRealm realm_;
  std::set<std::string> roots_;

 public:
  explicit PluginRegistry(PluginRealm realm = kDefaultPluginRealm,
                          std::set<std::string> roots = kRequiredRoots)
      : realm_(realm), roots_(std::move(roots)) {}
  size_t generation() const { return state_->generation; }
  Disposer add(PluginSlot<T> slot) {
    slot.realm = slot.realm.value_or(realm_);
    Key key{*slot.realm, slot.name};
    auto& slots = state_->slots;
    auto existing = slots.find(key);
    bool root = roots_.contains(slot.name);
    if ((root && slot.source != "builtin" && !slot.required) ||
        (existing != slots.end() &&
         (existing->second.required || slot.required || root)))
      throw std::runtime_error("REQUIRED_ROOT_REPLACED: " + slot.name);
    if (existing != slots.end() && !existing->second.replaceable)
      throw std::runtime_error("REPLACE_REJECTED: " + slot.name);
    slot.required |= root;
    size_t seq = slot.seq = generation();
    slots.insert_or_assign(key, std::move(slot));
    ++state_->generation;
    return [weak = std::weak_ptr(state_), key, seq] {
      if (auto s = weak.lock()) {
        auto it = s->slots.find(key);
        if (it != s->slots.end() && it->second.seq == seq) s->slots.erase(it);
      }
    };
  }
  std::optional<T> resolve(const std::string& name,
                           std::optional<PluginRealm> realm = {}) const {
    auto it = state_->slots.find({realm.value_or(realm_), name});
    if (it == state_->slots.end()) return {};
    return it->second.value;
  }
  std::vector<PluginSlot<T>> snapshot(
      std::optional<PluginRealm> realm = {}) const {
    std::vector<PluginSlot<T>> out;
    for (auto& [key, slot] : state_->slots)
      if (!realm || realm == slot.realm) out.push_back(slot);
    std::sort(out.begin(), out.end(), [](auto& a, auto& b) {
      return std::tie(a.order, a.seq) < std::tie(b.order, b.seq);
    });
    return out;
  }
};
struct PluginMetadata {
  std::optional<PluginRealm> realm;
  int order = 100;
  std::optional<int> priority;
  std::vector<std::string> depends_on;
  bool replaceable = true, required = false;
  std::string source, digest;
  std::vector<std::string> capabilities;
  bool trusted = false;
};
struct PluginToolParameter {
  std::string name, type, description;
  bool required = false;
};
struct PluginTool {
  std::string name;
  HookFn execute;
  std::string description;
  std::vector<PluginToolParameter> parameters;
  Value input_schema, output_schema;
};
struct PluginHook {
  std::string event;
  std::function<void(const Value&)> handler;
};
struct PluginSection {
  std::string text;
};
struct PluginWrap {
  std::string name;
  std::function<void(const Value&, const CancellationToken&)> handler;
};
struct PluginTask {
  std::string name;
  Disposer handler;
};
struct PluginService {
  std::string name;
  std::any value;
};
struct PluginContribution {
  std::variant<PluginTool, PluginHook, PluginSection, PluginWrap, PluginTask,
               PluginService>
      payload;
  PluginMetadata meta{};
};
struct AgentPlugin {
  std::string name;
  std::vector<PluginContribution> contributions;
  std::function<Disposer()> install;
  std::string version;
  PluginMetadata meta;
  std::string kind = "AgentPlugin";
  PluginRealm identity;
  static bool is(const AgentPlugin& p) {
    return p.kind == "AgentPlugin" && bool(p.install);
  }
};
AgentPlugin define_agent_plugin(
    std::string name, std::vector<PluginContribution> contributions = {});
struct DurableExtensionSpec {
  std::vector<PluginTool> tools;
  std::vector<PluginHook> hooks;
  std::vector<std::string> sections, wraps, tasks;
};
struct CompatExtensionApi {
  std::vector<PluginContribution> items;
  void register_tool(PluginTool v) { items.push_back({std::move(v)}); }
  void on(std::string event, std::function<void(const Value&)> fn) {
    items.push_back({PluginHook{std::move(event), std::move(fn)}});
  }
  void add_section(std::string text) {
    items.push_back({PluginSection{std::move(text)}});
  }
};
AgentPlugin define_compat_extension(
    std::string name, std::function<void(CompatExtensionApi&)> define);
AgentPlugin define_durable_extension(std::string name,
                                     const DurableExtensionSpec& spec);
struct ContributionContext : PluginMetadata {
  std::string owner;
  std::optional<size_t> generation;
};
template <class T>
using ContributionExecutor =
    std::function<Disposer(const T&, const ContributionContext&)>;
struct ContributionExecutors {
  ContributionExecutor<PluginTool> tool;
  ContributionExecutor<PluginHook> hook;
  ContributionExecutor<PluginSection> section;
  ContributionExecutor<PluginWrap> wrap;
  ContributionExecutor<PluginTask> task;
  ContributionExecutor<PluginService> service;
};
struct AppliedContribution {
  PluginContribution item;
  ContributionContext ctx;
  Disposer dispose;
};
class ContributionHost {
  ContributionExecutors executors_;
  std::function<size_t()> generation_;
  PluginRealm realm_;
  using Records = std::map<size_t, AppliedContribution>;
  std::shared_ptr<Records> records_ = std::make_shared<Records>();
  size_t seq_ = 0;

 public:
  explicit ContributionHost(
      ContributionExecutors executors,
      std::function<size_t()> generation = [] { return 0; },
      PluginRealm realm = kDefaultPluginRealm)
      : executors_(std::move(executors)),
        generation_(std::move(generation)),
        realm_(realm) {}
  ContributionHost(const ContributionHost&) = delete;
  ContributionHost& operator=(const ContributionHost&) = delete;
  size_t generation() const { return generation_(); }
  Disposer apply(const PluginContribution&, ContributionContext ctx = {});
  std::vector<Disposer> apply_all(const std::vector<PluginContribution>&,
                                  const ContributionContext& ctx = {});
  std::vector<AppliedContribution> applied() const;
  void dispose_all();
};
struct PluginStatusRecord {
  AgentPlugin plugin;
  PluginStatus status = PluginStatus::Active;
  std::string reason;
};
using HookSnapshot = std::map<std::string, HookEntries>;
struct ManagerRunOptions {
  bool reverse = false, fail_closed = false;
  const HookSnapshot* snapshot = nullptr;
};
bool is_fail_closed_hook_chain(std::string_view name);
class ReversalStack {
  struct Entry {
    Disposer dispose;
  };
  using Entries = std::map<size_t, Entry>;
  std::shared_ptr<Entries> entries_ = std::make_shared<Entries>();
  size_t seq_ = 0;

 public:
  ReversalStack() = default;
  ReversalStack(const ReversalStack&) = delete;
  ReversalStack& operator=(const ReversalStack&) = delete;
  Disposer add(Disposer);
  void dispose_all();
};
class AgentPluginManager {
  HookChainOptions options_;
  std::map<std::string, HookChain> chains_;
  std::vector<std::string> names_;
  ReversalStack reversals_;
  using Records = std::map<size_t, PluginStatusRecord>;
  std::shared_ptr<Records> records_ = std::make_shared<Records>();
  size_t seq_ = 0;

 public:
  explicit AgentPluginManager(HookChainOptions options = {})
      : options_(std::move(options)) {}
  HookChain& chain(const std::string& name, std::optional<bool> rethrow = {});
  Disposer add_hook(const std::string& name, HookFn fn,
                    std::optional<int> priority = {},
                    std::optional<std::string> label = {},
                    std::vector<std::string> deps = {});
  Disposer add_disposer(Disposer fn) { return reversals_.add(std::move(fn)); }
  Disposer install(const AgentPlugin&);
  Disposer track_install(const AgentPlugin&);
  PluginStatusRecord sync_plugin_status(const AgentPlugin&);
  std::vector<PluginStatusRecord> plugin_statuses() const;
  std::vector<AgentPlugin> installed_plugins() const;
  std::vector<HookCycleFailure> cycle_report() const;
  HookSnapshot snapshot() const;
  Value run(const std::string& name, Value input,
            const CancellationToken& token = {},
            ManagerRunOptions options = {});
  Value run_snapshot(const std::string& name, const HookSnapshot&, Value input,
                     const CancellationToken& token = {},
                     ManagerRunOptions options = {});
  void run_each(const std::string&, const Value&, const CancellationToken&,
                HookVisitor);
  void run_each_snapshot(const std::string&, const HookSnapshot&, const Value&,
                         const CancellationToken&, HookVisitor);
  void dispose_all() { reversals_.dispose_all(); }
  void clear() {
    dispose_all();
    chains_.clear();
    names_.clear();
    records_->clear();
  }
};
struct CoreKey {
  std::string name_space, name;
  PluginRealm symbol{};
};
inline const CoreKey kPluginContributionKeys[] = {
    {"@zeta-agent/plugins", "section-registry"},
    {"@zeta-agent/plugins", "wrap-registry"},
    {"@zeta-agent/plugins", "task-registry"},
    {"@zeta-agent/plugins", "service-registry"},
    {"@zeta-agent/plugins", "tool-registry"},
    {"@zeta-agent/plugins", "loadout-registry"},
};
class CoreContext {
  CoreContext* base_;
  std::map<PluginRealm, std::any> values_;
  ReversalStack reversals_;

 public:
  explicit CoreContext(CoreContext* base = nullptr) : base_(base) {}
  virtual ~CoreContext() = default;
  virtual std::any get(const CoreKey& key) const;
  void set(const CoreKey& key, std::any value) {
    values_[key.symbol] = std::move(value);
  }
  using Effect = std::function<void(CoreContext*)>;
  virtual Disposer effect(Effect callback, std::string label = {}) {
    if (base_) return base_->effect(std::move(callback), std::move(label));
    callback(nullptr);
    return [] {};
  }
  Disposer use(std::function<Disposer()> apply) {
    auto stop = apply();
    return on_dispose(stop ? stop : [] {});
  }
  Disposer on_dispose(Disposer fn) { return reversals_.add(std::move(fn)); }
  void dispose() { reversals_.dispose_all(); }
};
struct BeforeToolCallOptions {
  std::optional<int> priority;
  std::vector<std::string> before;
};
struct PluginQueueSource {
  std::string name;
  std::function<Value()> next;
};
struct PluginEffectMeta {
  std::string label;
  std::vector<PluginEffectMeta> children;
};
struct PluginEventBus {
  std::function<Disposer(std::string, std::function<void(const Value&)>)> on;
  std::function<void(std::string, const Value&)> emit;
};
enum class PluginLayerState { Active, Degraded, Unsupported, Disabled };
struct PluginCapabilities {
  PluginLayerState isolation, seccomp, fs_confinement, audit_sink,
      egress_default_deny;
};
struct AgentPluginApi {
  std::function<Disposer(PluginTool)> register_tool;
  std::function<Disposer(HookFn)> on_event, add_converter,
      add_context_transform, add_after_tool_call, add_turn_boundary,
      add_prepare_request, add_prepare_next_turn;
  std::function<Disposer(HookFn, BeforeToolCallOptions)> add_before_tool_call;
  std::function<Disposer(PluginQueueSource)> provide_steering,
      provide_follow_up;
  using StreamFn =
      std::function<void(const Value&, std::function<void(Value)>)>;
  std::function<Disposer(StreamFn)> provide_stream_fn;
  std::function<void(std::vector<PluginTool>)> declare_tool_loadout;
  std::function<CoreContext*()> use_context;
  PluginEventBus events;
  std::function<PluginCapabilities()> capabilities;
  std::function<Disposer(std::function<void(const PluginEffectMeta&)>)>
      on_effect;
  std::function<Disposer(std::string, std::string)> add_redactor;
};
}  // namespace zeta::agent_framework
