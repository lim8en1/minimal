#pragma once

// "core.permission_gate": the session permission gate, for a plugin that needs
// to gate something other than a tool call (a resource read, an outbound
// action) for a given session. The plugin's own permission model decides
// (PermissionModel::ResolveSubject, consulted for `check.owner` -- pass your
// plugin's name; the operator's rules reach it through its own layer); core
// composes the run mode, session grants and the human prompt around it
// (ToolExecutor::CheckSubject).
//
// Blocking: the check runs on the session's worker, so from another thread it
// answers between turns. Refused from inside a tool call (use the tool's own
// permission instead), for an unknown session, and before serving starts.
// The refusal knows only the thread running the tool: a thread the tool
// starts and waits on would wait for a turn boundary its own tool holds back,
// so a tool never calls this from one.

#include <mutex>
#include <shared_mutex>
#include <string>

#include "minimal/tools/permission_inspector.hpp"

namespace minimal::agent {

inline constexpr const char* kPermissionGateServiceName = "core.permission_gate";

class PermissionGateService {
public:
    virtual ~PermissionGateService() = default;
    virtual tools::SubjectVerdict Check(const std::string& session_id,
                                                      tools::SubjectCheck check) = 0;
};

class SessionRegistry;

// The host's implementation: provided before plugins load (services seal
// then), pointed at the session registry once serving starts.
class SessionPermissionGate final : public PermissionGateService {
public:
    // Unwiring (nullptr) waits out every Check still looking its session up,
    // so the registry may be destroyed once it returns: a plugin thread in
    // flight at shutdown never reaches a freed one. The session's own check
    // runs after that lookup, on the session the Check holds.
    void SetRegistry(SessionRegistry* registry) {
        std::unique_lock lock(mutex_);
        registry_ = registry;
    }
    tools::SubjectVerdict Check(const std::string& session_id,
                                              tools::SubjectCheck check) override;

private:
    std::shared_mutex mutex_;
    SessionRegistry* registry_ = nullptr;  // guarded by mutex_
};

}  // namespace minimal::agent
