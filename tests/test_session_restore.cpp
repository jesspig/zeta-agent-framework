// AC-02 (restore half): snapshot/restore, interrupted continuation, and
// persistence through the upstream document store.
#include <filesystem>

#include "test_support.hpp"

using namespace ztest;

namespace {
// Delegates to EchoModel but cancels the run token after N turns, so a
// run stops between prompts exactly like an interrupted process would.
class CancelAfterModel final : public IModel {
 public:
  explicit CancelAfterModel(int budget) : budget_(budget) {}
  ModelResult next_turn(const ModelContext& context,
                        const CancellationToken& token) override {
    ModelResult result = inner_.next_turn(context, CancellationToken{});
    if (++calls_ >= budget_) token.cancel();
    return result;
  }

 private:
  EchoModel inner_;
  int budget_;
  int calls_ = 0;
};

SessionDeps echo_deps(std::shared_ptr<EchoModel> model) {
  return SessionDeps{model, nullptr, nullptr};
}
}  // namespace

int main() {
  CancellationToken token;

  // Snapshot round trip: history matches and the restored session keeps
  // answering from the restored context.
  {
    auto model = std::make_shared<EchoModel>();
    auto session = Session::create("r1", SessionOptions{}, echo_deps(model));
    CHECK(session.ok());
    CHECK((*session.value)->submit_prompt("alpha").ok());
    CHECK((*session.value)->submit_prompt("beta").ok());
    CHECK((*session.value)->run_until_idle(token).status ==
          RunStatus::Finished);
    auto snap = (*session.value)->snapshot();
    CHECK(snap.ok());

    auto model2 = std::make_shared<EchoModel>();
    auto restored = Session::restore(snap.value.value_or(""), SessionOptions{},
                                     echo_deps(model2));
    CHECK(restored.ok());
    if (!restored.ok()) return ztest::finish("test_session_restore");
    CHECK((*restored.value)->history() == (*session.value)->history());
    CHECK((*restored.value)->stats().turns ==
          (*session.value)->stats().turns);
    CHECK((*restored.value)->submit_prompt("gamma").ok());
    CHECK((*restored.value)->run_until_idle(token).status ==
          RunStatus::Finished);
    CHECK(history_contains((*restored.value)->history(), Role::Assistant,
                           "echo:gamma"));
    CHECK(model2->seen.size() == 1);
    if (model2->seen.size() == 1) {
      CHECK(history_contains(model2->seen[0], Role::User, "alpha"));
      CHECK(history_contains(model2->seen[0], Role::Assistant, "echo:beta"));
    }
  }

  // Pending inbox entries survive a snapshot taken before any run.
  {
    auto model = std::make_shared<EchoModel>();
    auto session = Session::create("r2", SessionOptions{}, echo_deps(model));
    CHECK(session.ok());
    CHECK((*session.value)->submit_prompt("p1").ok());
    CHECK((*session.value)->submit_prompt("p2").ok());
    auto snap = (*session.value)->snapshot();
    CHECK(snap.ok());
    auto model2 = std::make_shared<EchoModel>();
    auto restored = Session::restore(snap.value.value_or(""), SessionOptions{},
                                     echo_deps(model2));
    CHECK(restored.ok());
    if (!restored.ok()) return ztest::finish("test_session_restore");
    CHECK((*restored.value)->pending_count() == 2);
    CHECK((*restored.value)->run_until_idle(token).status ==
          RunStatus::Finished);
    CHECK(history_contains((*restored.value)->history(), Role::Assistant,
                           "echo:p1"));
    CHECK(history_contains((*restored.value)->history(), Role::Assistant,
                           "echo:p2"));
  }

  // Interrupted run, snapshot, restore, continue: final transcript is
  // identical to an uninterrupted reference session.
  {
    auto ref_model = std::make_shared<EchoModel>();
    auto reference = Session::create("ref", SessionOptions{},
                                     echo_deps(ref_model));
    CHECK(reference.ok());
    CHECK((*reference.value)->submit_prompt("a").ok());
    CHECK((*reference.value)->submit_prompt("b").ok());
    CHECK((*reference.value)->run_until_idle(token).status ==
          RunStatus::Finished);

    auto cancelling = std::make_shared<CancelAfterModel>(1);
    auto session = Session::create(
        "ref", SessionOptions{},
        SessionDeps{cancelling, nullptr, nullptr});
    CHECK(session.ok());
    CHECK((*session.value)->submit_prompt("a").ok());
    CHECK((*session.value)->submit_prompt("b").ok());
    CancellationToken cut_token;
    RunResult cut = (*session.value)->run_until_idle(cut_token);
    CHECK(cut.status == RunStatus::Cancelled);
    auto snap = (*session.value)->snapshot();
    CHECK(snap.ok());

    auto model2 = std::make_shared<EchoModel>();
    auto restored = Session::restore(snap.value.value_or(""), SessionOptions{},
                                     echo_deps(model2));
    CHECK(restored.ok());
    if (!restored.ok()) return ztest::finish("test_session_restore");
    CHECK((*restored.value)->run_until_idle(token).status ==
          RunStatus::Finished);
    CHECK((*restored.value)->history() == (*reference.value)->history());
  }

  // Corrupt snapshots reject cleanly: no session, E-AGENT-01.
  {
    auto model = std::make_shared<EchoModel>();
    auto bad_text = Session::restore("this is not json", SessionOptions{},
                                     echo_deps(model));
    CHECK(!bad_text.ok());
    CHECK(bad_text.error.code == kAgentStateError);
    CHECK(!bad_text.value.has_value());

    auto session = Session::create("r3", SessionOptions{}, echo_deps(model));
    CHECK(session.ok());
    CHECK((*session.value)->submit_prompt("x").ok());
    auto snap = (*session.value)->snapshot();
    CHECK(snap.ok());
    std::string tampered = snap.value.value_or("");
    const std::string needle = "agent-session";
    const auto at = tampered.find(needle);
    CHECK(at != std::string::npos);
    if (at != std::string::npos) tampered.replace(at, needle.size(), "other");
    auto bad_contract = Session::restore(tampered, SessionOptions{},
                                         echo_deps(model));
    CHECK(!bad_contract.ok());
    CHECK(bad_contract.error.code == kAgentStateError);

    std::string truncated = snap.value.value_or("").substr(0, 12);
    auto bad_body = Session::restore(truncated, SessionOptions{},
                                     echo_deps(model));
    CHECK(!bad_body.ok());
    CHECK(bad_body.error.code == kAgentStateError);
  }

  // Store round trip through the in-memory framework store.
  {
    auto store = SessionStore::open("");
    CHECK(store.ok());
    if (!store.ok()) return ztest::finish("test_session_restore");
    auto model = std::make_shared<EchoModel>();
    auto session = Session::create("stored", SessionOptions{},
                                   echo_deps(model));
    CHECK(session.ok());
    CHECK((*session.value)->submit_prompt("persisted").ok());
    CHECK((*session.value)->run_until_idle(token).status ==
          RunStatus::Finished);
    CHECK((*store.value)->save(**session.value).ok());

    auto model2 = std::make_shared<EchoModel>();
    auto loaded = (*store.value)->load("stored", SessionOptions{},
                                       echo_deps(model2));
    CHECK(loaded.ok());
    if (loaded.ok()) {
      CHECK((*loaded.value)->history() == (*session.value)->history());
    }
    auto missing = (*store.value)->load("absent", SessionOptions{},
                                        echo_deps(model2));
    CHECK(!missing.ok());
    CHECK(missing.error.code == kAgentStateError);
  }

  // Store round trip through a SQLite file across store instances.
  {
    namespace fs = std::filesystem;
    const fs::path path =
        fs::temp_directory_path() / "zeta-agent-framework-session-store.sqlite";
    std::error_code ec;
    fs::remove(path, ec);
    std::vector<Message> expected;
    {
      auto store = SessionStore::open(path.string());
      CHECK(store.ok());
      if (!store.ok()) return ztest::finish("test_session_restore");
      auto model = std::make_shared<EchoModel>();
      auto session = Session::create("file-session", SessionOptions{},
                                     echo_deps(model));
      CHECK(session.ok());
      CHECK((*session.value)->submit_prompt("on-disk").ok());
      CHECK((*session.value)->run_until_idle(token).status ==
            RunStatus::Finished);
      expected = (*session.value)->history();
      CHECK((*store.value)->save(**session.value).ok());
    }
    {
      auto reopened = SessionStore::open(path.string());
      CHECK(reopened.ok());
      if (!reopened.ok()) return ztest::finish("test_session_restore");
      auto model = std::make_shared<EchoModel>();
      auto loaded = (*reopened.value)->load("file-session", SessionOptions{},
                                            echo_deps(model));
      CHECK(loaded.ok());
      if (loaded.ok()) {
        CHECK((*loaded.value)->history() == expected);
      }
    }
    fs::remove(path, ec);
  }

  return ztest::finish("test_session_restore");
}