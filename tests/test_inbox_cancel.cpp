// FR-01: inbox order and backpressure, cancellation checkpoints, close.
#include "test_support.hpp"

using namespace ztest;

namespace {
// Cancels the token during its first turn, then answers normally.
class CancellingModel final : public IModel {
 public:
  int calls = 0;
  ModelResult next_turn(const ModelContext& context,
                        const CancellationToken& token) override {
    ++calls;
    if (calls == 1) token.cancel();
    return inner_.next_turn(context, CancellationToken{});
  }

 private:
  EchoModel inner_;
};
}  // namespace

int main() {
  // Inbox FIFO and capacity at the queue seam.
  {
    Inbox inbox(2);
    CHECK(inbox.capacity() == 2);
    InboundMessage a;
    a.text = "a";
    InboundMessage b;
    b.text = "b";
    InboundMessage c;
    c.text = "c";
    CHECK(inbox.try_push(a));
    CHECK(inbox.try_push(b));
    CHECK(!inbox.try_push(c));
    CHECK(inbox.size() == 2);
    auto first = inbox.try_pop();
    auto second = inbox.try_pop();
    CHECK(first.has_value() && first->text == "a");
    CHECK(second.has_value() && second->text == "b");
    CHECK(!inbox.try_pop().has_value());
    CHECK(inbox.try_push(c));
  }

  CancellationToken token;

  // Session inbox backpressure: a full inbox rejects, draining frees room.
  {
    auto model = std::make_shared<EchoModel>();
    SessionOptions options;
    options.inbox_capacity = 1;
    auto session = Session::create(
        "b1", options, SessionDeps{model, nullptr, nullptr});
    CHECK(session.ok());
    CHECK((*session.value)->submit_prompt("a").ok());
    AgentStatus rejected = (*session.value)->submit_prompt("b");
    CHECK(!rejected.ok());
    CHECK(rejected.error.code == kAgentBackpressureError);
    RunResult run = (*session.value)->run_until_idle(token);
    CHECK(run.status == RunStatus::Finished);
    CHECK((*session.value)->submit_prompt("b").ok());
    CHECK((*session.value)->run_until_idle(token).status ==
          RunStatus::Finished);
    CHECK(history_contains((*session.value)->history(), Role::Assistant,
                           "echo:b"));
  }

  // A token cancelled before the run stops before any model call and the
  // queued prompt survives for a later run.
  {
    auto model = std::make_shared<EchoModel>();
    auto session = Session::create(
        "c1", SessionOptions{}, SessionDeps{model, nullptr, nullptr});
    CHECK(session.ok());
    CHECK((*session.value)->submit_prompt("later").ok());
    CancellationToken cancelled;
    cancelled.cancel();
    RunResult run = (*session.value)->run_until_idle(cancelled);
    CHECK(run.status == RunStatus::Cancelled);
    CHECK(model->calls == 0);
    CHECK((*session.value)->pending_count() == 1);
    RunResult retry = (*session.value)->run_until_idle(token);
    CHECK(retry.status == RunStatus::Finished);
    CHECK(history_contains((*session.value)->history(), Role::Assistant,
                           "echo:later"));
  }

  // Cancellation raised inside a model turn still lands the transcript
  // entries produced so far and stops the run as cancelled.
  {
    auto model = std::make_shared<CancellingModel>();
    auto session = Session::create(
        "c2", SessionOptions{}, SessionDeps{model, nullptr, nullptr});
    CHECK(session.ok());
    CHECK((*session.value)->submit_prompt("partial").ok());
    CancellationToken mine;
    RunResult run = (*session.value)->run_until_idle(mine);
    CHECK(run.status == RunStatus::Cancelled);
    auto history = (*session.value)->history();
    CHECK(history_contains(history, Role::User, "partial"));
    CHECK(history_contains(history, Role::Assistant, "echo:partial"));
  }

  // Close is idempotent and rejects further input and runs.
  {
    auto model = std::make_shared<EchoModel>();
    auto session = Session::create(
        "x1", SessionOptions{}, SessionDeps{model, nullptr, nullptr});
    CHECK(session.ok());
    CHECK((*session.value)->close().ok());
    CHECK((*session.value)->closed());
    CHECK((*session.value)->close().ok());
    AgentStatus after = (*session.value)->submit_prompt("nope");
    CHECK(!after.ok());
    CHECK(after.error.code == kAgentStateError);
    RunResult run = (*session.value)->run_until_idle(token);
    CHECK(run.status == RunStatus::Failed);
    CHECK(run.error.code == kAgentStateError);
    CHECK(model->calls == 0);
  }

  // Creation rejects an empty id and a missing model.
  {
    auto no_model = Session::create(
        "bad", SessionOptions{}, SessionDeps{nullptr, nullptr, nullptr});
    CHECK(!no_model.ok());
    CHECK(no_model.error.code == kAgentStateError);
    auto model = std::make_shared<EchoModel>();
    auto no_id = Session::create(
        "", SessionOptions{}, SessionDeps{model, nullptr, nullptr});
    CHECK(!no_id.ok());
    CHECK(no_id.error.code == kAgentStateError);
  }


  // A model failure propagates as a structured run failure.
  {
    struct FailingModel final : IModel {
      ModelResult next_turn(const ModelContext&,
                            const CancellationToken&) override {
        return ModelResult::failure("E-MODEL-1", "provider down");
      }
    };
    auto model = std::make_shared<FailingModel>();
    auto session = Session::create(
        "f1", SessionOptions{}, SessionDeps{model, nullptr, nullptr});
    CHECK(session.ok());
    std::vector<AgentEvent> events;
    CHECK((*session.value)->subscribe(
              [&events](const AgentEvent& e) { events.push_back(e); }) != 0);
    CHECK((*session.value)->submit_prompt("x").ok());
    RunResult run = (*session.value)->run_until_idle(token);
    CHECK(run.status == RunStatus::Failed);
    CHECK(run.error.code == "E-MODEL-1");
    bool saw_failed = false;
    for (const auto& e : events) {
      if (e.kind == EventKind::RunFailed) saw_failed = true;
    }
    CHECK(saw_failed);
  }

  return ztest::finish("test_inbox_cancel");
}