#include "zeta/agent_framework/tool_pipeline.hpp"

#include <sstream>

namespace zeta::agent_framework {
namespace {

std::string escape_json_string(const std::string& text) {
  static constexpr char hex[] = "0123456789abcdef";
  std::string out = "\"";
  for (const unsigned char c : text) {
    switch (c) {
      case '"': out += "\\\""; break;
      case '\\': out += "\\\\"; break;
      case '\n': out += "\\n"; break;
      case '\r': out += "\\r"; break;
      case '\t': out += "\\t"; break;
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
    case ToolStage::Discovery: return "discovery";
    case ToolStage::Validation: return "validation";
    case ToolStage::Execution: return "execution";
    case ToolStage::Normalization: return "normalization";
  }
  return "unknown";
}

RegisterToolResult ToolRegistry::register_tool(ToolDescriptor descriptor,
                                               ToolHandler handler) {
  std::lock_guard<std::mutex> lock(mu_);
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
  if (auto it = tools_.find(name); it != tools_.end()) {
    if (!it->second.descriptor.replaceable) {
      return reject_tool(
          ToolStage::Discovery,
          "tool already registered and not replaceable: " + name);
    }
    previous = it->second;
  }
  tools_[name] = Entry{descriptor, handler};
  auto mirror = contributions_.register_typed(tool_contribution(descriptor));
  if (!mirror) {
    // Roll the discovery entry back so both surfaces stay consistent.
    if (previous.has_value()) {
      tools_[name] = *previous;
    } else {
      tools_.erase(name);
    }
    return reject_tool(ToolStage::Discovery,
                       "contribution mirror rejected: " + mirror.error,
                       mirror.code.empty() ? std::string(kToolError)
                                           : mirror.code);
  }
  RegisterToolResult r;
  r.accepted = true;
  r.stage = ToolStage::Discovery;
  return r;
}

RegisterToolResult ToolRegistry::register_contribution(
    framework::Contribution contribution) {
  std::lock_guard<std::mutex> lock(mu_);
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
  std::lock_guard<std::mutex> lock(mu_);
  if (auto it = tools_.find(name); it != tools_.end()) {
    return it->second.descriptor;
  }
  return std::nullopt;
}

std::vector<ToolDescriptor> ToolRegistry::list_tools() const {
  std::lock_guard<std::mutex> lock(mu_);
  std::vector<ToolDescriptor> out;
  out.reserve(tools_.size());
  for (const auto& [name, entry] : tools_) {
    (void)name;
    out.push_back(entry.descriptor);
  }
  return out;
}

std::vector<framework::Contribution> ToolRegistry::list_contributions() const {
  return contributions_.list();
}

NormalizedToolResult ToolRegistry::execute(
    const ToolCallRequest& call, const CancellationToken& token) const {
  Entry entry;
  {
    std::lock_guard<std::mutex> lock(mu_);
    auto it = tools_.find(call.name);
    if (it == tools_.end()) {
      return NormalizedToolResult::failure(
          ToolStage::Discovery, "unknown tool: " + call.name);
    }
    entry = it->second;
  }

  if (token.cancelled()) {
    return NormalizedToolResult::failure(ToolStage::Execution,
                                         "cancelled before execution");
  }
  if (!call.arguments.is_object()) {
    return NormalizedToolResult::failure(
        ToolStage::Validation, "tool arguments must be an object");
  }
  const auto validation = entry.descriptor.arguments.validate(call.arguments);
  if (!validation.ok()) {
    std::string message;
    for (const auto& error : validation.errors) {
      if (!message.empty()) message += "; ";
      message += error.field;
      message += ": ";
      message += error.code;
      message += ": ";
      message += error.message;
    }
    return NormalizedToolResult::failure(ToolStage::Validation, message);
  }

  const auto started = std::chrono::steady_clock::now();
  ToolHandlerResult handler_result;
  std::string thrown;
  try {
    handler_result = entry.handler(call.arguments, token);
  } catch (const std::exception& e) {
    thrown = e.what();
  } catch (...) {
    thrown = "unknown exception";
  }
  const auto elapsed = std::chrono::duration_cast<std::chrono::milliseconds>(
      std::chrono::steady_clock::now() - started);

  if (!thrown.empty()) {
    return NormalizedToolResult::failure(
        ToolStage::Execution, "tool handler threw: " + thrown);
  }
  if (token.cancelled()) {
    return NormalizedToolResult::failure(ToolStage::Execution,
                                         "cancelled during execution");
  }
  if (entry.descriptor.timeout.count() > 0 &&
      elapsed > entry.descriptor.timeout) {
    return NormalizedToolResult::failure(
        ToolStage::Execution,
        "tool timed out after " +
            std::to_string(entry.descriptor.timeout.count()) + " ms");
  }
  if (!handler_result) {
    return NormalizedToolResult::failure(
        ToolStage::Execution,
        handler_result.error_message.empty() ? "tool handler failed"
                                             : handler_result.error_message,
        handler_result.error_code.empty() ? std::string(kToolError)
                                          : handler_result.error_code);
  }

  NormalizedToolResult result;
  result.ok = true;
  result.stage = ToolStage::Normalization;
  result.output = handler_result.output;
  result.content =
      normalize_content(handler_result.output, max_result_chars_,
                        result.truncated);
  return result;
}

bool ToolRegistry::dependency_satisfied_locked(const std::string& name) const {
  if (tools_.find(name) != tools_.end()) return true;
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

}  // namespace zeta::agent_framework