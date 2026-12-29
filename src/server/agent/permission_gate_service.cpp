#include "minimal/agent/permission_gate_service.hpp"

#include <utility>

#include "minimal/agent/session.hpp"
#include "minimal/agent/session_registry.hpp"

namespace minimal::agent {

tools::SubjectVerdict SessionPermissionGate::Check(
    const std::string& session_id, tools::SubjectCheck check) {
    std::shared_ptr<Session> session;
    {
        // Held across the lookup only: the check itself can wait on a human.
        std::shared_lock lock(mutex_);
        if (registry_ == nullptr) return {false, "the server is not serving sessions yet"};
        session = registry_->Find(session_id);
    }
    if (session == nullptr) return {false, "no such session: " + session_id};
    return session->CheckPermission(std::move(check));
}

}  // namespace minimal::agent
