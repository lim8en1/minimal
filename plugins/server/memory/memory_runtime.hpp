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
class ServiceRegistry;
}
namespace minimal::skills {
class SkillNames;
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
    // Where the skills plugin's name lookup is found, per use (it may be
    // Provided after this plugin loads). Null: none (tests, a bare host).
    const plugins::ServiceRegistry* services = nullptr;
    // The skills plugin's "is this name a skill already" (skill_names.hpp),
    // or null when it is not running -- and then no skill loads anyway.
    const skills::SkillNames* SkillNames() const;

    // Serializes memory_save / memory_forget / the view's delete across
    // sessions: the budget check and the write are one step.
    std::mutex write_mu;

    // Which project each live session works in, and whether its tools include
    // the skill tool, recorded when its context is built and dropped when it
    // ends: the memory view addresses a session, only the server knows its
    // project, and memory_save names the skill tool only where it exists.
    std::mutex roots_mu;
    std::unordered_map<std::string, std::filesystem::path> session_roots;
    std::unordered_map<std::string, bool> session_offers_skill;
    // Recordings not yet ended, per id: a resumed session reuses its id, and
    // the old session's end arrives after the new one was recorded.
    std::unordered_map<std::string, int> session_refs;

    // The entries a session rooted at `session_root` sees, and where it saves.
    // An empty root (no session) means global only.
    Locations LocationsFor(const std::filesystem::path& session_root) const;
    void RememberSession(const std::string& session_id, const std::filesystem::path& root,
                         bool offers_skill = false);
    // False for a session never recorded.
    bool OffersSkill(const std::string& session_id);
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

inline constexpr const char* kMemorySaveToolName = "memory_save";
inline constexpr const char* kMemoryReadToolName = "memory_read";
// The skills plugin's tool, which loads a saved skill. Named here rather than
// included: plugins share only the SDK.
inline constexpr const char* kSkillToolName = "skill";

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

// The tools the section may point the model at, from ContextRequest::tool_keys
// (what the session's preset actually offers): a hint naming a tool the model
// does not have sends it after a call that cannot happen.
struct OfferedMemoryTools {
    bool read = true;   // memory_read: "read the full text" of a fact
    bool save = true;   // memory_save: the budget line, which is about saving
    bool skill = true;  // skill: saved skills are listed only if loadable
};
OfferedMemoryTools OfferedFrom(const std::vector<std::string>& tool_keys);

// The same rendering, callable directly (tests). Empty when there is nothing
// to say.
std::string RenderMemorySection(MemoryRuntime& runtime, const std::filesystem::path& session_root,
                                const OfferedMemoryTools& offered = {});

// Drops a session's project when the session ends.
std::shared_ptr<agent::SessionObserver> MakeSessionRootObserver(
    std::shared_ptr<MemoryRuntime> runtime);

// The memory view's endpoint (memory_endpoint.cpp).
std::unique_ptr<plugins::PluginEndpoint> MakeMemoryEndpoint(std::shared_ptr<MemoryRuntime> runtime);

}  // namespace minimal::memory
