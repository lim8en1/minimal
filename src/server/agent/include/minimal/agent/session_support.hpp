#pragma once

// The concrete SessionSupportService. Registered into the ServiceRegistry in
// main.cpp under kSessionSupportServiceName; the INTERFACE header
// (session_support_service.hpp) is what plugins see and the contract that
// governs this file.
//
// LATE WIRING, and the reason it exists: the service object must be Provided
// before ServiceRegistry::Seal() -- that is what puts it inside the startup
// collision scan, so a plugin claiming "core.session_support" is diagnosed as
// the fatal duplicate rather than silently shadowing core. But its
// dependencies (SessionRegistry, the database, the preset registry) are
// serve-stage objects constructed after plugin load. So main.cpp constructs
// this early, Provides it, and calls Wire() in stage 4 once the real objects
// exist -- before the RPC server listens, i.e. before anything can Find() and
// call through it. Unwired, every method degrades to nullopt/null/false.

#include <memory>
#include <mutex>
#include <optional>
#include <string>

#include "minimal/agent/agent_preset_registry.hpp"
#include "minimal/agent/session_registry.hpp"
#include "minimal/agent/session_support_service.hpp"
#include "minimal/config/settings_config.hpp"
#include "minimal/common/logger.hpp"
#include "minimal/session/session_database.hpp"

namespace minimal::tools {
class PermissionAdvisorRegistry;
}

namespace minimal::agent {

class RoundGateRegistry;
class SignalRouter;

// What SessionSupport::ReopenSession launches with, beside the registry and
// the store: what every resume takes (session_launch.hpp's LaunchContext).
// Borrowed, process lifetime. `settings` unset: ReopenSession answers
// kUnavailable.
struct SessionSupportLaunch {
    const config::SettingsConfig* settings = nullptr;
    const tools::PermissionAdvisorRegistry* advisors = nullptr;
    SignalRouter* signal_router = nullptr;
    const RoundGateRegistry* round_gates = nullptr;
};

class SessionSupport final : public SessionSupportService {
public:
    explicit SessionSupport(common::Logger& logger);

    // Serve-stage wiring, from main before serving starts -- but NOT before
    // every plugin thread: a plugin's timer (the scheduler's) starts at
    // load and may already call in. So the wiring is published under mu_,
    // and every call reads one consistent snapshot of it (Wired). The
    // targets are process-wide objects that outlive every session.
    void Wire(SessionRegistry& sessions, session::SessionDatabase& db,
              const AgentPresetRegistry& presets, SessionSupportLaunch launch = {});

    // Before Wire: what ModelRefProblem resolves with -- the startup report
    // runs the plugins' config checks before any session registry exists.
    // Borrowed; Wire's registry takes over once it is set. Main thread only.
    void ResolveModelsBeforeWire(const ProviderResolver* resolver) {
        std::lock_guard<std::mutex> lock(mu_);
        early_resolver_ = resolver;
    }

    std::optional<SessionLlm> LlmForSession(const std::string& session_id) override;
    std::optional<SessionLlm> ResolveModelRef(const std::string& provider_model) override;
    std::string ModelRefProblem(const std::string& provider_model) override;
    std::shared_ptr<const session::SessionReader> HistoryFor(
        const std::string& session_id) override;
    bool RenameSession(const std::string& session_id, const std::string& name) override;
    std::vector<SessionListing> ListSessions(const SessionListQuery& query) override;
    SessionGroupLookup GroupOfSession(const std::string& session_id) override;
    std::optional<std::vector<std::string>> GroupMembers(const std::string& group_id) override;
    bool SetGroupTitle(const std::string& group_id, const std::string& title) override;
    SessionReopen ReopenSession(const std::string& session_id) override;

private:
    // What Wire (and ResolveModelsBeforeWire) published, copied out under
    // mu_ at the top of each call.
    struct Wiring {
        SessionRegistry* sessions = nullptr;
        const ProviderResolver* early_resolver = nullptr;
        session::SessionDatabase* db = nullptr;
        const AgentPresetRegistry* presets = nullptr;
        SessionSupportLaunch launch;
        // The DB-backed reader HistoryFor serves when the session is no
        // longer in the registry (see the fallback comments in the .cpp).
        std::shared_ptr<const session::SessionReader> db_reader;
    };
    Wiring Wired() const;

    // ListSessions' body; the public call turns a store error into an empty list.
    std::vector<SessionListing> ListSessionsUnguarded(const Wiring& wired,
                                                      const SessionListQuery& query);

    common::Logger& logger_;
    mutable std::mutex mu_;
    SessionRegistry* sessions_ = nullptr;
    const ProviderResolver* early_resolver_ = nullptr;
    session::SessionDatabase* db_ = nullptr;
    const AgentPresetRegistry* presets_ = nullptr;
    SessionSupportLaunch launch_;
    std::shared_ptr<const session::SessionReader> db_reader_;
};

}  // namespace minimal::agent
