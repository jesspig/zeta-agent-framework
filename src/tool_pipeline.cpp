#include "zeta/agent_framework/tool_pipeline.hpp"

#include <algorithm>
#include <sstream>
#include <stdexcept>
#include <thread>

namespace zeta::agent_framework {
namespace {

std::string escape_json_string(const std::string& text) {
  static constexpr char hex[] = "0123456789abcdef";
  std::string out = "\"";
  for (const unsigned char c : text) {
    switch (c) {
      case '"':
        out += "\\\"";
        break;
      case '\\':
        out += "\\\\";
        break;
      case '\n':
        out += "\\n";
        break;
      case '\r':
        out += "\\r";
        break;
      case '\t':
        out += "\\t";
        break;
      default:
        if (c < 0x20) {
          out += "\\u00";
          out += hex[(c >> 4) & 0xF];
          out += hex[c & 0xF];
        } else {
          out += static_cast<char>(c);
        }
        break;
    }
  }
  out += '"';
  return out;
}

std::string f64_text(double value) {
  std::ostringstream out;
  out.precision(17);
  out << value;
  return out.str();
}

// Minimal JSON rendering of a Value, used only to normalize tool output
// into transcript text. Snapshot serialization goes through the
// framework document envelope instead.
std::string value_to_json_text(const Value& value) {
  switch (value.type()) {
    case framework::ValueType::Null:
      return "null";
    case framework::ValueType::Bool:
      return value.as_bool().value_or(false) ? "true" : "false";
    case framework::ValueType::I64:
      return std::to_string(value.as_i64().value_or(0));
    case framework::ValueType::U64:
      return std::to_string(value.as_u64().value_or(0));
    case framework::ValueType::F64:
      return f64_text(value.as_f64().value_or(0));
    case framework::ValueType::String: {
      const auto* text = value.as_string();
      return escape_json_string(text != nullptr ? *text : "");
    }
    case framework::ValueType::Bytes: {
      std::string bytes;
      if (const auto* raw = value.as_bytes()) {
        bytes.assign(reinterpret_cast<const char*>(raw->data()), raw->size());
      }
      return escape_json_string(bytes);
    }
    case framework::ValueType::Array: {
      std::string out = "[";
      bool first = true;
      if (const auto* array = value.as_array()) {
        for (const auto& item : *array) {
          if (!first) out += ",";
          first = false;
          out += value_to_json_text(item);
        }
      }
      out += "]";
      return out;
    }
    case framework::ValueType::Object: {
      std::string out = "{";
      bool first = true;
      if (const auto* object = value.as_object()) {
        for (const auto& [key, item] : *object) {
          if (!first) out += ",";
          first = false;
          out += escape_json_string(key);
          out += ":";
          out += value_to_json_text(item);
        }
      }
      out += "}";
      return out;
    }
  }
  return "";
}

std::string normalize_content(const Value& output, std::size_t limit,
                              bool& truncated) {
  truncated = false;
  std::string text;
  if (output.is_null()) {
    text = "";
  } else if (output.is_string()) {
    const auto* str = output.as_string();
    text = str != nullptr ? *str : "";
  } else if (output.is_bytes()) {
    if (const auto* raw = output.as_bytes()) {
      text.assign(reinterpret_cast<const char*>(raw->data()), raw->size());
    }
  } else {
    text = value_to_json_text(output);
  }
  if (limit > 0 && text.size() > limit) {
    truncated = true;
    text = text.substr(0, limit) + "[truncated]";
  }
  return text;
}

RegisterToolResult reject_tool(ToolStage stage, std::string message,
                               std::string code = kToolError) {
  RegisterToolResult r;
  r.accepted = false;
  r.code = std::move(code);
  r.error = std::move(message);
  r.stage = stage;
  return r;
}

}  // namespace

const char* tool_stage_name(ToolStage stage) {
  switch (stage) {
    case ToolStage::Discovery:
      return "discovery";
    case ToolStage::Validation:
      return "validation";
    case ToolStage::Execution:
      return "execution";
    case ToolStage::Normalization:
      return "normalization";
  }
  return "unknown";
}

RegisterToolResult ToolRegistry::register_tool(ToolDescriptor descriptor,
                                               ToolHandler handler) {
  std::lock_guard<std::mutex> lock(store_->mu);
  if (descriptor.name.empty()) {
    return reject_tool(ToolStage::Discovery, "tool name must not be empty");
  }
  if (!handler) {
    return reject_tool(ToolStage::Discovery,
                       "tool handler must not be empty: " + descriptor.name);
  }
  for (const auto& dependency : descriptor.dependencies) {
    if (!dependency_satisfied_locked(dependency)) {
      return reject_tool(ToolStage::Discovery,
                         "missing dependency: " + dependency);
    }
  }
  const std::string name = descriptor.name;
  std::optional<Entry> previous;
  if (auto it = store_->tools.find(name); it != store_->tools.end()) {
    if (!it->second.handler || !it->second.descriptor.replaceable) {
      return reject_tool(
          ToolStage::Discovery,
          "tool already registered and not replaceable: " + name);
    }
    previous = it->second;
  }
  store_->tools[name] = Entry{descriptor, handler};
  auto mirror = contributions_.register_typed(tool_contribution(descriptor));
  if (!mirror) {
    // Roll the discovery entry back so both surfaces stay consistent.
    if (previous.has_value()) {
      store_->tools[name] = *previous;
    } else {
      store_->tools.erase(name);
    }
    return reject_tool(
        ToolStage::Discovery, "contribution mirror rejected: " + mirror.error,
        mirror.code.empty() ? std::string(kToolError) : mirror.code);
  }
  RegisterToolResult r;
  r.accepted = true;
  r.stage = ToolStage::Discovery;
  return r;
}

RegisterToolResult ToolRegistry::register_contribution(
    framework::Contribution contribution) {
  std::lock_guard<std::mutex> lock(store_->mu);
  if (const auto* depends = contribution.payload.find("depends_on")) {
    const auto* array = depends->as_array();
    if (array == nullptr) {
      return reject_tool(ToolStage::Discovery,
                         "depends_on must be an array of strings");
    }
    for (const auto& item : *array) {
      const auto* dependency = item.as_string();
      if (dependency == nullptr) {
        return reject_tool(ToolStage::Discovery,
                           "depends_on must be an array of strings");
      }
      if (!dependency_satisfied_locked(*dependency)) {
        return reject_tool(ToolStage::Discovery,
                           "missing dependency: " + *dependency);
      }
    }
  }
  auto result = contributions_.register_typed(std::move(contribution));
  RegisterToolResult r;
  r.accepted = result.accepted;
  r.code = result.code;
  r.error = result.error;
  r.stage = ToolStage::Discovery;
  return r;
}

std::optional<ToolDescriptor> ToolRegistry::find_tool(
    const std::string& name) const {
  std::lock_guard<std::mutex> lock(store_->mu);
  if (auto it = store_->tools.find(name); it != store_->tools.end()) {
    return it->second.descriptor;
  }
  return std::nullopt;
}

std::vector<ToolDescriptor> ToolRegistry::list_tools() const {
  std::lock_guard<std::mutex> lock(store_->mu);
  std::vector<ToolDescriptor> out;
  out.reserve(store_->tools.size());
  for (const auto& [name, entry] : store_->tools) {
    (void)name;
    out.push_back(entry.descriptor);
  }
  return out;
}

std::vector<framework::Contribution> ToolRegistry::list_contributions() const {
  return contributions_.list();
}

bool ToolRegistry::dependency_satisfied_locked(const std::string& name) const {
  if (store_->tools.find(name) != store_->tools.end()) return true;
  for (const auto& contribution : contributions_.list()) {
    if (contribution.name == name) return true;
  }
  return false;
}

framework::Contribution ToolRegistry::tool_contribution(
    const ToolDescriptor& descriptor) const {
  framework::Contribution contribution;
  contribution.kind = framework::ContributionKind::Service;
  contribution.name = descriptor.name;
  contribution.owner_id = "agent-tool-registry";
  std::vector<Value> dependencies;
  dependencies.reserve(descriptor.dependencies.size());
  for (const auto& dependency : descriptor.dependencies) {
    dependencies.push_back(Value::string(dependency));
  }
  contribution.payload = Value::object({
      {"interface", Value::string("agent.tool")},
      {"tool", Value::string(descriptor.name)},
      {"description", Value::string(descriptor.description)},
      {"replaceable", Value::boolean(descriptor.replaceable)},
      {"requires_approval", Value::boolean(descriptor.requires_approval)},
      {"dependencies", Value::array(std::move(dependencies))},
  });
  return contribution;
}

PermissionVerdict stricter_of(PermissionVerdict left, PermissionVerdict right) {
  if (left.behavior == right.behavior) return right.reason ? right : left;
  return right.behavior > left.behavior ? right : left;
}

PermissionVerdict evaluate_permission(
    const std::vector<PermissionVerdict>& verdicts, bool bypass) {
  PermissionVerdict winner;
  for (const auto& v : verdicts) {
    if (bypass && v.behavior == PermissionBehavior::Ask && !v.bypass_immune)
      continue;
    if (v.behavior > winner.behavior) winner = v;
  }
  return winner;
}

RegisterToolResult ToolRegistry::register_tool(ToolDescriptor descriptor) {
  const auto name = descriptor.name;
  std::lock_guard lock(store_->mu);
  if (store_->tools.contains(name))
    return reject_tool(ToolStage::Discovery, "TOOL_DUPLICATE",
                       "TOOL_DUPLICATE");
  if (name.empty() || (!descriptor.execute && !descriptor.execute_detailed))
    return reject_tool(ToolStage::Discovery, "invalid tool descriptor");
  store_->tools.emplace(name, Entry{std::move(descriptor), {}});
  RegisterToolResult result;
  result.accepted = true;
  result.dispose = [weak = std::weak_ptr<Store>(store_), name] {
    if (auto store = weak.lock()) {
      std::lock_guard lock(store->mu);
      store->tools.erase(name);
    }
  };
  return result;
}

std::size_t ToolRegistry::size() const {
  std::lock_guard lock(store_->mu);
  return store_->tools.size();
}

ToolDescriptor from_plugin_tool(std::string name, std::string description,
                                std::function<Value(const Value&)> execute,
                                Value schema) {
  ToolDescriptor d;
  d.name = std::move(name);
  d.label = d.description = std::move(description);
  d.declared_output_schema = std::move(schema);
  d.execute = [fn = std::move(execute)](
                  const Value& v, const ToolExecuteContext&) { return fn(v); };
  return d;
}

ToolDescriptor codemode_tool_declaration() {
  ToolDescriptor d;
  d.name = "builtin:codemode";
  d.label = "Codemode";
  d.name_space = "builtin";
  d.exposure = ToolExposure::Codemode;
  return d;
}

ToolDescriptor tool_search_declaration() {
  ToolDescriptor d;
  d.name = "builtin:tool-search";
  d.label = "Tool Search";
  d.name_space = "builtin";
  d.exposure = ToolExposure::Deferred;
  return d;
}

Loadout prepare_loadout(const std::vector<ToolDescriptor>& tools,
                        const LoadoutOptions& options) {
  std::vector<LoadoutEntry> entries;
  for (const auto& tool : tools) {
    auto exposure = tool.exposure;
    if (exposure != ToolExposure::Hidden &&
        options.exposure_overrides.contains(tool.name))
      exposure = options.exposure_overrides.at(tool.name);
    bool active = options.active_overrides.contains(tool.name)
                      ? options.active_overrides.at(tool.name)
                      : tool.default_active;
    entries.push_back(
        {tool, exposure, exposure != ToolExposure::Hidden && active});
  }
  return Loadout(std::move(entries));
}

std::vector<std::string> Loadout::model_visible() const {
  std::vector<std::string> names;
  for (const auto& e : entries_)
    if (e.active && (e.exposure == ToolExposure::Direct ||
                     e.exposure == ToolExposure::ModelOnly))
      names.push_back(e.tool.name);
  return names;
}

std::map<std::string, std::vector<std::string>> Loadout::by_namespace() const {
  std::map<std::string, std::vector<std::string>> groups;
  for (const auto& e : entries_)
    groups[e.tool.name_space].push_back(e.tool.name);
  return groups;
}

Loadout Loadout::activate(const std::string& name) const {
  auto snapshot = *this;
  for (auto& e : snapshot.entries_)
    if (e.tool.name == name && e.exposure != ToolExposure::Hidden)
      e.active = true;
  return snapshot;
}

Value input_schema_from_parameters(
    const std::vector<ToolParameter>& parameters) {
  auto schema = Value::object({{"type", Value::string("object")}});
  if (parameters.empty()) return schema;
  Value properties = Value::object({});
  Value::Array required;
  for (auto& p : parameters) {
    properties.set(p.name, Value::object({{"type", Value::string(p.type)}}));
    if (p.required) required.push_back(Value::string(p.name));
  }
  schema.set("properties", std::move(properties));
  schema.set("required", Value::array(std::move(required)));
  schema.set("additionalProperties", Value::boolean(false));
  return schema;
}

Value normalize_tool_args(const Value& input) {
  if (input.is_object()) return input;
  if (auto text = input.as_string()) {
    // Only a single object may occupy the document body.
    bool quoted = false, escaped = false;
    int depth = 0;
    for (std::size_t i = 0; i < text->size(); ++i) {
      const char ch = (*text)[i];
      if (escaped)
        escaped = false;
      else if (quoted && ch == '\\')
        escaped = true;
      else if (ch == '"')
        quoted = !quoted;
      else if (!quoted && ch == '{')
        ++depth;
      else if (!quoted && ch == '}' && --depth == 0) {
        if (text->find_first_not_of(" \r\n\t", i + 1) != std::string::npos)
          break;
        auto parsed = framework::document_from_json(
            R"({"contract":"args","schema_version":1,"body":)" + *text + "}");
        if (parsed.ok()) return parsed.document->body;
        break;
      }
    }
  }
  return Value::object({});
}

namespace {
bool flag(const Value& v, const char* key, bool fallback = false) {
  auto p = v.find(key);
  return p ? p->as_bool().value_or(fallback) : fallback;
}

std::string text_field(const Value& v, const char* key,
                       std::string fallback = {}) {
  auto p = v.find(key);
  return p && p->is_string() ? *p->as_string() : fallback;
}

bool matches_schema(const Value& v, const Value& property) {
  auto type = text_field(property, "type");
  if (type == "string") return v.is_string();
  if (type == "number") return v.is_number();
  if (type == "boolean") return v.is_bool();
  if (type == "object") return v.is_object();
  if (type != "array" || !v.is_array()) return false;
  if (auto items = property.find("items"))
    for (const auto& item : *v.as_array())
      if (!matches_schema(item, *items)) return false;
  return true;
}

Value call_value(const ToolCallRequest& call) {
  return Value::object({{"id", Value::string(call.id)},
                        {"tool", Value::string(call.name)},
                        {"input", call.arguments}});
}

}  // namespace

NormalizedToolResult create_tool_result_message(const ToolCallRequest& call,
                                                NormalizedToolResult result) {
  if (result.message) return result;
  result.call_id = call.id;
  result.tool = call.name;
  result.args = call.arguments;
  result.message = Value::object(
      {{"role", Value::string("toolResult")},
       {"toolCallId", Value::string(call.id)},
       {"toolName", Value::string(call.name)},
       {"content", result.output.is_null() ? Value::string(result.error_message)
                                           : result.output}});
  return result;
}

namespace {
NormalizedToolResult error_result(const ToolCallRequest& call,
                                  const std::string& reason,
                                  ToolStage stage = ToolStage::Validation) {
  auto r = NormalizedToolResult::failure(stage, reason,
                                         reason.substr(0, reason.find(':')));
  r.output = Value::string(reason);
  return create_tool_result_message(call, std::move(r));
}
}  // namespace

void validate_input(const ToolDescriptor& tool, const Value& input) {
  if (!input.is_object()) throw std::runtime_error("TOOL_INPUT_NOT_OBJECT");
  const auto& schema = tool.input_schema;
  if (schema.is_null()) {
    auto validation = tool.arguments.validate(input);
    if (!validation.ok()) {
      const auto& e = validation.errors.front();
      throw std::runtime_error(e.field + ": " + e.code + ": " + e.message);
    }
    return;
  }
  auto properties = schema.find("properties");
  for (const auto& [key, v] : *input.as_object()) {
    if (auto keys = schema.as_array()) {
      if (std::find(keys->begin(), keys->end(), Value::string(key)) ==
          keys->end())
        throw std::runtime_error("TOOL_INPUT_EXTRA_FIELD: " + key);
      continue;
    }
    auto property = properties ? properties->find(key) : nullptr;
    if (!property && !flag(schema, "additionalProperties", true))
      throw std::runtime_error("TOOL_INPUT_EXTRA_FIELD: " + key);
    if (property && !matches_schema(v, *property))
      throw std::runtime_error("TOOL_INPUT_TYPE: " + key);
  }
  if (auto required = schema.find("required"); required && required->is_array())
    for (const auto& key : *required->as_array())
      if (key.is_string() && !input.find(*key.as_string()))
        throw std::runtime_error("TOOL_INPUT_REQUIRED: " + *key.as_string());
}

Preparation ToolRegistry::prepare_tool_call(ToolCallRequest call,
                                            const CancellationToken& token,
                                            const BatchContext& ctx) const {
  call.arguments = normalize_tool_args(call.arguments);
  auto reject = [&](std::string reason, const Value& args) {
    if (ctx.audit) ctx.audit({call, call.name, args, reason, "prepare"});
    return error_result(call, reason);
  };
  std::optional<Entry> entry;
  {
    std::lock_guard lock(store_->mu);
    if (auto it = store_->tools.find(call.name); it != store_->tools.end())
      entry = it->second;
  }
  if (!entry) return reject("TOOL_NOT_FOUND", call.arguments);
  const auto& tool = entry->descriptor;
  try {
    auto args =
        tool.prepare_arguments
            ? normalize_tool_args(tool.prepare_arguments(call.arguments))
            : call.arguments;
    validate_input(tool, args);
    auto input = Value::object({{"call", call_value(call)},
                                {"tool", Value::string(call.name)},
                                {"args", args}});
    bool block = false, terminate = false;
    std::string reason = "blocked";
    auto merge = [&](const Value& patch) {
      block = flag(patch, "block", block);
      terminate = flag(patch, "terminate", terminate);
      reason = text_field(patch, "reason", reason);
      if (auto a = patch.find("args"); a && (a->is_object() || a->is_array()))
        input.set("args", normalize_tool_args(*a));
    };
    if (ctx.manager) {
      auto event = input;
      event.set("type", Value::string("tool_execution_start"));
      event.set("toolCallId", Value::string(call.id));
      event.set("toolName", Value::string(call.name));
      merge(ctx.manager("beforeToolCall", event, token));
    }
    for (const auto& hook : ctx.before_tool_call) merge(hook(input, token));
    if (block) {
      auto r = reject("TOOL_BLOCKED_BY_HOOK: " + reason, args);
      r.terminate = terminate;
      return r;
    }
    args = *input.find("args");
    validate_input(tool, args);
    return PreparedToolCall{call, tool, args, terminate, entry->handler};
  } catch (const std::exception& e) {
    return reject(std::string("TOOL_PREPARE_ERROR: ") + e.what(),
                  call.arguments);
  } catch (...) {
    return reject("TOOL_PREPARE_ERROR: unknown exception", call.arguments);
  }
}

namespace {
struct UpdateState {
  std::recursive_mutex mu;
  bool settled = false;
  std::vector<Value> updates;
  std::vector<std::future<void>> pending;
};

std::size_t utf16_units(const std::string& text) {
  std::size_t count = 0;
  for (unsigned char c : text) {
    if ((c & 0xc0) != 0x80) count += c >= 0xf0 ? 2 : 1;
  }
  return count;
}

std::string current_error() {
  try {
    throw;
  } catch (const std::exception& e) {
    return e.what();
  } catch (...) {
    return "unknown exception";
  }
}

std::optional<std::string> output_error(const Value& output,
                                        const ToolDescriptor& tool,
                                        const BatchContext& ctx) {
  if (output.is_null()) return "TOOL_OUTPUT_MISSING";
  if (ctx.max_output_chars &&
      utf16_units(value_to_json_text(output)) > *ctx.max_output_chars)
    return "TOOL_OUTPUT_BUDGET_EXCEEDED";
  if (tool.output_schema) {
    const auto& allowed = *tool.output_schema;
    auto extra = [&](const std::string& key) {
      return std::find(allowed.begin(), allowed.end(), key) == allowed.end();
    };
    if (auto object = output.as_object())
      for (const auto& item : *object)
        if (extra(item.first)) return "TOOL_OUTPUT_EXTRA_FIELD: " + item.first;
    if (output.is_array())
      for (std::size_t i = 0; i < output.size(); ++i)
        if (extra(std::to_string(i)))
          return "TOOL_OUTPUT_EXTRA_FIELD: " + std::to_string(i);
  }
  return {};
}
}  // namespace

ExecutedToolCall ToolRegistry::execute_prepared_tool_call(
    const PreparedToolCall& p, const CancellationToken& token,
    const BatchContext& ctx) const {
  auto timeout = p.tool.timeout.count() > 0 ? p.tool.timeout : ctx.timeout;
  ToolLeaseManager local;
  auto& manager = ctx.tool_leases ? *ctx.tool_leases : local;
  std::vector<CancellationToken> parents{token};
  if (ctx.controller) parents.push_back(ctx.controller->signal());
  auto lease = manager.acquire(p.call.id, std::move(parents));
  struct SettlementGuard {
    ToolLease& lease;
    ~SettlementGuard() { lease.settle(ToolLeaseOutcome::Unknown); }
  } guard{lease};
  auto requested = std::make_shared<std::atomic<bool>>(p.terminate);
  auto updates = std::make_shared<UpdateState>();
  ToolExecuteContext exec;
  exec.signal = lease.signal();
  exec.terminate = [requested] { requested->store(true); };
  exec.terminated = [controller = ctx.controller ? ctx.controller->signal()
                                                 : CancellationToken{}] {
    return controller.cancelled();
  };
  exec.on_update = [weak = std::weak_ptr<UpdateState>(updates), call = p.call,
                    terminate = exec.terminate, sync = ctx.on_update,
                    async = ctx.on_update_async](Value v) {
    auto state = weak.lock();
    if (!state) return;
    std::lock_guard lock(state->mu);
    if (state->settled) return;
    state->updates.push_back(v);
    ToolUpdate update{call.id, call.name, std::move(v), terminate};
    if (sync) sync(update);
    if (async) state->pending.push_back(async(update));
  };
  auto clock = [&] {
    return ctx.clock ? ctx.clock()
                     : std::chrono::duration<double, std::milli>(
                           std::chrono::steady_clock::now().time_since_epoch())
                           .count();
  };
  auto invoke = [args = p.args, fn = p.tool.execute, handler = p.handler, exec,
                 detailed = p.tool.execute_detailed, id = p.call.id] {
    if (handler) return handler(args, exec.signal);
    if (detailed) {
      auto detail = detailed(id, args, exec.signal, exec.on_update);
      auto result = ToolHandlerResult::success(std::move(detail.content));
      result.detailed = std::move(detail);
      return result;
    }
    return ToolHandlerResult::success(fn(args, exec));
  };
  NormalizedToolResult r;
  r.stage = ToolStage::Execution;
  r.outcome = ToolLeaseOutcome::Completed;
  ToolHandlerResult raw;
  std::string failure;
  const int attempts = std::max(1, p.tool.retry.max_attempts);
  const auto start = clock();
  for (int i = 0; i < attempts; ++i) {
    try {
      if (!timeout) {
        raw = invoke();
      } else {
        std::packaged_task<ToolHandlerResult()> work(invoke);
        auto result = work.get_future();
        std::thread worker(std::move(work));
        if (result.wait_for(*timeout) == std::future_status::timeout) {
          lease.cancel("TOOL_TIMEOUT");
          const bool confirmed = result.wait_for(ctx.timeout_confirmation) ==
                                 std::future_status::ready;
          if (confirmed)
            worker.join();
          else
            worker.detach();  // The task owns its args, handler, token and
                              // update callback.
          r.outcome = confirmed ? ToolLeaseOutcome::Cancelled
                                : ToolLeaseOutcome::Unknown;
          r.reconciliation = !confirmed;
          failure = confirmed ? "TOOL_TIMEOUT" : "TOOL_TIMEOUT_UNKNOWN";
          break;
        }
        worker.join();
        raw = result.get();
      }
      failure.clear();
      break;
    } catch (...) {
      failure = "TOOL_EXECUTION_ERROR: " + current_error();
      if (i + 1 < attempts && p.tool.retry.delay.count() > 0)
        std::this_thread::sleep_for(p.tool.retry.delay);
    }
  }
  lease.settle(!failure.empty() && exec.signal.cancelled() && !r.reconciliation
                   ? ToolLeaseOutcome::Cancelled
                   : *r.outcome);
  r.duration_ms = std::max(0.0, clock() - start);
  {
    std::lock_guard lock(updates->mu);
    updates->settled = true;
    r.updates = std::move(updates->updates);
  }
  for (auto& future : updates->pending)
    if (future.valid()) future.wait();
  r.terminate = requested->load();
  if (raw.detailed) {
    r.terminate |= raw.detailed->terminate;
    r.usage = std::move(raw.detailed->usage);
    r.details = std::move(raw.detailed->details);
    r.structured_content = std::move(raw.detailed->structured_content);
  }
  if (r.outcome != ToolLeaseOutcome::Completed && ctx.audit)
    ctx.audit({p.call, p.call.name, p.args, failure, "execute"});
  if (failure.empty() && !raw.ok) {
    failure =
        raw.error_message.empty() ? "tool handler failed" : raw.error_message;
    r.error_code = raw.error_code.empty() ? kToolError : raw.error_code;
  }
  if (failure.empty())
    failure = output_error(raw.output, p.tool, ctx).value_or("");
  if (!failure.empty()) {
    if (r.error_code.empty())
      r.error_code = failure.substr(0, failure.find(':'));
    r.error_message = failure;
    r.output = Value::object({{"error", Value::string(failure)}});
  } else {
    r.output = std::move(raw.output);
    if (auto structured = r.output.find("structuredContent"))
      r.structured_content = *structured;
    r.ok =
        flag(r.output, "ok", true) && !(raw.detailed && raw.detailed->is_error);
    if (!r.ok) r.error_code = r.error_message = "TOOL_OUTPUT_ERROR";
  }
  return {p, std::move(r)};
}

NormalizedToolResult ToolRegistry::finalize_executed_tool_call(
    ExecutedToolCall executed, const CancellationToken& token,
    const BatchContext& ctx) const {
  auto& r = executed.result;
  const auto& call = executed.prepared.call;
  const auto& cleanup = executed.prepared.tool.cleanup;
  const bool original_terminate = r.terminate;
  auto replace = [&](std::string reason) {
    auto error = error_result(call, reason, ToolStage::Normalization);
    error.duration_ms = r.duration_ms;
    error.terminate = original_terminate;
    error.updates = std::move(r.updates);
    return error;
  };
  try {
    auto input = Value::object({{"call", call_value(call)},
                                {"output", r.output},
                                {"isError", Value::boolean(!r.ok)},
                                {"durationMs", Value::f64(r.duration_ms)}});
    if (!r.error_message.empty())
      input.set("reason", Value::string(r.error_message));
    bool explicit_structured = false;
    auto merge = [&](const Value& patch) {
      if (auto v = patch.find("content")) {
        r.output = *v;
        if (!explicit_structured) r.structured_content = {};
      }
      if (auto v = patch.find("structuredContent")) {
        r.structured_content = *v;
        explicit_structured = true;
      }
      if (auto v = patch.find("details")) r.details = *v;
      if (auto v = patch.find("usage")) r.usage = *v;
      r.terminate = flag(patch, "terminate", r.terminate);
      r.ok = !flag(patch, "isError", !r.ok);
    };
    if (ctx.manager) {
      auto event = input;
      event.set("type", Value::string("tool_execution_end"));
      event.set("toolCallId", Value::string(call.id));
      event.set("toolName", Value::string(call.name));
      event.set("result", r.output);
      merge(ctx.manager("afterToolCall", event, token));
    }
    for (const auto& hook : ctx.after_tool_call) merge(hook(input, token));
  } catch (...) {
    return replace("TOOL_FINALIZE_ERROR: " + current_error());
  }
  try {
    if (cleanup) cleanup({call.id, call.name, r.output});
  } catch (...) {
    return replace("TOOL_CLEANUP_FAILED: " + current_error());
  }
  if (r.ok) {
    r.stage = ToolStage::Normalization;
    r.content = normalize_content(
        r.output, executed.prepared.handler ? max_result_chars() : 0,
        r.truncated);
  }
  return create_tool_result_message(call, std::move(r));
}

NormalizedToolResult ToolRegistry::execute_call(const ToolCallRequest& call,
                                                const CancellationToken& token,
                                                const BatchContext& ctx) const {
  auto item = prepare_tool_call(call, token, ctx);
  if (auto failure = std::get_if<NormalizedToolResult>(&item)) return *failure;
  auto executed =
      execute_prepared_tool_call(std::get<PreparedToolCall>(item), token, ctx);
  return finalize_executed_tool_call(std::move(executed), token, ctx);
}

NormalizedToolResult ToolRegistry::publish_result(NormalizedToolResult result,
                                                  const BatchContext& ctx,
                                                  bool sink) const {
  try {
    auto published = ctx.publisher ? ctx.publisher(result) : result;
    if (sink && ctx.completion_sink) ctx.completion_sink(published);
    return published;
  } catch (...) {
    result.ok = false;
    result.error_code = "TOOL_PUBLISH_ERROR";
    result.error_message = result.error_code + ": " + current_error();
    result.output =
        Value::object({{"error", Value::string(result.error_message)}});
    return result;
  }
}

NormalizedToolResult ToolRegistry::run_tool_call(
    const ToolCallRequest& call, const CancellationToken& token,
    const BatchContext& ctx) const {
  auto result = publish_result(execute_call(call, token, ctx), ctx, false);
  result.message.reset();
  return result;
}

NormalizedToolResult ToolRegistry::execute(
    const ToolCallRequest& call, const CancellationToken& token) const {
  if (token.cancelled())
    return NormalizedToolResult::failure(ToolStage::Execution,
                                         "cancelled before execution");
  bool legacy = false;
  {
    std::lock_guard lock(store_->mu);
    auto it = store_->tools.find(call.name);
    legacy = it == store_->tools.end() || static_cast<bool>(it->second.handler);
  }
  auto r = execute_call(call, token);
  if (!legacy) return r;
  if (token.cancelled())
    return NormalizedToolResult::failure(ToolStage::Execution,
                                         "cancelled during execution");
  // Preserve the original discovery and handler error surface for session
  // callers.
  if (r.error_code == "TOOL_NOT_FOUND") {
    r.stage = ToolStage::Discovery;
    r.error_message = "unknown tool: " + call.name;
    r.error_code = kToolError;
  } else if (r.error_code == "TOOL_PREPARE_ERROR" ||
             r.error_code == "TOOL_EXECUTION_ERROR") {
    r.error_code = kToolError;
  } else if (r.error_code == "TOOL_TIMEOUT" ||
             r.error_code == "TOOL_TIMEOUT_UNKNOWN") {
    r.error_code = kToolError;
    r.error_message = "tool timed out: " + r.error_message;
  }
  return r;
}

}  // namespace zeta::agent_framework