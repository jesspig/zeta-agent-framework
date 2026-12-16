#pragma once
#include <filesystem>
#include <memory>

#include "zeta/agent_framework/session_surface.hpp"
namespace zeta::agent_framework {
using WorkspaceRead = AgentResult<std::optional<Value>>;
class WorkspaceStore {
 public:
  virtual ~WorkspaceStore() = default;
  virtual AgentStatus put(const std::string& uri, const Value& data) = 0;
  virtual WorkspaceRead get(const std::string& uri) const = 0;
};
using Workspace = std::shared_ptr<WorkspaceStore>;
Workspace create_memory_workspace_store();
AgentResult<Workspace> create_file_workspace_store(
    const std::filesystem::path& root);
AgentResult<Value> bound_output_bytes(const Value&, ByteLimit);
class Offloader {
 public:
  explicit Offloader(Workspace store, ByteLimit limit = {})
      : store_(std::move(store)), limit_(limit) {}
  AgentResult<std::string> offload(const Value& block,
                                   const std::string& label = "block") const;
  WorkspaceRead retrieve(const std::string& uri, ByteLimit limit = {}) const;

 private:
  Workspace store_;
  ByteLimit limit_;
};
}  // namespace zeta::agent_framework
