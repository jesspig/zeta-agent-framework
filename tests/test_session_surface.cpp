#include <filesystem>
#include <fstream>
#include <future>

#include "test_support.hpp"
#include "zeta/runtime/json.hpp"
using namespace ztest;
int main() {
  SessionSurface s;
  for (auto text : {"a", "b", "c"})
    CHECK(s.append(Message{Role::User, text}).ok());
  SemanticRecap r;
  r.objective = "目标";
  r.remaining_plan = {"🦊", "next"};
  CHECK(!s.replace(2, 1, {100, r, {}, 40}).ok());
  CHECK(!s.replace(0, 1, {100, r, {""}, 40}).ok());
  CHECK(s.replace(0, 2, {100, r, {"workspace:///a"}, 40}).ok());
  auto before = s.snapshot();
  CHECK(before.entries.size() == 2 &&
        before.lineage.at(0).pre_token_count == 40);
  CHECK(s.project().back().content == "c");
  CHECK_CONTAINS(s.project(1).front().content, "remainingPlan: []");
  CHECK_CONTAINS(s.project().front().content, "objective: 目标");
  CHECK_CONTAINS(s.project().front().content, "[details: workspace:///a]");
  auto bad = r.to_value();
  CHECK(bad.size() == 6);
  bad.erase("deadEnds");
  CHECK(!SemanticRecap::parse(bad).ok());
  bad = r.to_value();
  bad.set("extra", Value::null());
  CHECK(!SemanticRecap::parse(bad).ok());
  bad = r.to_value();
  bad.set("objective", Value::i64(1));
  CHECK(!SemanticRecap::parse(bad).ok());
  CHECK(s.append(Message{Role::User, "d"}).ok());
  CHECK(s.restore(before.to_value()).ok());
  CHECK(s.snapshot() == before);
  {
    Message edit{Role::Assistant, "editing"};
    edit.tool_calls = {{"c1", "edit", R"({"path":"a.ts"})"}};
    Message check{Role::Assistant, "checking"};
    check.tool_calls = {{"c2", "bash", "{}"}};
    SurfaceEntries block{Message{Role::System, "SHIP IT"},
                         edit,
                         Message{Role::Tool, "done", "c1", "edit"},
                         Message{Role::User, "now verify"},
                         check,
                         Message{Role::Tool, "pass", "c2", "bash"}};
    CHECK(group_entries(block).size() == 4);
    CHECK(safe_cut_index(block, 2) == 3);
    CHECK(safe_cut_index(block, 5) == 6);
    CHECK(message_boundary_tail(block, 1).empty());
    CHECK(message_boundary_tail(block, 3) ==
          SurfaceEntries(block.begin() + 3, block.end()));
    auto recap = classify_recap(block, {"workspace:///a"});
    CHECK(recap.objective == "SHIP IT");
    CHECK(recap.established_facts.size() == 5);
    CHECK(recap.established_facts.at(1).kind ==
          EstablishedFact::Kind::Observation);
    CHECK(recap.established_facts.at(2).kind ==
          EstablishedFact::Kind::Unverified);
    CHECK(recap.applied_changes.at(0).file == "a.ts" &&
          recap.applied_changes.at(0).verified);
    CHECK(recap.verification.at(0).result == "pass");
    CHECK(recap.remaining_plan.at(0) == "retrieve workspace:///a when needed");
    std::get<Message>(block.back()).is_error = true;
    CHECK(classify_recap(block, {}).dead_ends.at(0) == "pass");
    block.emplace_back(Message{Role::User, "summarize"});
    CHECK(message_boundary_tail(block, 3) ==
          SurfaceEntries(block.begin() + 4, block.end()));
    CHECK(message_boundary_tail(block, 0).empty());
    CHECK(message_boundary_tail(block, 7) == block);
  }
  {
    auto store = create_memory_workspace_store();
    Offloader a(store), b(store);
    auto block = Value::array({Value::string("中"), Value::string("second")});
    auto one = a.offload(block, "a:b"), two = b.offload(block, "a:b");
    CHECK(one.ok() && two.ok() && one.value != two.value);
    CHECK(one.value->starts_with("workspace:///a_b-"));
    CHECK(a.retrieve(*one.value).value.value().value() == block);
    CHECK(b.retrieve(*one.value, 7).value.value()->size() == 1);
    CHECK(!b.retrieve("file:///x").ok());
    CHECK(!b.retrieve("workspace:///missing").value.value());
    Offloader bounded(store, 1);
    auto uri = bounded.offload(block);
    CHECK(store->get(*uri.value).value.value()->size() == 0);
    namespace fs = std::filesystem;
    auto dir = fs::current_path() / ("workspace-fixture-" +
                                     one.value->substr(one.value->size() - 16));
    auto file = create_file_workspace_store(dir);
    CHECK(file.ok());
    CHECK((*file.value)->put("workspace:///a:b", block).ok());
    auto path = dir / "a_b-36032fa1bb9b298536aa4a15.json";
    CHECK(fs::exists(path));
    auto reopened = create_file_workspace_store(dir);
    CHECK((*reopened.value)->get("workspace:///a:b").value.value().value() ==
          block);
    CHECK(!(*reopened.value)->get("missing").value.value());
    std::ofstream(path) << "{}";
    CHECK(!(*file.value)->get("workspace:///a:b").ok());
    fs::remove(path);
    fs::remove(dir);
  }
  {
    CHECK(resolve_compaction_budget(100).value->compaction_threshold == 75);
    CHECK(resolve_compaction_budget(100, {}, 80).value->compaction_threshold ==
          20);
    CHECK(resolve_compaction_budget(100, {}, {}, CompactionMode::SAC)
              .value->compaction_threshold == 1);
    CHECK(!resolve_compaction_budget(50, 50).ok());
    BudgetTracker tracker({100, 70, 90});
    CHECK(tracker.observe(50).value == BudgetDecision::Ok);
    CHECK(tracker.observe(70).value == BudgetDecision::Compact);
    CHECK(tracker.observe(100).value == BudgetDecision::Compact);
    CHECK(tracker.observe(101).value == BudgetDecision::Exceeded);
    CHECK(tracker.observe(60).value == BudgetDecision::Ok);
    CHECK(tracker.peak() == 101 && tracker.decision() == BudgetDecision::Ok);
    CHECK(!tracker.observe(-1).ok());
  }
  {
    SessionSurface surface;
    surface.append({Role::System, "objective"});
    surface.append({Role::User, "question"});
    surface.append({Role::Assistant, "answer"});
    auto initial = surface.snapshot();
    CompactionOptions options;
    options.budget = {50, 20};
    options.workspace = create_memory_workspace_store();
    int writes = 0, persisted = 0;
    double tokens = 51;
    options.count_tokens = [&](auto&) { return tokens; };
    std::vector<CompactionEvent> events;
    options.emit = [&](auto& e) { events.push_back(e); };
    options.persist = [&](auto&) {
      ++persisted;
      return AgentStatus::success();
    };
    options.build_recap = [&](auto& block, auto& uris) {
      ++writes;
      return classify_recap(block, uris);
    };
    auto run = [&](CancellationToken t = {}) {
      return CompactionListener(options).on_agent_end(surface, t);
    };
    CHECK(run().error.code == "OVERFLOW_UNRECOVERABLE");
    CHECK(writes == 1 && persisted == 0 && surface.snapshot() == initial);
    CHECK(events.size() == 2 && events.back().type == "compaction_failed");
    CancellationToken cancelled;
    cancelled.cancel();
    CHECK(run(cancelled).ok());
    CHECK(events.back().type == "compaction_interrupted" && writes == 1);
    tokens = 10;
    CHECK(run().ok());
    CHECK(persisted == 1 && surface.snapshot() == initial);
    tokens = 30;
    CHECK(run().ok());
    CHECK(persisted == 2 && events.back().type == "compaction_completed");
    CHECK(events.back().usage.total_tokens == 60 &&
          events.back().usage.peak_tokens == 30 &&
          events.back().usage.compaction_count == 1);
    auto uri = surface.snapshot().lineage.at(0).uris.at(0);
    CHECK(Offloader(options.workspace).retrieve(uri).value.value()->size() ==
          2);
    auto saved = surface.snapshot();
    options.persist = [](auto&) {
      return AgentStatus::failure("IO", "disk full");
    };
    CHECK(run().error.code == "IO");
    CHECK(surface.snapshot() == saved);
  }
  {
    SessionOptions opts;
    opts.compaction.emplace();
    auto& policy = *opts.compaction;
    policy.budget = {100, 20};
    policy.count_tokens = [](auto&) { return 30; };
    int persisted = 0;
    policy.persist = [&](auto&) {
      ++persisted;
      return AgentStatus::success();
    };
    auto model = std::make_shared<EchoModel>();
    auto session = Session::create("live", opts, {model, nullptr, nullptr});
    auto& live = **session.value;
    CHECK(live.submit_prompt("call:edit:x").ok());
    CHECK(live.run_until_idle({}).ok());
    auto state = live.surface_snapshot();
    CHECK(state.lineage.size() == 1 && persisted == 1);
    CHECK(state.lineage.front().recap.dead_ends.size() == 1);
    CHECK(!state.lineage.front().recap.applied_changes.front().verified);
    CHECK(live.stats().dropped_messages == 3);
    auto snap = live.snapshot();
    CHECK(snap.ok());
    auto restored =
        Session::restore(*snap.value, opts, {model, nullptr, nullptr});
    CHECK(restored.ok());
    CHECK((*restored.value)->surface_snapshot() == state);
    CHECK((*restored.value)->submit_prompt("next").ok());
    CHECK((*restored.value)->run_until_idle({}).ok());
    CHECK_CONTAINS(model->seen.back().front().content, "workspace:///");
    CHECK(persisted == 2);
    auto store = SessionStore::open("");
    CHECK((*store.value)->save(live).ok());
    auto loaded = (*store.value)->load("live", opts, {model, nullptr, nullptr});
    CHECK((*loaded.value)->surface_snapshot() == state);
    policy.persist = [](auto&) {
      return AgentStatus::failure("IO", "disk full");
    };
    auto fail = Session::create("rollback", opts, {model, nullptr, nullptr});
    (*fail.value)->submit_prompt("keep");
    CHECK((*fail.value)->run_until_idle({}).error.code == "IO");
    CHECK((*fail.value)->history().size() == 2 &&
          (*fail.value)->surface_snapshot().lineage.empty());
  }
  {
    struct Gate final : WorkspaceStore {
      std::promise<void> entered, release;
      AgentStatus put(const std::string&, const Value&) override {
        entered.set_value();
        release.get_future().wait();
        return AgentStatus::success();
      }
      WorkspaceRead get(const std::string&) const override {
        return WorkspaceRead::success(std::nullopt);
      }
    };
    for (int start : {0, 2}) {
      SessionSurface surface;
      for (auto x : {"A", "B", "C"}) surface.append({Role::User, x});
      CompactionOptions o;
      o.budget = {1000, 20};
      auto gate = std::make_shared<Gate>();
      o.workspace = gate;
      o.count_tokens = [](auto&) { return 50; };
      auto pending = std::async(std::launch::async, [&] {
        return CompactionListener(o).on_agent_end(surface, {});
      });
      gate->entered.get_future().wait();
      CHECK(surface
                .replace(start, start + 1, {20, {}, {"workspace:///other"}, 50})
                .ok());
      gate->release.set_value();
      auto result = pending.get();
      CHECK(result.ok());
      CHECK(*result.value == (start == 0 ? 0 : 2));
      CHECK(surface.snapshot().lineage.front().uris.front() ==
            "workspace:///other");
    }
  }
  {
    SessionSurface surface;
    surface.append({Role::User, "A"});
    auto before = surface.snapshot();
    CompactionOptions o;
    o.budget = {100, 20};
    o.workspace = nullptr;
    o.count_tokens = [](auto&) { return 30; };
    CHECK(!CompactionListener(o).on_agent_end(surface, {}).ok());
    CHECK(surface.snapshot() == before);
    o.workspace = create_memory_workspace_store();
    CancellationToken token;
    o.emit = [&](auto& e) {
      if (e.type == "compaction_started") token.cancel();
    };
    CHECK(CompactionListener(o).on_agent_end(surface, token).error.code ==
          "COMPACTION_INTERRUPTED");
    CHECK(surface.snapshot() == before);
    o.emit = {};
    int calls = 0;
    o.count_tokens = [&](auto&) { return ++calls == 1 ? 150 : 10; };
    CHECK(CompactionListener(o).on_agent_end(surface, {}).ok());
    CHECK(calls == 3 && surface.snapshot().lineage.size() == 1);
  }
  {
    SessionOptions opts;
    opts.compression.keep_recent = 0;
    opts.compression.summarizer = [](auto&) -> std::string {
      throw std::runtime_error("failed");
    };
    auto model = std::make_shared<EchoModel>();
    auto session = Session::create("legacy", opts, {model, nullptr, nullptr});
    auto& live = **session.value;
    live.submit_prompt("old");
    CHECK(live.run_until_idle({}).ok());
    CHECK(live.compress_now() == 0 && live.history().size() == 2);
    auto doc = zeta::framework::document_from_json(*live.snapshot().value);
    doc.document->erase("surface");
    auto restored = Session::restore(*doc.document->to_json().text, opts,
                                     {model, nullptr, nullptr});
    CHECK(restored.ok() && (*restored.value)->history() == live.history());
  }
  {
    auto clipped = bound_output_bytes(Value::string("中abc"), 2);
    CHECK(clipped.value == Value::string("\"中"));
    SessionSurface structured;
    auto record = zeta::runtime::parse_json(
        R"({"role":"assistant","content":[{"text":"hi"}]})");
    CHECK(structured.append_value(*record.value).ok());
    CHECK(!structured.append_value(Value::object({})).ok());
    CHECK(!structured
               .append_value(Value::object({{"role", Value::string("decision")},
                                            {"content", Value::string("bad")}}))
               .ok());
    CHECK(structured.project().front().content == R"([{"text":"hi"}])");
    auto saved = structured.snapshot().to_value();
    CHECK(*saved.find("entries")->as_array()->front().find("message") ==
          *record.value);
    CHECK(structured.restore(saved).ok());
  }
  return finish("test_session_surface");
}
