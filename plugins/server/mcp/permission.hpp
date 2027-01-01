#pragma once

// The permissions of MCP tools (every mcp__<server>__<tool>) and channel
// signals: the defaults below, and the keys of the mcp slice
// (mcp_permission_model.hpp), set by an operator (plugins.d/mcp.json
// "permissions") or a preset (`plugins: {mcp: {permissions: {...}}}`).

#include "minimal/tools/permission.hpp"

namespace minimal::mcp {

// A server no rule names: its tools reach whatever the server reaches.
inline constexpr tools::PermissionMode kDefaultServerMode = tools::PermissionMode::Ask;

}  // namespace minimal::mcp
