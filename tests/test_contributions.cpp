// AC-04: replaceable tools, dependency gating at discovery, and the six
// framework contribution kinds sharing the registry surface.
#include "test_support.hpp"

using namespace ztest;
using zeta::framework::Contribution;
using zeta::framework::ContributionKind;

namespace {
ToolDescriptor descriptor(const std::string& name) {
  ToolDescriptor d;
  d.name = name;
  d.arguments = zeta::framework::Contract(name + "-args", 1)
                    .field("text", zeta::framework::FieldType::String, false);
  return d;
}

ToolHandler fixed(const std::string& text) {
  return [text](const Value&, const CancellationToken&) {
    return ToolHandlerResult::success(Value::string(text));
  };
}

bool has_contribution(const ToolRegistry& registry, ContributionKind kind,
                      const std::string& name) {
  return registry.contributions().find(kind, name).has_value();
}
}  // namespace

int main() {
  CancellationToken token;

  // Replaceable entry: the second registration wins and executes.
  {
    ToolRegistry registry;
    ToolDescriptor first = descriptor("greeter");
    first.replaceable = true;
    CHECK(registry.register_tool(first, fixed("v1")).accepted);
    ToolDescriptor second = descriptor("greeter");
    CHECK(registry.register_tool(second, fixed("v2")).accepted);
    auto result = registry.execute(
        ToolCallRequest{"1", "greeter", Value::object({})}, token);
    CHECK(result.ok);
    CHECK(result.content == "v2");
    // The framework mirror holds exactly one greeter entry.
    int mirrors = 0;
    for (const auto& c : registry.list_contributions()) {
      if (c.name == "greeter") ++mirrors;
    }
    CHECK(mirrors == 1);
    CHECK(has_contribution(registry, ContributionKind::Service, "greeter"));
  }

  // Non-replaceable entry: replacement rejects and the original runs.
  {
    ToolRegistry registry;
    CHECK(registry.register_tool(descriptor("fixed-tool"), fixed("orig"))
              .accepted);
    auto dup = registry.register_tool(descriptor("fixed-tool"), fixed("new"));
    CHECK(!dup.accepted);
    CHECK(dup.code == kToolError);
    auto result = registry.execute(
        ToolCallRequest{"1", "fixed-tool", Value::object({})}, token);
    CHECK(result.ok);
    CHECK(result.content == "orig");
  }

  // Missing dependency rejects registration; nothing is discoverable.
  {
    ToolRegistry registry;
    ToolDescriptor dependent = descriptor("needs-db");
    dependent.dependencies = {"database"};
    auto rejected = registry.register_tool(dependent, fixed("x"));
    CHECK(!rejected.accepted);
    CHECK(rejected.stage == ToolStage::Discovery);
    CHECK_CONTAINS(rejected.error, "database");
    CHECK(!registry.find_tool("needs-db").has_value());
    CHECK(!has_contribution(registry, ContributionKind::Service, "needs-db"));

    CHECK(registry.register_tool(descriptor("database"), fixed("db"))
              .accepted);
    CHECK(registry.register_tool(dependent, fixed("x")).accepted);
    CHECK(registry.find_tool("needs-db").has_value());
  }

  // A framework contribution can satisfy a tool dependency.
  {
    ToolRegistry registry;
    Contribution authz;
    authz.kind = ContributionKind::Service;
    authz.name = "authz";
    authz.payload = Value::object({{"interface", Value::string("authz.v1")}});
    authz.owner_id = "test";
    CHECK(registry.register_contribution(authz).accepted);
    ToolDescriptor guarded = descriptor("guarded");
    guarded.dependencies = {"authz"};
    CHECK(registry.register_tool(guarded, fixed("ok")).accepted);
  }

  // All six framework contribution kinds register with valid payloads.
  {
    ToolRegistry registry;
    auto make = [](ContributionKind kind, const std::string& name,
                   Value payload) {
      Contribution c;
      c.kind = kind;
      c.name = name;
      c.payload = std::move(payload);
      c.owner_id = "test";
      return c;
    };
    CHECK(registry.register_contribution(make(
              ContributionKind::Coeffect, "cfg",
              Value::object({{"key", Value::string("app.cfg")}})))
              .accepted);
    CHECK(registry.register_contribution(
              make(ContributionKind::Fiber, "worker", Value::object({})))
              .accepted);
    CHECK(registry.register_contribution(make(
              ContributionKind::Service, "svc",
              Value::object({{"interface", Value::string("svc.v1")}})))
              .accepted);
    CHECK(registry.register_contribution(make(
              ContributionKind::Resource, "prompt-a",
              Value::object({{"category", Value::string("prompts")},
                             {"content", Value::string("hello")}})))
              .accepted);
    CHECK(registry.register_contribution(make(
              ContributionKind::Command, "run",
              Value::object({{"id", Value::string("cmd.run")}})))
              .accepted);
    CHECK(registry.register_contribution(make(
              ContributionKind::Observer, "watcher",
              Value::object({{"event", Value::string("turn.finished")}})))
              .accepted);
    CHECK(registry.list_contributions().size() == 6);

    // Per-kind validation rejects malformed payloads.
    CHECK(!registry.register_contribution(make(
               ContributionKind::Service, "bad-svc", Value::object({})))
               .accepted);
    CHECK(!registry.register_contribution(make(
               ContributionKind::Coeffect, "bad-co", Value::object({})))
               .accepted);
    CHECK(!registry.register_contribution(
               make(ContributionKind::Resource, "bad-res",
                    Value::object({{"category", Value::string("bogus")},
                                   {"content", Value::string("x")}})))
               .accepted);
    CHECK(registry.list_contributions().size() == 6);
  }

  // Contribution depends_on is gated the same way as tool dependencies.
  {
    ToolRegistry registry;
    Contribution needy;
    needy.kind = ContributionKind::Service;
    needy.name = "needy";
    needy.owner_id = "test";
    needy.payload = Value::object(
        {{"interface", Value::string("needy.v1")},
         {"depends_on",
          Value::array({Value::string("prereq")})}});
    auto rejected = registry.register_contribution(needy);
    CHECK(!rejected.accepted);
    CHECK(!registry.contributions()
               .find(ContributionKind::Service, "needy")
               .has_value());
    Contribution prereq;
    prereq.kind = ContributionKind::Service;
    prereq.name = "prereq";
    prereq.owner_id = "test";
    prereq.payload =
        Value::object({{"interface", Value::string("prereq.v1")}});
    CHECK(registry.register_contribution(prereq).accepted);
    CHECK(registry.register_contribution(needy).accepted);
  }

  // Tool registration mirrors into the framework registry as a Service
  // contribution owned by the tool registry.
  {
    ToolRegistry registry;
    CHECK(registry.register_tool(descriptor("mirrored"), fixed("m"))
              .accepted);
    auto mirror = registry.contributions().find(ContributionKind::Service,
                                                "mirrored");
    CHECK(mirror.has_value());
    if (mirror.has_value()) {
      CHECK(mirror->owner_id == "agent-tool-registry");
      const auto* iface = mirror->payload.find("interface");
      CHECK(iface != nullptr);
      if (iface != nullptr) {
        CHECK(iface->as_string() != nullptr &&
              *iface->as_string() == "agent.tool");
      }
    }
  }

  return ztest::finish("test_contributions");
}
