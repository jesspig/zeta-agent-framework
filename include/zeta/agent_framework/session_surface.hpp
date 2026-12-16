#pragma once
#include <mutex>
#include <variant>

#include "zeta/agent_framework/errors.hpp"
#include "zeta/framework/objects.hpp"
namespace zeta::agent_framework {
using framework::Value;
struct SurfaceCall {
  std::string id, name, arguments;
  bool operator==(const SurfaceCall&) const = default;
};
enum class Role { User, Assistant, Tool, System, Decision };

const char* role_name(Role role);
std::optional<Role> role_from_name(const std::string& name);

// One transcript entry. Tool messages carry the originating call id and
// tool name. The legacy keep-recent policy retains pinned and summary entries.
struct Message {
  Role role = Role::User;
  std::string content;
  std::string tool_call_id;
  std::string tool_name;
  bool pinned = false;
  bool summary = false;

  std::vector<SurfaceCall> tool_calls;
  bool is_error = false;
  // Preserve non-text content while providing a text view for legacy models.
  std::optional<Value> structured_content;
  bool operator==(const Message&) const = default;
};
struct EstablishedFact {
  std::string text;
  enum class Kind { Observation, Unverified } kind = Kind::Unverified;
  bool operator==(const EstablishedFact&) const = default;
};
struct AppliedChange {
  std::string file, what;
  bool verified = false;
  bool operator==(const AppliedChange&) const = default;
};
struct Verification {
  std::string check, result;
  bool operator==(const Verification&) const = default;
};
using Uris = std::vector<std::string>;
struct SemanticRecap {
  std::string objective;
  std::vector<EstablishedFact> established_facts;
  std::vector<AppliedChange> applied_changes;
  std::vector<Verification> verification;
  std::vector<std::string> dead_ends, remaining_plan;
  Value to_value() const;
  static AgentResult<SemanticRecap> parse(const Value&);
  bool operator==(const SemanticRecap&) const = default;
};
struct RecapEntry {
  SemanticRecap recap;
  Uris uris;
  bool operator==(const RecapEntry&) const = default;
};
using SurfaceEntry = std::variant<Message, RecapEntry>;
using SurfaceEntries = std::vector<SurfaceEntry>;
struct CompactionLineage {
  double threshold = 0;
  SemanticRecap recap;
  Uris uris;
  double pre_token_count = 0;
  bool operator==(const CompactionLineage&) const = default;
};
using Lineage = std::vector<CompactionLineage>;
struct SessionSnapshot {
  SurfaceEntries entries;
  Lineage lineage;
  Value to_value() const;
  bool operator==(const SessionSnapshot&) const = default;
};
using ByteLimit = std::optional<std::size_t>;
Message project_recap_to_message(const RecapEntry&, ByteLimit limit = {});
std::vector<Message> project_surface_entries(const SurfaceEntries&,
                                             ByteLimit limit = {});
class SessionSurface {
 public:
  AgentStatus append(Message message);
  AgentStatus append_value(const Value& message);
  AgentStatus replace(std::size_t start, std::size_t end,
                      CompactionLineage operation);
  SessionSnapshot snapshot() const;
  AgentStatus restore(const Value& snapshot);
  std::vector<Message> project(ByteLimit limit = {}) const;

 private:
  friend class Session;
  friend class CompactionListener;
  mutable std::mutex mutex_;
  SessionSnapshot state_;
  std::uint64_t revision_ = 0;
  std::vector<std::uint64_t> identities_;
  void reset_identities_locked();
  AgentStatus replace_locked(std::size_t start, std::size_t end,
                             CompactionLineage operation);
};
struct EntryGroup {
  std::size_t start, end;
};
std::vector<EntryGroup> group_entries(const SurfaceEntries&);
std::size_t safe_cut_index(const SurfaceEntries&, std::size_t preferred);
SurfaceEntries message_boundary_tail(const SurfaceEntries&,
                                     std::size_t max_entries);
SemanticRecap classify_recap(const SurfaceEntries&, const Uris&);
}  // namespace zeta::agent_framework
