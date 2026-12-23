#pragma once

// The permissions of signals-message's tools: their defaults, and the keys an
// operator (plugins.d/signals-message.json "permissions") or a preset (`plugins:
// - signals-message: {...}`) may set over them. The standard slice shape --
// minimal/tools/permission_spec.hpp.

#include "minimal/tools/permission_spec.hpp"

namespace minimal::signals_message {

// Both are free. A message changes nothing but the recipient's conversation,
// arrives framed with its sender, and the recipient decides what to do with
// it -- confirming each one is a prompt nobody reads. Listing who is there
// changes nothing. An operator who wants sends gated sets
// `message_session: ask`.
inline tools::PermissionSpec MakePermissionSpec() {
    return {.tools = {{"message_session", tools::PermissionMode::AlwaysAllow},
                      {"search_sessions", tools::PermissionMode::AlwaysAllow}}};
}

}  // namespace minimal::signals_message
