#pragma once

// core.child_sessions' implementation (child_session_service.hpp states the
// contract): a CHILD SESSION is the same Session entity as a top-level
// conversation -- a launched run (launched_by_session_id) in its launcher's
// unit, owned while its task runs -- so this class is about deriving what it
// runs under from the live parent and wiring the two sessions together.
// Core applies the model rule child_session_service.hpp documents (model >
// the preset's model: > fallback_model > the parent's); its caller supplies
// the inputs (model, fallback_model). Every other policy about children
// (whether one may start, what its result reads as) is the caller's.
//
// Provided by main before plugin load (so the startup collision scan sees the
// name) and wired once the session registry exists (Wire): nothing can call
// through it earlier, because no tool runs before serving starts.

#include <atomic>
#include <chrono>
#include <memory>
#include <optional>
#include <string>
#include <vector>

#include "minimal/agent/agent_preset.hpp"
#include "minimal/agent/child_session_service.hpp"
#include "minimal/common/logger.hpp"
#include "minimal/config/advisor_policy.hpp"
#include "minimal/tools/permission_advisor.hpp"

namespace minimal::session {
class SessionDatabase;
}
namespace minimal::tools {
class ToolSourceRegistry;
}

namespace minimal::config {
struct SettingsConfig;
}
namespace minimal::tools {
class PermissionAdvisorRegistry;
}

namespace minimal::agent {

class AgentPresetRegistry;
class RoundGateRegistry;
class Session;
class SessionRegistry;
class SignalRouter;

class ChildSessions final : public ChildSessionService {
public:
    struct Options {
        // Null (tests without dynamic tools): a child preset naming a source
        // member then refuses the start like any unavailable member.
        const tools::ToolSourceRegistry* tool_sources = nullptr;
        // settings.json permissions.advisor, resolved once at startup, and
        // whether children inherit it (permissions.advisor_inherit). A child
        // defaults to NO advisor (docs/EXTENSIBILITY.md §3.4); its own rules
        // bound it either way, enforced by its ToolExecutor before its checker
        // (advised or not) is consulted.
        std::shared_ptr<tools::PermissionAdvisor> advisor{};
        bool advisor_inherit = false;
        std::chrono::milliseconds advisor_timeout = config::kDefaultAdvisorTimeout;
        // What reopening a stored child takes -- the resume path every stored
        // session reopens through (session_launch.hpp). Null `settings`
        // (tests without it): a stored child cannot be continued.
        const config::SettingsConfig* settings = nullptr;
        const tools::PermissionAdvisorRegistry* advisors = nullptr;
        SignalRouter* signal_router = nullptr;
        const RoundGateRegistry* round_gates = nullptr;
    };

    explicit ChildSessions(common::Logger& logger) : logger_(logger) {}
    ~ChildSessions() override { Unwire(); }
    ChildSessions(const ChildSessions&) = delete;
    ChildSessions& operator=(const ChildSessions&) = delete;

    // Stage-4 wiring, once the registry exists; before serving starts.
    void Wire(SessionRegistry& sessions, session::SessionDatabase& db,
              const AgentPresetRegistry& presets, Options options);
    // Before the registry goes: every later Start reports the parent gone,
    // and a child ending afterwards announces nothing.
    void Unwire() {
        sessions_.store(nullptr, std::memory_order_release);
        announce_to_->store(nullptr, std::memory_order_release);
    }

    // Any thread allowed to block briefly: resolution reads preset files, and
    // tool-source activation may start a member's process.
    ChildStart Start(ChildSpec spec) override;
    ChildStart Continue(const std::string& child_id, ChildSpec spec) override;
    std::optional<LaunchPlace> PlaceOf(const std::string& session_id) const override;
    void Terminate(const std::string& child_id) override;

private:
    // What Start and Continue resolve the same way, before anything exists:
    // the preset (its model by the model rule), the prefix's text, the
    // round bound, prepare's verdict on the task, and the tool-source
    // members. Set `failed` refuses; the rest is valid only without it.
    struct Plan {
        std::optional<ChildStart> failed;
        std::string preset_key;
        AgentPreset preset;
        std::string system_prefix;  // ChildSpec::system_prefix_prompt's text
        std::optional<common::ModelRef> model;
        std::optional<int> turns;
        std::string task;
    };
    Plan Prepare(Session& parent, ChildSpec& spec);
    // Opens a stored child through the resume path, under the parent's
    // stance; null with `error` (for the log) when it cannot be.
    // `busy` is set when it lost a race with another reopen.
    std::shared_ptr<Session> Reopen(SessionRegistry& sessions, const Session& parent,
                                    const std::string& child_id, const std::string& preset_key,
                                    const common::ModelRef& model,
                                    std::vector<std::string> withheld_tools, std::string& error,
                                    bool& busy);

    common::Logger& logger_;
    std::atomic<SessionRegistry*> sessions_{nullptr};
    // The same registry, for the task-end callbacks a child holds: shared, so
    // a child outliving this object (a test's teardown order) finds it null.
    std::shared_ptr<std::atomic<SessionRegistry*>> announce_to_ =
        std::make_shared<std::atomic<SessionRegistry*>>(nullptr);
    session::SessionDatabase* db_ = nullptr;
    const AgentPresetRegistry* presets_ = nullptr;
    Options options_;
};

}  // namespace minimal::agent
