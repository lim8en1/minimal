#pragma once

// The permissions of tools-web's tools, web_fetch and web_search: per-HOST
// rules (host_permission_model.hpp), set by an operator (plugins.d/
// tools-web.json "permissions") or a preset (`plugins: {tools-web: {permissions: {...}}}`):
//
//   {"default": "allow"|"ask"|"deny",          an unmatched host
//    "hosts": {"<glob>": "allow"|"ask"|"deny"}} per host
//
// The defaults below apply until a slice says something.

#include "minimal/tools/permission.hpp"

namespace minimal::tools_web {

// A host no rule matches: a fetch reaches somewhere nobody vouched for.
inline constexpr tools::PermissionMode kDefaultHostMode = tools::PermissionMode::Ask;

}  // namespace minimal::tools_web
