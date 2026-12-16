#pragma once

// The plugin's shared state and entry points: the live settings, where
// entries live, and the session -> project map the memory view needs. Shared
// by the tools, the /memory command, the context section and the view
// endpoint.

#include <filesystem>
#include <memory>
#include <mutex>
#include <optional>
#include <string>
#include <unordered_map>

#include "memory_files.hpp"
#include "memory_settings.hpp"
#include "minimal/agent/context_contributor.hpp"
#include "minimal/agent/session_observer.hpp"
#include "minimal/commands/command.hpp"
#include "minimal/common/live_value.hpp"

namespace minimal::config {
class ProjectTrustQuery;
}
namespace minimal::plugins {
class PluginEndpoint;
}
namespace minimal::tools {
class Tool;
}

namespace minimal::memory {

struct MemoryRuntime {
    // Swapped by minimal_plugin_reconfigure. Read through Settings() at the
    // point of use, never cached across calls.
    std::shared_ptr<common::LiveValue<MemorySettings>> live;
    std::shared_ptr<const MemorySettings> Settings() const { return live->Get(); }

    std::filesystem::path config_dir;  // global entries live under it
    // Null: no gate (a host without the trust service, tests).
    const config::ProjectTrustQuery* trust = nullptr;

    // Serializes memory_save / memory_forget / the view's delete across
    // sessions: the budget check and the write are one step.
    std::mutex write_mu;

    // Which project each live session works in, recorded when its context is
    // built and dropped when it ends: the memory view addresses a session,
    // and only the server knows its project.
    std::mutex roots_mu;
    std::unordered_map<std::string, std::filesystem::path> session_roots;

    // The entries a session rooted at `session_root` sees, and where it saves.
    // An empty root (no session) means global only.
    Locations LocationsFor(const std::filesystem::path& session_root) const;
    void RememberSession(const std::string& session_id, const std::filesystem::path& root);
    void ForgetSession(const std::string& session_id);
    std::optional<std::filesystem::path> RootOf(const std::string& session_id);
};

// The project an entry belongs to: the nearest enclosing directory holding
// .git (a directory normally, a FILE in a linked worktree), falling back to
// the session root itself -- stable across subdirectories, and works without
// git.
std::filesystem::path WorktreeRoot(const std::filesystem::path& session_root);

// What saving `candidate` would leave: nullopt when it fits, else the
// over-budget message listing the entries by cost. `visible` is what the
// session sees now; an entry with the candidate's name, type and scope is the
// one being replaced and does not count.
std::optional<std::string> OverBudget(const std::vector<Entry>& visible, const Entry& candidate,
                                      int budget_tokens);

std::unique_ptr<tools::Tool> MakeMemorySaveTool(std::shared_ptr<MemoryRuntime> runtime);
std::unique_ptr<tools::Tool> MakeMemoryReadTool(std::shared_ptr<MemoryRuntime> runtime);
std::unique_ptr<tools::Tool> MakeMemoryForgetTool(std::shared_ptr<MemoryRuntime> runtime);

// /memory: opens the memory view; `/memory status` answers in text.
std::unique_ptr<commands::Command> MakeMemoryCommand(std::shared_ptr<MemoryRuntime> runtime);
// /memory when the plugin could not start: says why, does nothing else.
std::unique_ptr<commands::Command> MakeMemoryUnavailableCommand(std::string reason);

// The "Memory" section of each session's context; records the session's
// project for the view.
std::shared_ptr<agent::ContextContributor> MakeMemorySectionContributor(
    std::shared_ptr<MemoryRuntime> runtime);
// The same rendering, callable directly (tests). Empty when there is nothing
// to say.
std::string RenderMemorySection(MemoryRuntime& runtime, const std::filesystem::path& session_root);

// Drops a session's project when the session ends.
std::shared_ptr<agent::SessionObserver> MakeSessionRootObserver(
    std::shared_ptr<MemoryRuntime> runtime);

// The memory view's endpoint (memory_endpoint.cpp).
std::unique_ptr<plugins::PluginEndpoint> MakeMemoryEndpoint(std::shared_ptr<MemoryRuntime> runtime);

}  // namespace minimal::memory
