#include "zeta/agent_framework/agent.hpp"

namespace zeta::agent_framework {
namespace {

using SessionResult = AgentResult<std::unique_ptr<Session>>;

SessionResult restore_failure(std::string message) {
  return SessionResult::failure(kAgentStateError, std::move(message));
}

const Value* field(const Value& object, const char* key) {
  return object.find(key);
}

// Reads a required string field; nullopt when missing or mistyped.
std::optional<std::string> string_field(const Value& object, const char* key) {
  const auto* value = field(object, key);
  if (value == nullptr) return std::nullopt;
  const auto* text = value->as_string();
  if (text == nullptr) return std::nullopt;
  return *text;
}

std::optional<bool> bool_field(const Value& object, const char* key) {
  const auto* value = field(object, key);
  if (value == nullptr) return std::nullopt;
  return value->as_bool();
}

std::optional<std::int64_t> i64_field(const Value& object, const char* key) {
  const auto* value = field(object, key);
  if (value == nullptr) return std::nullopt;
  return value->as_i64();
}

std::int64_t nonnegative(std::optional<std::int64_t> value) {
  if (!value.has_value() || *value < 0) return 0;
  return *value;
}

Value message_to_value(const Message& message) {
  return Value::object({
      {"role", Value::string(role_name(message.role))},
      {"content", Value::string(message.content)},
      {"tool_call_id", Value::string(message.tool_call_id)},
      {"tool_name", Value::string(message.tool_name)},
      {"pinned", Value::boolean(message.pinned)},
      {"summary", Value::boolean(message.summary)},
  });
}

Value decision_to_value(const Decision& decision) {
  return Value::object({
      {"kind", Value::string(decision_kind_name(decision.kind))},
      {"reason", Value::string(decision.reason)},
      {"modified_arguments", decision.modified_arguments},
  });
}

Value pending_to_value(const InboundMessage& item) {
  return Value::object({
      {"kind",
       Value::string(item.kind == InboundMessage::Kind::Prompt
                         ? "prompt"
                         : "decision")},
      {"text", Value::string(item.text)},
      {"pinned", Value::boolean(item.pinned)},
      {"decision", decision_to_value(item.decision)},
  });
}

std::optional<Message> message_from_value(const Value& value) {
  if (!value.is_object()) return std::nullopt;
  auto role = string_field(value, "role");
  auto content = string_field(value, "content");
  if (!role.has_value() || !content.has_value()) return std::nullopt;
  auto parsed_role = role_from_name(*role);
  if (!parsed_role.has_value()) return std::nullopt;
  Message message;
  message.role = *parsed_role;
  message.content = *content;
  if (const auto* v = field(value, "tool_call_id")) {
    const auto* text = v->as_string();
    if (text == nullptr) return std::nullopt;
    message.tool_call_id = *text;
  }
  if (const auto* v = field(value, "tool_name")) {
    const auto* text = v->as_string();
    if (text == nullptr) return std::nullopt;
    message.tool_name = *text;
  }
  if (auto pinned = bool_field(value, "pinned")) {
    message.pinned = *pinned;
  } else if (field(value, "pinned") != nullptr) {
    return std::nullopt;
  }
  if (auto summary = bool_field(value, "summary")) {
    message.summary = *summary;
  } else if (field(value, "summary") != nullptr) {
    return std::nullopt;
  }
  return message;
}

std::optional<Decision> decision_from_value(const Value& value) {
  if (!value.is_object()) return std::nullopt;
  auto kind = string_field(value, "kind");
  if (!kind.has_value()) return std::nullopt;
  auto parsed = decision_kind_from_name(*kind);
  if (!parsed.has_value()) return std::nullopt;
  Decision decision;
  decision.kind = *parsed;
  if (auto reason = string_field(value, "reason")) {
    decision.reason = *reason;
  } else if (field(value, "reason") != nullptr) {
    return std::nullopt;
  }
  if (const auto* args = field(value, "modified_arguments")) {
    decision.modified_arguments = *args;
  }
  return decision;
}

std::optional<InboundMessage> pending_from_value(const Value& value) {
  if (!value.is_object()) return std::nullopt;
  auto kind = string_field(value, "kind");
  if (!kind.has_value()) return std::nullopt;
  InboundMessage item;
  if (*kind == "prompt") {
    auto text = string_field(value, "text");
    if (!text.has_value()) return std::nullopt;
    item.kind = InboundMessage::Kind::Prompt;
    item.text = *text;
    if (auto pinned = bool_field(value, "pinned")) {
      item.pinned = *pinned;
    } else if (field(value, "pinned") != nullptr) {
      return std::nullopt;
    }
    return item;
  }
  if (*kind == "decision") {
    const auto* decision_value = field(value, "decision");
    if (decision_value == nullptr) return std::nullopt;
    auto decision = decision_from_value(*decision_value);
    if (!decision.has_value()) return std::nullopt;
    item.kind = InboundMessage::Kind::Decision;
    item.decision = *decision;
    return item;
  }
  return std::nullopt;
}

}  // namespace

framework::Value Session::snapshot_body() const {
  SessionSnapshot surface;
  SessionStats counters;
  {
    std::lock_guard<std::mutex> lock(mu_);
    surface = surface_.snapshot();
    counters = stats_;
  }
  auto messages = project_surface_entries(
      surface.entries, options_.compaction
                           ? options_.compaction->max_output_bytes
                           : ByteLimit{});
  std::vector<Value> message_values;
  message_values.reserve(messages.size());
  for (const auto& message : messages) {
    message_values.push_back(message_to_value(message));
  }
  std::vector<Value> pending_values;
  for (const auto& item : inbox_.snapshot_items()) {
    pending_values.push_back(pending_to_value(item));
  }
  const CompressionPolicy& policy = options_.compression;
  return Value::object({
      {"version", Value::i64(kSessionSchemaVersion)},
      {"id", Value::string(id_)},
      {"messages", Value::array(std::move(message_values))},
      {"surface", surface.to_value()},
      {"pending", Value::array(std::move(pending_values))},
      {"policy",
       Value::object({
           {"max_messages", Value::i64(static_cast<std::int64_t>(
                                policy.max_messages))},
           {"max_chars",
            Value::i64(static_cast<std::int64_t>(policy.max_chars))},
           {"keep_recent",
            Value::i64(static_cast<std::int64_t>(policy.keep_recent))},
       })},
      {"counters",
       Value::object({
           {"turns", Value::i64(static_cast<std::int64_t>(counters.turns))},
           {"compressions",
            Value::i64(static_cast<std::int64_t>(counters.compressions))},
           {"dropped_messages",
            Value::i64(
                static_cast<std::int64_t>(counters.dropped_messages))},
       })},
  });
}

AgentResult<std::string> Session::snapshot() const {
  const framework::Document document = framework::Document::unchecked(
      kSessionContract, kSessionSchemaVersion, snapshot_body());
  auto text = document.to_json();
  if (!text.ok()) {
    return AgentResult<std::string>::failure(
        kAgentStateError,
        "snapshot serialization failed: " +
            text.error.value_or("unknown error"));
  }
  return AgentResult<std::string>::success(*text.text);
}

AgentResult<std::unique_ptr<Session>> Session::restore(
    const std::string& snapshot_json, SessionOptions options,
    SessionDeps deps) {
  auto parsed = framework::document_from_json(snapshot_json);
  if (!parsed.ok()) {
    return restore_failure("invalid snapshot: " +
                           parsed.error.value_or("unparseable document"));
  }
  const framework::Document& document = *parsed.document;
  if (document.contract_name != kSessionContract ||
      document.schema_version != kSessionSchemaVersion) {
    return restore_failure("snapshot contract or version mismatch");
  }
  return restore_from_body(document.body, options, std::move(deps));
}

SessionResult Session::restore_from_body(const framework::Value& body,
                                         SessionOptions options,
                                         SessionDeps deps) {
  if (!body.is_object()) {
    return restore_failure("snapshot body must be an object");
  }
  auto version = i64_field(body, "version");
  if (!version.has_value() || *version != kSessionSchemaVersion) {
    return restore_failure("snapshot version mismatch");
  }
  auto id = string_field(body, "id");
  if (!id.has_value() || id->empty()) {
    return restore_failure("snapshot id is missing");
  }
  const auto* messages_value = field(body, "messages");
  if (messages_value == nullptr || !messages_value->is_array()) {
    return restore_failure("snapshot messages must be an array");
  }
  std::vector<Message> messages;
  for (const auto& item : *messages_value->as_array()) {
    auto message = message_from_value(item);
    if (!message.has_value()) {
      return restore_failure("snapshot message is malformed");
    }
    messages.push_back(*message);
  }
  std::vector<InboundMessage> pending;
  if (const auto* pending_value = field(body, "pending")) {
    if (!pending_value->is_array()) {
      return restore_failure("snapshot pending must be an array");
    }
    for (const auto& item : *pending_value->as_array()) {
      auto parsed_item = pending_from_value(item);
      if (!parsed_item.has_value()) {
        return restore_failure("snapshot pending entry is malformed");
      }
      pending.push_back(*parsed_item);
    }
  }
  SessionStats counters;
  if (const auto* counters_value = field(body, "counters")) {
    if (!counters_value->is_object()) {
      return restore_failure("snapshot counters must be an object");
    }
    counters.turns = static_cast<std::size_t>(
        nonnegative(i64_field(*counters_value, "turns")));
    counters.compressions = static_cast<std::size_t>(
        nonnegative(i64_field(*counters_value, "compressions")));
    counters.dropped_messages = static_cast<std::size_t>(
        nonnegative(i64_field(*counters_value, "dropped_messages")));
  }

  auto created = create(*id, options, std::move(deps));
  if (!created.ok()) return restore_failure(created.error.message);
  std::unique_ptr<Session> session = std::move(*created.value);
  {
    std::lock_guard<std::mutex> lock(session->mu_);
    if (auto surface = body.find("surface")) {
      auto restored = session->surface_.restore(*surface);
      if (!restored.ok()) return restore_failure(restored.error.message);
    } else {
      for (auto& message : messages)
        session->surface_.append(std::move(message));
    }
    session->stats_ = counters;
  }
  for (auto& item : pending) {
    if (!session->inbox_.try_push(std::move(item))) {
      return restore_failure("snapshot pending exceeds inbox capacity");
    }
  }
  return SessionResult::success(std::move(session));
}

SessionStore::SessionStore(std::unique_ptr<framework::IStore> store)
    : store_(std::move(store)) {}

AgentResult<std::unique_ptr<SessionStore>> SessionStore::open(
    std::string path) {
  framework::StoreOptions options;
  options.path = std::move(path);
  auto opened = framework::open_store(options);
  if (!opened.ok()) {
    return AgentResult<std::unique_ptr<SessionStore>>::failure(
        kAgentStateError,
        opened.error.has_value() ? opened.error->message
                                 : "failed to open document store");
  }
  auto store = std::unique_ptr<SessionStore>(
      new SessionStore(std::move(opened.store)));
  return AgentResult<std::unique_ptr<SessionStore>>::success(
      std::move(store));
}

AgentStatus SessionStore::save(const Session& session) {
  const framework::Document document = framework::Document::unchecked(
      kSessionContract, kSessionSchemaVersion, session.snapshot_body());
  auto result = store_->put(session.id(), document);
  if (!result.ok()) {
    return AgentStatus::failure(
        kAgentStateError,
        result.error.has_value() ? result.error->message
                                 : "failed to save session");
  }
  return AgentStatus::success();
}

AgentResult<std::unique_ptr<Session>> SessionStore::load(
    const std::string& id, SessionOptions options, SessionDeps deps) {
  auto got = store_->get(id);
  if (!got.ok() || !got.found()) {
    return restore_failure("session not found: " + id);
  }
  if (got.document->contract_name != kSessionContract ||
      got.document->schema_version != kSessionSchemaVersion) {
    return restore_failure("stored session contract mismatch: " + id);
  }
  return Session::restore_from_body(got.document->body, options,
                                    std::move(deps));
}

}  // namespace zeta::agent_framework
