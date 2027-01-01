#pragma once

// The permission of the subagents plugin's tool, spawn_subagent: one per
// TARGET preset (spawn_permission_model.hpp), set by an operator
// (plugins.d/subagents.json "permissions") or a preset (`plugins:
// {subagents: {permissions: ...}}`):
//
//   "allow"|"ask"|"deny"                         the default alone,
//   {"default": "allow"|"ask"|"deny",            a target no rule names
//    "targets": {"<preset>": "allow"|"ask"|"deny"}} per target preset key, or
//   ["<preset>", ...]                            those targets allow, every
//                                                other deny; "*" in the list:
//                                                every other allows unless
//                                                the operator's rules say
//                                                otherwise
//
// Until a slice says something, each start asks, naming the target. A
// preset's slice replaces the operator's, per target and for the default --
// the preset's list beats an operator's rule on a target it names -- except
// that a project-local (untrusted) preset's only narrows: a repository's file
// may name children, never grant them. A list's "*" names no target, so it
// sits below the operator's rules (the plugin's default, raised). A preset
// whose every target is denied is not offered the tool.

#include "minimal/tools/permission.hpp"

namespace minimal::subagents {

inline constexpr tools::PermissionMode kDefaultSpawnMode = tools::PermissionMode::Ask;

}  // namespace minimal::subagents
