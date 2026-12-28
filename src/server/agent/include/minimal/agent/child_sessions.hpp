#pragma once

// core.child_sessions' implementation (child_session_service.hpp states the
// contract): a CHILD SESSION is the same Session entity as a top-level
// conversation -- one field (parent_session_id) plus restrictions derived from
// it -- so this class is about deriving those restrictions from the live
// parent and wiring the two sessions together. Every policy about children
// (whether one may start, the model chain, what its result reads as) is its
// caller's.
//
// Provided by main before plugin load (so the startup collision scan sees the
// name) and wired once the session registry exists (Wire): nothing can call
// through it earlier, because no tool runs before serving starts.

#include <atomic>
#include <chrono>
#include <memory>
#include <string>
#include <vector>

#include "minimal/agent/child_session_service.hpp"
#include "minimal/common/logger.hpp"
#include "minimal/config/policy.hpp"
#include "minimal/tools/permission_advisor.hpp"

namespace minimal::session {
class SessionDatabase;
}
namespace minimal::tools {
class ToolSourceRegistry;
}

namespace minimal::agent {

class AgentPresetRegistry;
class SessionRegistry;

// Intersects a child preset's allowed list with its parent's. A list containing
// "*" means "everything", so it is identity for the other side; otherwise the
// result keeps exactly the names present in both, in the child's order and
// without duplicates. An empty parent therefore yields an empty list whatever
// the child asks for -- including a child asking for "*". Start re-adds the
// child preset's implied tools after it (AgentPreset::implied_tools).
std::vector<std::string> intersect_allowed(const std::vector<std::string>& parent,
                                           const std::vector<std::string>& child);

class ChildSessions final : public ChildSessionService {
public:
    struct Options {
        // Null (tests without dynamic tools): a child preset naming a source
        // member then refuses the start like any unavailable member.
        const tools::ToolSourceRegistry* tool_sources = nullptr;
        // settings.json permissions.advisor, resolved once at startup, and
        // whether children inherit it (permissions.advisor_inherit). A child
        // defaults to NO advisor (docs/EXTENSIBILITY.md §3.4); the ceiling
        // chain bounds it either way, enforced by its ToolExecutor before its
        // checker (advised or not) is consulted.
        std::shared_ptr<tools::PermissionAdvisor> advisor;
        bool advisor_inherit = false;
        std::chrono::milliseconds advisor_timeout = config::kDefaultAdvisorTimeout;
    };

    explicit ChildSessions(common::Logger& logger) : logger_(logger) {}

    // Stage-4 wiring, once the registry exists; before serving starts.
    void Wire(SessionRegistry& sessions, session::SessionDatabase& db,
              const AgentPresetRegistry& presets, Options options);
    // Before the registry goes: every later Start reports the parent gone.
    void Unwire() { sessions_.store(nullptr, std::memory_order_release); }

    // Any thread allowed to block briefly: resolution reads preset files, and
    // tool-source activation may start a member's process.
    ChildStart Start(ChildSpec spec) override;
    void Terminate(const std::string& child_id) override;

private:
    common::Logger& logger_;
    std::atomic<SessionRegistry*> sessions_{nullptr};
    session::SessionDatabase* db_ = nullptr;
    const AgentPresetRegistry* presets_ = nullptr;
    Options options_;
};

}  // namespace minimal::agent
