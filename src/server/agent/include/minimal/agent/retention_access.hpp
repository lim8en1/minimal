#pragma once

// A session's view of retention (SessionControl::Retention/SetRetention, the
// /retention command): its root's class, the settings' classes, and the
// write. One per registry, shared by every session it builds.

#include <optional>
#include <string>

#include "minimal/commands/command_context.hpp"
#include "minimal/config/retention.hpp"
#include "minimal/session/session_database.hpp"

namespace minimal::agent {

class RetentionAccess {
public:
    RetentionAccess(session::SessionDatabase& db, config::RetentionSettings retention)
        : db_(db), retention_(std::move(retention)) {}

    // The class of `session_id`'s root row; nullopt for an unknown session.
    // Store failures throw.
    std::optional<commands::SessionControl::RetentionInfo> Info(
        const std::string& session_id) const;
    // Sets the root's class (source "user"). False with `error` for an
    // unknown class, a run record or an unknown session.
    bool Set(const std::string& session_id, const std::string& retention_class,
             std::string* error) const;

    const config::RetentionSettings& settings() const { return retention_; }

private:
    std::optional<session::SessionSummary> Root(const std::string& session_id) const;

    session::SessionDatabase& db_;
    const config::RetentionSettings retention_;
};

}  // namespace minimal::agent
