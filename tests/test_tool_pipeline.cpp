// AC-03: discovery, validation (no execution on failure), execution and
// normalization stages with their error semantics.
#include <thread>

#include "test_support.hpp"

using namespace ztest;
using zeta::framework::Contract;
using zeta::framework::FieldType;

namespace {
int g_executions = 0;

ToolHandlerResult echo_text(const Value& args, const CancellationToken&) {
  ++g_executions;
  std::string text;
  if (const auto* v = args.find("text")) {
    if (const auto* s = v->as_string()) text = *s;
  }
  return ToolHandlerResult::success(Value::string("out:" + text));
}

ToolDescriptor echo_descriptor(const std::string& name) {
  ToolDescriptor d;
  d.name = name;
  d.description = "echoes text with a prefix";
  d.arguments = Contract(name + "-args", 1)
                    .field("text", FieldType::String, true)
                    .field("count", FieldType::I64, false);
  return d;
}

ToolCallRequest call(const std::string& name, Value args) {
  ToolCallRequest c;
  c.id = "t1";
  c.name = name;
  c.arguments = std::move(args);
  return c;
}
}  // namespace

int main() {
  CancellationToken token;
  ToolRegistry registry;
  CHECK(registry.list_tools().empty());
  CHECK(registry.max_result_chars() == 8192);

  auto reg = registry.register_tool(echo_descriptor("echo"), echo_text);
  CHECK(reg.accepted);
  CHECK(registry.find_tool("echo").has_value());
  CHECK(registry.list_tools().size() == 1);

  // Duplicate registration of a non-replaceable tool rejects at discovery.
  {
    g_executions = 0;
    auto dup = registry.register_tool(echo_descriptor("echo"), echo_text);
    CHECK(!dup.accepted);
    CHECK(dup.code == kToolError);
    CHECK(dup.stage == ToolStage::Discovery);
    auto found = registry.find_tool("echo");
    CHECK(found.has_value());
  }

  // Success path reaches normalization with the handler output intact.
  {
    g_executions = 0;
    auto result = registry.execute(
        call("echo", Value::object({{"text", Value::string("hi")}})), token);
    CHECK(result.ok);
    CHECK(result.stage == ToolStage::Normalization);
    CHECK(result.content == "out:hi");
    CHECK(result.output.is_string());
    CHECK(g_executions == 1);
  }

  // Validation failures never execute the handler.
  {
    g_executions = 0;
    auto missing = registry.execute(call("echo", Value::object({})), token);
    CHECK(!missing.ok);
    CHECK(missing.error_code == kToolError);
    CHECK(missing.stage == ToolStage::Validation);
    CHECK_CONTAINS(missing.error_message, "text");

    auto wrong_type = registry.execute(
        call("echo", Value::object({{"text", Value::i64(3)}})), token);
    CHECK(!wrong_type.ok);
    CHECK(wrong_type.stage == ToolStage::Validation);

    auto not_object = registry.execute(call("echo", Value::string("hi")), token);
    CHECK(!not_object.ok);
    CHECK(not_object.stage == ToolStage::Validation);
    CHECK(g_executions == 0);
  }

  // Unknown tool rejects at the discovery stage.
  {
    auto unknown = registry.execute(call("nope", Value::object({})), token);
    CHECK(!unknown.ok);
    CHECK(unknown.error_code == kToolError);
    CHECK(unknown.stage == ToolStage::Discovery);
    CHECK_CONTAINS(unknown.error_message, "nope");
  }

  // Handler-reported failure keeps its code and message.
  {
    ToolDescriptor d = echo_descriptor("failing");
    auto r = registry.register_tool(
        d, [](const Value&, const CancellationToken&) {
          return ToolHandlerResult::failure("bad input", "E-CUSTOM-9");
        });
    CHECK(r.accepted);
    auto result = registry.execute(
        call("failing", Value::object({{"text", Value::string("x")}})), token);
    CHECK(!result.ok);
    CHECK(result.error_code == "E-CUSTOM-9");
    CHECK(result.error_message == "bad input");
    CHECK(result.stage == ToolStage::Execution);
    CHECK(result.content.empty());
  }

  // A throwing handler is contained as a structured execution failure.
  {
    ToolDescriptor d = echo_descriptor("throwing");
    auto r = registry.register_tool(
        d, [](const Value&, const CancellationToken&) -> ToolHandlerResult {
          throw std::runtime_error("boom");
        });
    CHECK(r.accepted);
    auto result = registry.execute(
        call("throwing", Value::object({{"text", Value::string("x")}})), token);
    CHECK(!result.ok);
    CHECK(result.error_code == kToolError);
    CHECK(result.stage == ToolStage::Execution);
    CHECK_CONTAINS(result.error_message, "boom");
  }

  // Object output normalizes to JSON text containing the payload.
  {
    ToolDescriptor d = echo_descriptor("objecty");
    auto r = registry.register_tool(
        d, [](const Value&, const CancellationToken&) {
          return ToolHandlerResult::success(
              Value::object({{"a", Value::i64(1)}}));
        });
    CHECK(r.accepted);
    auto result = registry.execute(
        call("objecty", Value::object({{"text", Value::string("x")}})), token);
    CHECK(result.ok);
    CHECK_CONTAINS(result.content, "\"a\"");
    CHECK(result.output.is_object());
  }

  // Overlong normalized content is cut with a truncation marker.
  {
    registry.set_max_result_chars(10);
    CHECK(registry.max_result_chars() == 10);
    ToolDescriptor d = echo_descriptor("long");
    auto r = registry.register_tool(
        d, [](const Value&, const CancellationToken&) {
          return ToolHandlerResult::success(
              Value::string(std::string(100, 'x')));
        });
    CHECK(r.accepted);
    auto result = registry.execute(
        call("long", Value::object({{"text", Value::string("x")}})), token);
    CHECK(result.ok);
    CHECK(result.truncated);
    CHECK(result.content.size() <= 10 + 12);
    CHECK(result.content.rfind("xxxxxxxxxx", 0) == 0);
    registry.set_max_result_chars(8192);
  }

  // Cooperative timeout: a late handler result is discarded.
  {
    ToolDescriptor d = echo_descriptor("slow");
    d.timeout = std::chrono::milliseconds(5);
    auto r = registry.register_tool(
        d, [](const Value&, const CancellationToken&) {
          std::this_thread::sleep_for(std::chrono::milliseconds(60));
          return ToolHandlerResult::success(Value::string("late"));
        });
    CHECK(r.accepted);
    auto result = registry.execute(
        call("slow", Value::object({{"text", Value::string("x")}})), token);
    CHECK(!result.ok);
    CHECK(result.error_code == kToolError);
    CHECK(result.stage == ToolStage::Execution);
    CHECK_CONTAINS(result.error_message, "timed out");
    CHECK(result.content.empty());
  }

  // A cancelled token stops execution before the handler runs.
  {
    g_executions = 0;
    CancellationToken cancelled;
    cancelled.cancel();
    auto result = registry.execute(
        call("echo", Value::object({{"text", Value::string("hi")}})),
        cancelled);
    CHECK(!result.ok);
    CHECK(result.stage == ToolStage::Execution);
    CHECK(g_executions == 0);
  }

  return ztest::finish("test_tool_pipeline");
}
