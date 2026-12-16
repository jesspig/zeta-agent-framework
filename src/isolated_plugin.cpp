#include <array>
#include <bit>
#include <cctype>
#include <cstdint>
#include <future>
#include <limits>
#include <mutex>
#include <zeta/agent_framework/isolated_plugin.hpp>
#include <zeta/runtime/json.hpp>
namespace zeta::agent_framework {
std::string plugin_source_digest(std::string_view source) {
  using Word = std::uint32_t;
  constexpr Word constants[] = {
      0x428a2f98u, 0x71374491u, 0xb5c0fbcfu, 0xe9b5dba5u, 0x3956c25bu,
      0x59f111f1u, 0x923f82a4u, 0xab1c5ed5u, 0xd807aa98u, 0x12835b01u,
      0x243185beu, 0x550c7dc3u, 0x72be5d74u, 0x80deb1feu, 0x9bdc06a7u,
      0xc19bf174u, 0xe49b69c1u, 0xefbe4786u, 0xfc19dc6u,  0x240ca1ccu,
      0x2de92c6fu, 0x4a7484aau, 0x5cb0a9dcu, 0x76f988dau, 0x983e5152u,
      0xa831c66du, 0xb00327c8u, 0xbf597fc7u, 0xc6e00bf3u, 0xd5a79147u,
      0x6ca6351u,  0x14292967u, 0x27b70a85u, 0x2e1b2138u, 0x4d2c6dfcu,
      0x53380d13u, 0x650a7354u, 0x766a0abbu, 0x81c2c92eu, 0x92722c85u,
      0xa2bfe8a1u, 0xa81a664bu, 0xc24b8b70u, 0xc76c51a3u, 0xd192e819u,
      0xd6990624u, 0xf40e3585u, 0x106aa070u, 0x19a4c116u, 0x1e376c08u,
      0x2748774cu, 0x34b0bcb5u, 0x391c0cb3u, 0x4ed8aa4au, 0x5b9cca4fu,
      0x682e6ff3u, 0x748f82eeu, 0x78a5636fu, 0x84c87814u, 0x8cc70208u,
      0x90befffau, 0xa4506cebu, 0xbef9a3f7u, 0xc67178f2u};
  std::array<Word, 8> state = {0x6a09e667u, 0xbb67ae85u, 0x3c6ef372u,
                               0xa54ff53au, 0x510e527fu, 0x9b05688cu,
                               0x1f83d9abu, 0x5be0cd19u};
  std::vector<unsigned char> data(source.begin(), source.end());
  data.push_back(128);
  while (data.size() % 64 != 56) data.push_back(0);
  auto bits = std::uint64_t(source.size()) * 8;
  for (int s = 56; s >= 0; s -= 8)
    data.push_back(static_cast<unsigned char>(bits >> s));
  for (size_t block = 0; block < data.size(); block += 64) {
    Word words[64]{};
    for (int i = 0; i < 64; ++i)
      words[i / 4] = (words[i / 4] << 8) | data[block + i];
    for (int i = 16; i < 64; ++i) {
      auto x = words[i - 15], y = words[i - 2];
      words[i] =
          words[i - 16] + (std::rotr(x, 7) ^ std::rotr(x, 18) ^ (x >> 3)) +
          words[i - 7] + (std::rotr(y, 17) ^ std::rotr(y, 19) ^ (y >> 10));
    }
    auto [a, b, c, d, e, f, g, h] = state;
    for (int i = 0; i < 64; ++i) {
      Word t = h + (std::rotr(e, 6) ^ std::rotr(e, 11) ^ std::rotr(e, 25)) +
               ((e & f) ^ (~e & g)) + constants[i] + words[i];
      Word u = (std::rotr(a, 2) ^ std::rotr(a, 13) ^ std::rotr(a, 22)) +
               ((a & b) ^ (a & c) ^ (b & c));
      h = g;
      g = f;
      f = e;
      e = d + t;
      d = c;
      c = b;
      b = a;
      a = t + u;
    }
    size_t j = 0;
    for (auto v : {a, b, c, d, e, f, g, h}) state[j++] += v;
  }
  std::string out = "sha256:";
  for (auto v : state)
    for (int i = 28; i >= 0; i -= 4) out += "0123456789abcdef"[(v >> i) & 15];
  return out;
}
PluginSource create_plugin_source(std::string name, std::string source) {
  PluginSource p;
  p.name = std::move(name);
  p.source = std::move(source);
  p.digest = plugin_source_digest(p.source);
  return p;
}
void verify_plugin_source_digest(const PluginSource& p) {
  if (!p.digest.starts_with("sha256:") || p.digest.size() != 71 ||
      p.digest.find_first_not_of("0123456789abcdef", 7) != std::string::npos)
    throw std::invalid_argument("PLUGIN_DIGEST_INVALID_FORMAT");
  if (p.name.empty()) throw std::invalid_argument("PLUGIN_SOURCE_NAME_INVALID");
  size_t chars = 0;
  for (unsigned char ch : p.source)
    if ((ch & 0xc0) != 0x80) chars += ch >= 240 ? 2 : 1;
  if (!chars || chars > p.limits.max_source_chars)
    throw std::invalid_argument("PLUGIN_SOURCE_LENGTH_INVALID");
  if (plugin_source_digest(p.source) != p.digest)
    throw std::invalid_argument("PLUGIN_DIGEST_MISMATCH");
}
PluginSystemSandbox plugin_system_sandbox(std::string platform) {
  if (platform.empty()) {
#ifdef _WIN32
    platform = "win32";
#elif defined(__APPLE__)
    platform = "darwin";
#else
    platform = "linux";
#endif
  }
  PluginSystemSandbox s;
  s.platform = platform;
  s.platform_limited = platform == "win32";
  s.reason = s.platform_limited
                 ? "PLATFORM_LIMITED: Windows system sandbox unavailable"
                 : "NO_REAL_SYSTEM_SANDBOX: worker transport only";
  return s;
}
namespace {
std::string reconcile(const std::string& reason) {
  return "PLUGIN_EVAL_TERMINATION_UNKNOWN:" + reason + ";DO_NOT_RETRY";
}
std::string text(const Value& v, std::string_view key,
                 std::string fallback = {}) {
  auto p = v.find(key);
  if (!p) return fallback;
  if (!p->is_string()) throw PluginEvaluationError("PLUGIN_RESULT_INVALID");
  return *p->as_string();
}
bool flag(const Value& v, std::string_view key, bool fallback = false) {
  auto p = v.find(key);
  if (!p) return fallback;
  if (!p->is_bool()) throw PluginEvaluationError("PLUGIN_RESULT_INVALID");
  return *p->as_bool();
}
int number(const Value& v) {
  auto x = v.as_i64();
  if (!x || *x < std::numeric_limits<int>::min() ||
      *x > std::numeric_limits<int>::max())
    throw PluginEvaluationError("PLUGIN_RESULT_INVALID");
  return int(*x);
}
WorkerEnvironment filtered(const WorkerEnvironment& env) {
  WorkerEnvironment out;
  auto upper = [](std::string s) {
    for (char& c : s)
      c = static_cast<char>(std::toupper(static_cast<unsigned char>(c)));
    return s;
  };
  for (auto key : {"PATH", "SystemRoot", "SystemDrive", "WINDIR", "TMPDIR",
                   "TEMP", "TMP", "LANG", "LC_ALL", "LC_CTYPE"})
    for (auto& [name, value] : env)
      if (upper(name) == upper(key)) out[key] = value;
  return out;
}
PluginMetadata metadata(const Value& v) {
  PluginMetadata m;
  m.source = text(v, "source");
  m.digest = text(v, "digest");
  m.required = flag(v, "required");
  m.replaceable = flag(v, "replaceable", true);
  if (auto x = v.find("order")) m.order = number(*x);
  if (auto x = v.find("priority")) m.priority = number(*x);
  if (auto d = v.find("dependsOn")) {
    if (!d->is_array()) throw PluginEvaluationError("PLUGIN_RESULT_INVALID");
    for (auto& s : *d->as_array()) {
      if (!s.is_string()) throw PluginEvaluationError("PLUGIN_RESULT_INVALID");
      m.depends_on.push_back(*s.as_string());
    }
  }
  return m;
}
}  // namespace
PluginEvaluationError::PluginEvaluationError(std::string c, std::string reason,
                                             std::string detail)
    : std::runtime_error(detail.empty() ? c : c + ": " + detail),
      code(std::move(c)),
      termination(reason.empty() ? "confirmed" : "unknown"),
      reconciliation(reason.empty() ? "" : reconcile(reason)) {}
struct IsolatedPlugin::State {
  PluginWorker worker;
  EvaluateLimits limits;
  size_t grace;
  std::string name;
  bool trusted;
  InvocationGate gate;
  std::atomic<bool> closed = false;
  std::atomic<size_t> sequence = 0;
  mutable std::mutex mutex;
  IsolationReport report;
  ~State() { stop(); }
  void stop(std::string reason = {}) {
    if (closed.exchange(true)) return;
    bool confirmed = false;
    try {
      confirmed = worker.stop(grace);
    } catch (...) {
      confirmed = false;
    }
    std::lock_guard lock(mutex);
    if (!confirmed && reason.empty()) reason = "cancel";
    report.termination = reason.empty() ? "confirmed" : "unknown";
    if (!reason.empty()) report.reconciliation = reconcile(reason);
  }
  Value exchange(Value request, const CancellationToken& token, bool init) {
    using namespace std::chrono;
    auto timeout = init ? limits.timeout_ms + grace : limits.invoke_timeout_ms;
    auto start = steady_clock::now();
    auto response = std::make_shared<std::promise<std::string>>();
    auto result = response->get_future();
    auto encoded = runtime::serialize_json(request);
    if (!encoded.ok()) throw PluginEvaluationError("PLUGIN_INPUT_INVALID");
    auto check = [&] {
      if (token.cancelled())
        throw PluginEvaluationError(
            init ? "PLUGIN_EVAL_ABORTED" : "PLUGIN_INVOKE_ABORTED", "cancel");
      if (closed) throw PluginEvaluationError("PLUGIN_EVAL_CLOSED");
      if (static_cast<size_t>(
              duration_cast<milliseconds>(steady_clock::now() - start)
                  .count()) >= timeout)
        throw PluginEvaluationError(
            init ? "PLUGIN_EVAL_TIMEOUT" : "PLUGIN_INVOKE_TIMEOUT", "timeout");
    };
    check();
    worker.send(*encoded.text + "\n", [response](std::string line) {
      try {
        response->set_value(std::move(line));
      } catch (const std::future_error&) {
      }
    });
    while (result.wait_for(milliseconds(1)) != std::future_status::ready)
      check();
    check();
    auto raw = result.get();
    if (raw == "PLUGIN_WORKER_EXITED") throw PluginEvaluationError(raw);
    if (raw == "PLUGIN_OUTPUT_LIMIT" || raw.size() > limits.max_output_bytes)
      throw PluginEvaluationError("PLUGIN_OUTPUT_LIMIT", "output-limit");
    auto parsed = runtime::parse_json(raw);
    if (!parsed.ok() ||
        text(*parsed.value, "t") != (init ? "result" : "invokeResult") ||
        (!init && text(*parsed.value, "id") != text(request, "id")))
      throw PluginEvaluationError("PLUGIN_RESULT_INVALID");
    return std::move(*parsed.value);
  }
  InvokeResult invoke(std::string id, Value event,
                      const CancellationToken& token) {
    InvocationGate current;
    {
      std::lock_guard lock(mutex);
      if (closed)
        return {false, {}, "PLUGIN_EVAL_CLOSED", report.reconciliation};
      current = gate;
    }
    try {
      if (current)
        current({name, id, event, trusted, id.substr(0, id.find(":"))});
    } catch (const std::exception& e) {
      return {false, {}, e.what(), {}};
    } catch (...) {
      return {false, {}, "PLUGIN_INVOCATION_DENIED", {}};
    }
    try {
      auto msg = exchange(
          Value::object(
              {{"t", Value::string("invoke")},
               {"id", Value::string("invoke:" + std::to_string(++sequence))},
               {"handlerId", Value::string(id)},
               {"event", std::move(event)}}),
          token, false);
      auto value = msg.find("value");
      return {
          flag(msg, "ok"), value ? *value : Value{}, text(msg, "error"), {}};
    } catch (const PluginEvaluationError& e) {
      stop(e.code == "PLUGIN_INVOKE_ABORTED"   ? "cancel"
           : e.code == "PLUGIN_INVOKE_TIMEOUT" ? "timeout"
           : e.code == "PLUGIN_OUTPUT_LIMIT"   ? "output-limit"
                                               : "");
      std::lock_guard lock(mutex);
      return {false, {}, e.code, report.reconciliation};
    } catch (...) {
      stop("invoke");
      return {false, {}, "PLUGIN_INVOKE_FAILED", reconcile("invoke")};
    }
  }
};
bool IsolatedPlugin::closed() const { return state_->closed; }
IsolationReport IsolatedPlugin::report() const {
  std::lock_guard lock(state_->mutex);
  return state_->report;
}
void IsolatedPlugin::set_invocation_gate(InvocationGate gate) {
  std::lock_guard lock(state_->mutex);
  state_->gate = std::move(gate);
}
InvokeResult IsolatedPlugin::invoke(std::string id, Value event,
                                    const CancellationToken& token) const {
  return state_->invoke(std::move(id), std::move(event), token);
}
void IsolatedPlugin::terminate() const { state_->stop(); }
IsolatedPlugin evaluate_plugin_source(const PluginSource& source,
                                      const EvaluateOptions& opts) {
  verify_plugin_source_digest(source);
  if (opts.before_evaluate) opts.before_evaluate(source);
  if (!source.trusted && !opts.allow_untrusted_evaluation)
    throw PluginEvaluationError("PLUGIN_UNTRUSTED_EVALUATION_DENIED");
  if (!opts.launch) throw PluginEvaluationError("PLUGIN_WORKER_UNAVAILABLE");
  auto state = std::make_shared<IsolatedPlugin::State>();
  auto& l = state->limits;
  l = source.limits;
  state->trusted = source.trusted;
  state->grace = opts.terminate_grace_ms;
  state->gate = opts.invocation_gate;
  state->worker = opts.launch({filtered(opts.env), l.max_old_space_mb,
                               l.max_output_bytes, source.trusted});
  if (!state->worker.send || !state->worker.stop)
    throw PluginEvaluationError("PLUGIN_WORKER_INVALID");
  auto limits =
      Value::object({{"timeoutMs", Value::u64(l.timeout_ms)},
                     {"invokeTimeoutMs", Value::u64(l.invoke_timeout_ms)},
                     {"maxOutputBytes", Value::u64(l.max_output_bytes)},
                     {"maxContributions", Value::u64(l.max_contributions)}});
  auto msg =
      state->exchange(Value::object({{"t", Value::string("init")},
                                     {"name", Value::string(source.name)},
                                     {"source", Value::string(source.source)},
                                     {"digest", Value::string(source.digest)},
                                     {"limits", limits}}),
                      opts.signal, true);
  if (!flag(msg, "ok")) {
    auto code = text(msg, "code", "PLUGIN_EVAL_FAILED");
    throw PluginEvaluationError(code,
                                code == "PLUGIN_EVAL_TIMEOUT"   ? "timeout"
                                : code == "PLUGIN_OUTPUT_LIMIT" ? "output-limit"
                                                                : "",
                                text(msg, "error"));
  }
  if (text(msg, "digest", source.digest) != source.digest)
    throw PluginEvaluationError("PLUGIN_DIGEST_MISMATCH");
  IsolatedPlugin out(state);
  auto& p = out.plugin;
  state->name = p.name = text(msg, "name", source.name);
  p.version = source.version;
  p.meta.digest = source.digest;
  p.meta.trusted = source.trusted;
  p.meta.source = source.origin;
  p.meta.capabilities = source.capabilities;
  out.install_registered = flag(msg, "installRegistered");
  state->report.digest_verified = true;
  if (state->worker.child_process)
    state->report.top_level_execution = "child-process";
  auto describe = [&](std::string kind, std::string name, std::string event,
                      std::string id) {
    bool executable = kind != "section" && kind != "service";
    bool allowed = executable && source.trusted;
    state->report.capabilities.push_back(
        {kind, name, event, id,
         allowed ? (state->worker.child_process ? "child-process-ipc" : "child-vm-ipc") : "host-data",
         allowed      ? "TRUSTED_IPC_PROXY"
         : executable ? "UNTRUSTED_HOST_EXECUTION_BLOCKED"
                      : "DATA_ONLY_CONTRIBUTION",
         allowed});
  };
  auto items = msg.find("contributions");
  if (items) {
    if (!items->is_array())
      throw PluginEvaluationError("PLUGIN_RESULT_INVALID");
    if (items->size() > l.max_contributions)
      throw PluginEvaluationError("PLUGIN_CONTRIBUTION_LIMIT");
    for (auto& item : *items->as_array()) {
      auto kind = text(item, "kind");
      auto data = kind == "tool" ? item.find("tool") : &item;
      if (!data) throw PluginEvaluationError("PLUGIN_RESULT_INVALID");
      auto id = text(*data, "handlerId"), name = text(*data, "name"),
           event = text(item, "event");
      describe(kind, name, event, id);
      PluginContribution c;
      c.meta = metadata(item);
      if (kind == "section")
        c.payload = PluginSection{text(item, "text")};
      else if (kind == "service") {
        auto value = item.find("value");
        c.payload = PluginService{name, value ? std::any(*value) : std::any{}};
      } else {
        if (id.empty()) throw PluginEvaluationError("PLUGIN_RESULT_INVALID");
        auto invoke = [state, id](const Value& input,
                                  const CancellationToken& token) {
          return state->invoke(id, input, token);
        };
        if (kind == "tool") {
          PluginTool tool;
          tool.name = name;
          tool.description = text(*data, "description");
          if (auto params = data->find("parameters")) {
            if (!params->is_array())
              throw PluginEvaluationError("PLUGIN_RESULT_INVALID");
            for (auto& param : *params->as_array())
              tool.parameters.push_back(
                  {text(param, "name"), text(param, "type"),
                   text(param, "description"), flag(param, "required")});
          }
          tool.execute = [invoke](auto& input, auto& token) {
            auto r = invoke(input, token);
            if (!r.ok)
              throw std::runtime_error(
                  r.error.empty() ? "PLUGIN_TOOL_INVOKE_FAILED" : r.error);
            return r.value;
          };
          c.payload = std::move(tool);
        } else if (kind == "hook")
          c.payload =
              PluginHook{event, [invoke](auto& input) { invoke(input, {}); }};
        else if (kind == "wrap")
          c.payload = PluginWrap{name, [invoke](auto& input, auto& token) {
                                   invoke(input, token);
                                 }};
        else if (kind == "task")
          c.payload = PluginTask{name, [invoke] { invoke({}, {}); }};
        else
          throw PluginEvaluationError("PLUGIN_RESULT_INVALID");
      }
      p.contributions.push_back(std::move(c));
    }
  }
  if (out.install_registered) describe("install", {}, {}, {});
  p.install = [state, registered = out.install_registered]() -> Disposer {
    if (registered && state->trusted) {
      auto r = state->invoke("install", {}, {});
      if (!r.ok) throw std::runtime_error(r.error);
    }
    return [state] { state->stop(); };
  };
  return out;
}
}  // namespace zeta::agent_framework
