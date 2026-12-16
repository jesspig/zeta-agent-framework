#pragma once

// Agent session surface (IF-01): bounded inbox, sequential main loop,
// decision reflux, event subscription, session creation, restore and
// context compression. The model and the tools are injected; policy
// numbers (inbox capacity, turn budget, compression thresholds) are
// application-owned and arrive through SessionOptions (OQ-01).
//
// All expected failures are structured AgentError values. Codes:
// E-AGENT-01 illegal session state or unrestorable snapshot,
// E-AGENT-02 inbox full (backpressure) , E-AGENT-03 cancelled.

#include <atomic>
#include <cstddef>
#include <cstdint>
#include <deque>
#include <functional>
#include <map>
#include <memory>
#include <mutex>
#include <optional>
#include <string>
#include <vector>

#include "zeta/agent_framework/cancellation.hpp"
#include "zeta/agent_framework/errors.hpp"
#include "zeta/agent_framework/compaction.hpp"
#include "zeta/agent_framework/tool_pipeline.hpp"
#include "zeta/framework/store.hpp"

namespace zeta::agent_framework {

inline constexpr const char* kSessionContract = "agent-session";
inline constexpr std::int32_t kSessionSchemaVersion = 1;

// A decision refluxed into the loop: either the answer to an approval
// request, or a standalone decision submitted through the inbox.
struct Decision {
  enum class Kind { Approved, Rejected, Modified };
  Kind kind = Kind::Approved;
  // Replacement arguments for Kind::Modified; must be an object and is
  // re-validated by the pipeline before execution.
  Value modified_arguments = Value::object({});
  std::string reason;
  static Decision approve() { return Decision{}; }
  static Decision reject(std::string reason) {
    Decision d;
    d.kind = Kind::Rejected;
    d.reason = std::move(reason);
    return d;
  }
  static Decision modify(Value arguments, std::string reason = "") {
    Decision d;
    d.kind = Kind::Modified;
    d.modified_arguments = std::move(arguments);
    d.reason = std::move(reason);
    return d;
  }
};

const char* decision_kind_name(Decision::Kind kind);
std::optional<Decision::Kind> decision_kind_from_name(const std::string& name);

// Asked before a tool whose descriptor requires approval executes.
using DecisionFn =
    std::function<Decision(const ToolCallRequest&, const ToolDescriptor&)>;

struct InboundMessage {
  enum class Kind { Prompt, Decision };
  Kind kind = Kind::Prompt;
  std::string text;
  bool pinned = false;
  Decision decision;
};

// Bounded FIFO queue. try_push is the backpressure signal: it returns
// false instead of blocking when the queue is at capacity. Capacity
// zero means unbounded.
class Inbox {
 public:
  explicit Inbox(std::size_t capacity) : capacity_(capacity) {}
  bool try_push(InboundMessage message);
  std::optional<InboundMessage> try_pop();
  // FIFO copy of the queued items, for snapshot serialization.
  std::vector<InboundMessage> snapshot_items() const;
  std::size_t size() const;
  std::size_t capacity() const { return capacity_; }
  bool empty() const { return size() == 0; }

 private:
  std::size_t capacity_;
  mutable std::mutex mu_;
  std::deque<InboundMessage> queue_;
};

struct ModelTurn {
  std::string text;
  std::vector<ToolCallRequest> tool_calls;
  // True when the model considers this exchange complete and no further
  // turn is needed for the current prompt.
  bool finished = true;
};

struct ModelContext {
  std::vector<Message> messages;
  // Cumulative assistant text snapshots, valid during next_turn only.
  std::function<void(std::string)> on_partial{};
};

struct ModelResult {
  std::optional<ModelTurn> turn;
  AgentError error;
  bool ok() const { return turn.has_value() && error.ok(); }
  explicit operator bool() const { return ok(); }
  static ModelResult success(ModelTurn turn) {
    ModelResult r;
    r.turn = std::move(turn);
    return r;
  }
  static ModelResult failure(std::string code, std::string message) {
    ModelResult r;
    r.error = AgentError{std::move(code), std::move(message)};
    return r;
  }
};

// Injected model boundary. Implementations must check the token at
// their own long waits (DR-02).
class IModel {
 public:
  virtual ~IModel() = default;
  virtual ModelResult next_turn(const ModelContext& context,
                                const CancellationToken& token) = 0;
};

enum class EventKind {
  TurnStarted,
  AssistantText,
  ToolCallRequested,
  ToolValidationFailed,
  ToolExecutionFailed,
  ToolResultNormalized,
  DecisionRecorded,
  CompressionApplied,
  RunFinished,
  RunCancelled,
  RunFailed,
};

const char* event_kind_name(EventKind kind);

struct AgentEvent {
  EventKind kind = EventKind::TurnStarted;
  std::string session_id;
  std::string text;
  std::string tool_name;
  std::string tool_call_id;
  // Turn number for TurnStarted, dropped message count for
  // CompressionApplied, zero otherwise.
  std::size_t count = 0;
};

using EventHandler = std::function<void(const AgentEvent&)>;
using SubscriptionId = std::uint64_t;

// Compresses dropped messages into one summary entry. An empty return
// inserts no summary entry. When unset, a deterministic default
// summary (sizes and leading text of each dropped entry) is used.
using Summarizer =
    std::function<std::string(const std::vector<Message>& dropped)>;

struct CompressionPolicy {
  std::size_t max_messages = 0;  // zero disables this trigger
  std::size_t max_chars = 0;     // zero disables this trigger
  std::size_t keep_recent = 2;   // newest entries always kept verbatim
  Summarizer summarizer;
};

struct SessionOptions {
  std::size_t inbox_capacity = 64;
  std::size_t max_turns = 32;  // per prompt, tool rounds included
  CompressionPolicy compression;
  // When configured, compact once at run completion instead of per turn.
  std::optional<CompactionOptions> compaction;
};

namespace runtime {
struct Event;
class DecisionWaterfall;
}

struct SessionDeps {
  std::shared_ptr<IModel> model;
  std::shared_ptr<ToolRegistry> tools;  // null creates an empty registry
  DecisionFn decision;                  // may be empty (fail-closed)
  BatchContext batch{};
  std::function<void(const runtime::Event&)> on_event{};
  std::shared_ptr<runtime::DecisionWaterfall> waterfall{};
};

struct SessionStats {
  std::size_t turns = 0;
  std::size_t compressions = 0;
  std::size_t dropped_messages = 0;
};

enum class RunStatus { Finished, Idle, Cancelled, Failed };

struct RunResult {
  RunStatus status = RunStatus::Idle;
  AgentError error;
  std::size_t turns = 0;
  bool ok() const {
    return status == RunStatus::Finished || status == RunStatus::Idle;
  }
  explicit operator bool() const { return ok(); }
};

class SessionStore;

class Session {
 public:
  Session(const Session&) = delete;
  Session& operator=(const Session&) = delete;
  ~Session() = default;

  // Creates an active session. Empty id or missing model rejects with
  // E-AGENT-01.
  static AgentResult<std::unique_ptr<Session>> create(std::string id,
                                                      SessionOptions options,
                                                      SessionDeps deps);

  // Restores history and pending inbox entries from a snapshot taken by
  // snapshot(). Malformed or mistyped snapshots reject with E-AGENT-01
  // and produce no session. Strategy values come from options again;
  // they are application-owned, not snapshot-owned.
  static AgentResult<std::unique_ptr<Session>> restore(
      const std::string& snapshot_json, SessionOptions options,
      SessionDeps deps);

  const std::string& id() const { return id_; }
  bool closed() const { return closed_.load(std::memory_order_relaxed); }

  // Enqueues a prompt. Full inbox rejects with E-AGENT-02 (the caller
  // applies backpressure); a closed session rejects with E-AGENT-01.
  AgentStatus submit_prompt(std::string text, bool pinned = false);
  // Enqueues a standalone decision; the loop records it in the
  // transcript and the model sees it on its next turn.
  AgentStatus submit_decision(Decision decision);

  // Drives the loop until the inbox drains: prompts in FIFO order, each
  // followed by model turns (tool rounds included) until the model
  // reports finished. Cancellation is checked before every inbox item,
  // every model turn, every approval and every tool execution.
  RunResult run_until_idle(const CancellationToken& token);

  // Forces one compression round under the keep-recent rule,
  // regardless of the trigger thresholds; returns dropped entry count.
  std::size_t compress_now();

  std::vector<Message> history() const;
  std::size_t pending_count() const;
  SessionStats stats() const { std::lock_guard lock(mu_); return stats_; }
  SessionSnapshot surface_snapshot() const { return surface_.snapshot(); }

  // Serializes the full restorable state (history, pending inbox,
  // counters) as a framework document envelope in JSON text form.
  AgentResult<std::string> snapshot() const;

  // Idempotent. Pending input stays queued but no new input is taken
  // and further runs fail with E-AGENT-01.
  AgentStatus close();

  SubscriptionId subscribe(EventHandler handler);
  bool unsubscribe(SubscriptionId id);

  const SessionOptions& options() const { return options_; }

 private:
  friend class SessionStore;
  Session(std::string id, SessionOptions options, SessionDeps deps);
  framework::Value snapshot_body() const;
  static AgentResult<std::unique_ptr<Session>> restore_from_body(
      const framework::Value& body, SessionOptions options, SessionDeps deps);

  void emit(AgentEvent event) const;
  void record_decision(const Decision& decision, const std::string& call_id);
  struct Bridge;
  std::atomic_flag running_ = ATOMIC_FLAG_INIT;
  bool compress_if_needed();
  std::size_t compress_round(bool force);

  std::string id_;
  SessionOptions options_;
  SessionDeps deps_;
  Inbox inbox_;
  std::atomic<bool> closed_{false};

  mutable std::mutex mu_;
  SessionSurface surface_;
  SessionStats stats_;
  mutable std::mutex subs_mu_;
  std::map<SubscriptionId, EventHandler> subscribers_;
  std::atomic<SubscriptionId> next_subscription_{1};
};

// Persists sessions through the upstream framework document store, so
// an interrupted process resumes from the same stored documents.
class SessionStore {
 public:
  explicit SessionStore(std::unique_ptr<framework::IStore> store);
  // Empty path: in-memory store. ":memory:": SQLite in-memory. Any
  // other value: SQLite database file at that path.
  static AgentResult<std::unique_ptr<SessionStore>> open(std::string path);

  AgentStatus save(const Session& session);
  AgentResult<std::unique_ptr<Session>> load(const std::string& id,
                                             SessionOptions options,
                                             SessionDeps deps);
  framework::IStore& store() { return *store_; }

 private:
  std::unique_ptr<framework::IStore> store_;
};

}  // namespace zeta::agent_framework