#include "minimal/agent/retention_access.hpp"

#include "minimal/agent/policy.hpp"

namespace minimal::agent {

std::optional<session::SessionSummary> RetentionAccess::Root(const std::string& session_id) const {
    auto row = db_.GetSession(session_id);
    for (int hops = 0; row && row->parent_session_id && hops < kMaxRetentionRootHops; ++hops) {
        row = db_.GetSession(*row->parent_session_id);
    }
    return row;
}

std::optional<commands::SessionControl::RetentionInfo> RetentionAccess::Info(
    const std::string& session_id) const {
    const auto root = Root(session_id);
    if (!root) return std::nullopt;
    commands::SessionControl::RetentionInfo info;
    info.retention_class = root->retention_class.value_or(std::string(config::kRetentionKeep));
    info.source = root->retention_source;
    info.unknown = !retention_.Defines(info.retention_class);
    info.seconds = retention_.Seconds(info.retention_class).value_or(-1);
    info.classes.push_back({std::string(config::kRetentionKeep), -1});
    for (const auto& [name, seconds] : retention_.classes) info.classes.push_back({name, seconds});
    return info;
}

bool RetentionAccess::Set(const std::string& session_id, const std::string& retention_class,
                          std::string* error) const {
    if (!retention_.Defines(retention_class)) {
        if (error != nullptr) {
            *error = "unknown retention class '" + retention_class + "'; the classes are " +
                     retention_.Describe();
        }
        return false;
    }
    const auto root = Root(session_id);
    if (!root) {
        if (error != nullptr) *error = "the session is not stored";
        return false;
    }
    if (!db_.SetRetention(root->session_id, retention_class, "user")) {
        if (error != nullptr) {
            *error = root->pruned_at_unix_ms
                         ? "the session is a run record already; its transcript is gone"
                         : "the session's row could not be updated";
        }
        return false;
    }
    if (announce_) announce_(root->session_id);
    return true;
}

}  // namespace minimal::agent
