#include "session_directory.hpp"

namespace minimal::signals_message {

agent::SessionSupportService* FindSessionSupport(const plugins::ServiceRegistry* services) {
    if (services == nullptr) return nullptr;
    return static_cast<agent::SessionSupportService*>(
        services->Find(agent::kSessionSupportServiceName));
}

std::optional<agent::SessionListing> FindLive(agent::SessionSupportService& support,
                                              const std::string& session_id) {
    agent::SessionListQuery query;
    query.live_only = true;
    for (auto& listing : support.ListSessions(query)) {
        if (listing.session_id == session_id) return std::move(listing);
    }
    return std::nullopt;
}

// Relations follow the launch link: the session that launched this one --
// its model (a child session) or its process (a `minimal -p` run) -- is its
// parent, what it launched its children, and runs of one launcher siblings.
std::string RelationTo(const agent::SessionListing& self, const agent::SessionListing& other) {
    if (other.session_id == self.session_id) return "self";
    if (other.session_id == self.launched_by_session_id) return "parent";
    if (other.launched_by_session_id == self.session_id) return "child";
    if (!self.launched_by_session_id.empty() &&
        other.launched_by_session_id == self.launched_by_session_id) {
        return "sibling";
    }
    return "other";
}

}  // namespace minimal::signals_message
