#pragma once

// The permissions of signals-message's tools: their defaults, and the keys an
// operator (plugins.d/signals-message.json "permissions") or a preset (`plugins:
// - signals-message: {...}`) may set over them. The standard slice shape --
// minimal/tools/permission_spec.hpp.

#include "minimal/tools/permission_spec.hpp"

namespace minimal::signals_message {

// A message lands in another session's conversation: ask. Listing who is
// there to message changes nothing: allow.
inline tools::PermissionSpec MakePermissionSpec() {
    return {.tools = {{"message_session", tools::PermissionMode::Ask},
                      {"search_sessions", tools::PermissionMode::AlwaysAllow}}};
}

}  // namespace minimal::signals_message
