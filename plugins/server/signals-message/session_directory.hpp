#pragma once

// What both tools need from core.session_support: the calling session's own
// listing (its parent, its project) and each other session's relation to it.

#include <optional>
#include <string>

#include "minimal/agent/session_support_service.hpp"
#include "minimal/plugins/service_registry.hpp"

namespace minimal::signals_message {

// Null when the host offers no core.session_support (a test harness).
agent::SessionSupportService* FindSessionSupport(const plugins::ServiceRegistry* services);

// The open session `session_id` as listed, or nullopt (not open, or no host).
std::optional<agent::SessionListing> FindLive(agent::SessionSupportService& support,
                                              const std::string& session_id);

// "self", "parent", "child", "sibling" (same parent) or "other".
std::string RelationTo(const agent::SessionListing& self, const agent::SessionListing& other);

}  // namespace minimal::signals_message
