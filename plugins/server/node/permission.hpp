#pragma once

// The permissions of node's tools: their defaults, and the keys an
// operator (plugins.d/node.json "permissions") or a preset (`plugins:
// - node: {...}`) may set over them. The standard slice shape --
// minimal/tools/permission_spec.hpp.

#include "minimal/tools/permission_spec.hpp"

namespace minimal::node {

// Ending the turn with a result, or a failure, changes nothing outside it.
inline tools::PermissionSpec MakePermissionSpec() {
    using tools::PermissionMode;
    return {.tools = {{"submit_result", PermissionMode::AlwaysAllow},
                      {"report_failure", PermissionMode::AlwaysAllow}}};
}

}  // namespace minimal::node
