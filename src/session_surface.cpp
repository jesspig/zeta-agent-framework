#include "zeta/agent_framework/session_surface.hpp"

#include <algorithm>
#include <cmath>
#include <set>

#include "zeta/runtime/json.hpp"
namespace zeta::agent_framework {
namespace {
using V = Value;
using FactKind = EstablishedFact::Kind;
const V& get(const V& obj, const char* key) {
  static const V missing;
  auto p = obj.find(key);
  return p ? *p : missing;
}
const std::string* str(const V& obj, const char* key) {
  return get(obj, key).as_string();
}
bool strings(const V& array, std::vector<std::string>& out,
             bool nonempty = false) {
  if (!array.is_array()) return false;
  for (auto& v : *array.as_array()) {
    if (!v.is_string() || (nonempty && !v.size())) return false;
    out.push_back(*v.as_string());
  }
  return true;
}
V list(const std::vector<std::string>& values) {
  V::Array a;
  for (auto& s : values) a.push_back(V::string(s));
  return V::array(std::move(a));
}
double number(const V& value) {
  if (auto n = value.as_i64()) return *n;
  if (auto n = value.as_u64()) return *n;
  return value.as_f64().value_or(-1);
}
bool valid(double x) { return std::isfinite(x) && x >= 0; }
AgentStatus invalid(std::string reason) {
  return AgentStatus::failure(kAgentStateError, std::move(reason));
}
V encode(const Message& m) {
  V value = V::object(
      {{"role",
        V::string(m.role == Role::Tool ? "toolResult" : role_name(m.role))},
       {"content", m.structured_content.value_or(V::string(m.content))}});
  if (!m.tool_call_id.empty())
    value.set("toolCallId", V::string(m.tool_call_id));
  if (!m.tool_name.empty()) value.set("toolName", V::string(m.tool_name));
  if (m.is_error) value.set("isError", V::boolean(true));
  if (m.pinned) value.set("pinned", V::boolean(true));
  if (m.summary) value.set("summary", V::boolean(true));
  if (!m.tool_calls.empty()) {
    V::Array calls;
    for (auto& c : m.tool_calls)
      calls.push_back(V::object({{"id", V::string(c.id)},
                                 {"name", V::string(c.name)},
                                 {"arguments", V::string(c.arguments)}}));
    value.set("toolCalls", V::array(std::move(calls)));
  }
  return value;
}
bool decode(const V& value, Message& m) {
  auto role = str(value, "role");
  auto content = value.find("content");
  if (!role || !content) return false;
  auto parsed = *role == "toolResult" ? Role::Tool : role_from_name(*role);
  if (!parsed) return false;
  m.role = *parsed;
  if (content->is_string()) {
    m.content = *content->as_string();
  } else {
    auto json = runtime::serialize_json(*content);
    if (!json.ok()) return false;
    m.structured_content = *content;
    if (!content->is_null()) m.content = *json.text;
  }
  for (auto [key, out] :
       {std::pair{"toolCallId", &m.tool_call_id}, {"toolName", &m.tool_name}}) {
    if (auto v = value.find(key)) {
      if (!v->is_string()) return false;
      *out = *v->as_string();
    }
  }
  for (auto [key, out] : {std::pair{"pinned", &m.pinned},
                          {"summary", &m.summary},
                          {"isError", &m.is_error}}) {
    if (auto v = value.find(key)) {
      if (!v->is_bool()) return false;
      *out = *v->as_bool();
    }
  }
  if (auto calls = value.find("toolCalls")) {
    if (!calls->is_array()) return false;
    for (auto& c : *calls->as_array()) {
      auto id = str(c, "id"), name = str(c, "name"), args = str(c, "arguments");
      if (!id || !name || !args) return false;
      m.tool_calls.push_back({*id, *name, *args});
    }
  }
  return true;
}
}  // namespace
Value SemanticRecap::to_value() const {
  V::Array facts, changes, checks;
  for (auto& f : established_facts)
    facts.push_back(V::object(
        {{"text", V::string(f.text)},
         {"kind", V::string(f.kind == FactKind::Observation ? "observation"
                                                            : "unverified")}}));
  for (auto& c : applied_changes)
    changes.push_back(V::object({{"file", V::string(c.file)},
                                 {"what", V::string(c.what)},
                                 {"verified", V::boolean(c.verified)}}));
  for (auto& c : verification)
    checks.push_back(V::object(
        {{"check", V::string(c.check)}, {"result", V::string(c.result)}}));
  return V::object({{"objective", V::string(objective)},
                    {"establishedFacts", V::array(std::move(facts))},
                    {"appliedChanges", V::array(std::move(changes))},
                    {"verification", V::array(std::move(checks))},
                    {"deadEnds", list(dead_ends)},
                    {"remainingPlan", list(remaining_plan)}});
}
AgentResult<SemanticRecap> SemanticRecap::parse(const Value& v) {
  using Result = AgentResult<SemanticRecap>;
  auto fail = []() {
    return Result::failure(kAgentStateError, "invalid six-segment recap");
  };
  SemanticRecap r;
  auto objective = str(v, "objective");
  auto facts = get(v, "establishedFacts").as_array(),
       changes = get(v, "appliedChanges").as_array(),
       checks = get(v, "verification").as_array();
  if (v.size() != 6 || !objective || !facts || !changes || !checks ||
      !strings(get(v, "deadEnds"), r.dead_ends) ||
      !strings(get(v, "remainingPlan"), r.remaining_plan))
    return fail();
  r.objective = *objective;
  for (auto& f : *facts) {
    auto kind = str(f, "kind"), text = str(f, "text");
    if (!kind || !text || (*kind != "observation" && *kind != "unverified"))
      return fail();
    r.established_facts.push_back({*text, *kind == "observation"
                                              ? FactKind::Observation
                                              : FactKind::Unverified});
  }
  for (auto& c : *changes) {
    auto file = str(c, "file"), what = str(c, "what");
    auto verified = get(c, "verified").as_bool();
    if (!file || !what || !verified) return fail();
    r.applied_changes.push_back({*file, *what, *verified});
  }
  for (auto& c : *checks) {
    auto check = str(c, "check"), result = str(c, "result");
    if (!check || !result) return fail();
    r.verification.push_back({*check, *result});
  }
  return Result::success(std::move(r));
}
Value SessionSnapshot::to_value() const {
  V::Array items, records;
  for (auto& e : entries) {
    if (auto m = std::get_if<Message>(&e))
      items.push_back(
          V::object({{"kind", V::string("message")}, {"message", encode(*m)}}));
    else {
      auto& r = std::get<RecapEntry>(e);
      items.push_back(V::object({{"kind", V::string("recap")},
                                 {"recap", r.recap.to_value()},
                                 {"uris", list(r.uris)}}));
    }
  }
  for (auto& l : lineage)
    records.push_back(
        V::object({{"threshold", V::f64(l.threshold)},
                   {"recap", l.recap.to_value()},
                   {"uris", list(l.uris)},
                   {"preTokenCount", V::f64(l.pre_token_count)}}));
  return V::object({{"entries", V::array(std::move(items))},
                    {"lineage", V::array(std::move(records))}});
}
AgentStatus SessionSurface::restore(const Value& v) {
  SessionSnapshot next;
  auto entries = get(v, "entries").as_array(),
       lineage = get(v, "lineage").as_array();
  if (!entries || !lineage) return invalid("invalid surface snapshot");
  for (auto& e : *entries) {
    auto kind = str(e, "kind");
    if (kind && *kind == "message") {
      Message m;
      if (!decode(get(e, "message"), m))
        return invalid("invalid surface message");
      next.entries.push_back(std::move(m));
    } else {
      auto r = SemanticRecap::parse(get(e, "recap"));
      Uris uris;
      if (!kind || *kind != "recap" || !r.ok() ||
          !strings(get(e, "uris"), uris, true))
        return invalid("invalid surface recap");
      next.entries.emplace_back(
          RecapEntry{std::move(*r.value), std::move(uris)});
    }
  }
  for (auto& l : *lineage) {
    auto r = SemanticRecap::parse(get(l, "recap"));
    Uris uris;
    double threshold = number(get(l, "threshold")),
           pre = number(get(l, "preTokenCount"));
    if (!r.ok() || !strings(get(l, "uris"), uris, true) || !valid(threshold) ||
        !valid(pre))
      return invalid("invalid lineage");
    next.lineage.push_back(
        {threshold, std::move(*r.value), std::move(uris), pre});
  }
  std::lock_guard lock(mutex_);
  state_ = std::move(next);
  reset_identities_locked();
  return AgentStatus::success();
}
SessionSnapshot SessionSurface::snapshot() const {
  std::lock_guard lock(mutex_);
  return state_;
}
AgentStatus SessionSurface::append_value(const Value& value) {
  Message message;
  if (!decode(value, message) || message.role == Role::Decision ||
      *str(value, "role") == "tool")
    return invalid("invalid surface message");
  return append(std::move(message));
}
AgentStatus SessionSurface::append(Message message) {
  if (message.role < Role::User || message.role > Role::Decision)
    return invalid("invalid role");
  std::lock_guard lock(mutex_);
  state_.entries.emplace_back(std::move(message));
  identities_.push_back(++revision_);
  return AgentStatus::success();
}
AgentStatus SessionSurface::replace(std::size_t start, std::size_t stop,
                                    CompactionLineage op) {
  std::lock_guard lock(mutex_);
  return replace_locked(start, stop, std::move(op));
}
AgentStatus SessionSurface::replace_locked(std::size_t start, std::size_t stop,
                                           CompactionLineage op) {
  auto& entries = state_.entries;
  if (start >= stop || stop > entries.size() || !valid(op.threshold) ||
      !valid(op.pre_token_count) ||
      std::any_of(op.uris.begin(), op.uris.end(),
                  [](auto& uri) { return uri.empty(); }))
    return invalid("invalid surface replacement");
  RecapEntry item{op.recap, op.uris};
  state_.lineage.push_back(std::move(op));
  entries[start] = std::move(item);
  entries.erase(entries.begin() + start + 1, entries.begin() + stop);
  identities_[start] = ++revision_;
  identities_.erase(identities_.begin() + start + 1,
                    identities_.begin() + stop);
  return AgentStatus::success();
}
Message project_recap_to_message(const RecapEntry& entry, ByteLimit limit) {
  auto& r = entry.recap;
  std::string
      header =
          "Compacted conversation recap (six segments; objective verbatim):",
      uris;
  for (auto& uri : entry.uris) {
    if (!uris.empty()) uris += " ";
    uris += uri;
  }
  auto pointer = uris.empty() ? "" : " [details: " + uris + "]";
  auto count = [&](const std::string& name, std::size_t n) {
    return "\n" + name + ": " + std::to_string(n) + " item(s)" + pointer;
  };
  std::string plan = "[";
  auto fixed = header.size() + r.objective.size() + uris.size() + 3;
  for (auto& p : r.remaining_plan) {
    auto encoded = runtime::serialize_json(V::string(p));
    if (!encoded.ok()) break;
    auto part = (plan.size() > 1 ? "," : "") + *encoded.text;
    if (limit && fixed + plan.size() + part.size() + 1 > *limit) break;
    plan += part;
  }
  Message m;
  m.role = Role::System;
  m.summary = true;
  m.content = header + "\nobjective: " + r.objective +
              count("establishedFacts", r.established_facts.size()) +
              count("appliedChanges", r.applied_changes.size()) +
              count("verification", r.verification.size()) +
              count("deadEnds", r.dead_ends.size()) +
              "\nremainingPlan: " + plan + "]\nworkspace: " + uris;
  return m;
}
std::vector<Message> project_surface_entries(const SurfaceEntries& entries,
                                             ByteLimit limit) {
  std::vector<Message> out;
  for (auto& e : entries) {
    if (auto m = std::get_if<Message>(&e))
      out.push_back(*m);
    else
      out.push_back(project_recap_to_message(std::get<RecapEntry>(e), limit));
  }
  return out;
}
std::vector<Message> SessionSurface::project(ByteLimit limit) const {
  std::lock_guard lock(mutex_);
  return project_surface_entries(state_.entries, limit);
}
std::vector<EntryGroup> group_entries(const SurfaceEntries& entries) {
  std::vector<EntryGroup> groups;
  for (std::size_t i = 0; i < entries.size();) {
    auto start = i;
    auto m = std::get_if<Message>(&entries[i++]);
    if (m && m->role == Role::Assistant) {
      std::set<std::string> pending;
      for (auto& call : m->tool_calls) pending.insert(call.id);
      while (i < entries.size() && !pending.empty()) {
        auto next = std::get_if<Message>(&entries[i]);
        if (!next) break;
        // Approval decisions can sit between an assistant call and its result.
        if (next->role == Role::Decision &&
            pending.contains(next->tool_call_id)) {
          ++i;
          continue;
        }
        if (next->role != Role::Tool || !pending.erase(next->tool_call_id))
          break;
        ++i;
      }
    }
    groups.push_back({start, i});
  }
  return groups;
}
std::size_t safe_cut_index(const SurfaceEntries& entries,
                           std::size_t preferred) {
  for (auto group : group_entries(entries))
    if (group.end >= preferred) return group.end;
  return entries.size();
}
SurfaceEntries message_boundary_tail(const SurfaceEntries& entries,
                                     std::size_t max_entries) {
  for (auto group : group_entries(entries))
    if (entries.size() - group.start <= max_entries)
      return {entries.begin() + group.start, entries.end()};
  return {};
}
namespace {
std::string lower(std::string text) {
  for (char& c : text)
    if (c >= 'A' && c <= 'Z') c += 32;
  return text;
}
bool check_tool(const std::string& name) {
  auto normalized = lower(name);
  for (auto key : {"test", "check", "verif", "lint", "bun", "npm", "pnpm",
                   "grep", "bash", "shell"})
    if (normalized.find(key) != std::string::npos) return true;
  return false;
}
std::string file_for(const SurfaceCall& c) {
  auto args = runtime::parse_json(c.arguments);
  if (args.ok())
    for (auto key : {"path", "file", "target"})
      if (auto file = str(*args.value, key); file && !file->empty())
        return *file;
  return c.name;
}
}  // namespace
SemanticRecap classify_recap(const SurfaceEntries& entries, const Uris& uris) {
  SemanticRecap r;
  bool first = true;
  for (auto group : group_entries(entries)) {
    for (auto i = group.start; i < group.end; ++i) {
      auto m = std::get_if<Message>(&entries[i]);
      if (!m) continue;
      auto& text = m->content;
      switch (m->role) {
        case Role::System:
          if (!first) r.objective += char(10);
          first = false;
          r.objective += text;
          break;
        case Role::Assistant:
          for (auto& c : m->tool_calls) {
            auto name = lower(c.name);
            if (name != "write" && name != "edit" && name != "create" &&
                name != "apply_patch")
              continue;
            const Message* result = nullptr;
            for (auto j = i + 1; j < group.end; ++j) {
              auto& next = std::get<Message>(entries[j]);
              if (next.role == Role::Tool && next.tool_call_id == c.id) {
                result = &next;
                break;
              }
            }
            r.applied_changes.push_back({file_for(c),
                                         result ? result->content : text,
                                         result && !result->is_error});
          }
          [[fallthrough]];
        case Role::User:
          if (!text.empty())
            r.established_facts.push_back({text, FactKind::Unverified});
          break;
        case Role::Tool:
          if (m->is_error) {
            if (!text.empty()) r.dead_ends.push_back(text);
          } else {
            if (!text.empty())
              r.established_facts.push_back({text, FactKind::Observation});
            if (check_tool(m->tool_name))
              r.verification.push_back({m->tool_name, text});
          }
          break;
        case Role::Decision:
          break;
      }
    }
  }
  for (auto& uri : uris)
    r.remaining_plan.push_back("retrieve " + uri + " when needed");
  return r;
}
void SessionSurface::reset_identities_locked() {
  identities_.resize(state_.entries.size());
  for (auto& id : identities_) id = ++revision_;
}
}  // namespace zeta::agent_framework
