#pragma once

// The permission of the subagents plugin's tool, spawn_subagent: one per
// TARGET preset (spawn_permission_model.hpp), set by an operator
// (plugins.d/subagents.json "permissions") or a preset (`plugins:
// {subagents: {permissions: ...}}`):
//
//   "allow"|"ask"|"deny"                         the default alone, or
//   {"default": "allow"|"ask"|"deny",            a target no rule names
//    "targets": {"<preset>": "allow"|"ask"|"deny"}} per target preset key
//
// Until a slice says something, a spawn from a TRUSTED preset (the operator's
// or a bundled one) of a target its EXPLICIT allow-list
// (the preset's options for this plugin: `allowed`, ["*"] included) names is allowed -- the
// list is the operator's own word on what it may start. A trusted preset
// with no list vouches for nothing: each start asks, naming the target. One
// from a project-local preset asks too: a repository's file may name
// children, never grant them, and its slice only narrows. A target an
// allow-list does not name is denied whatever a rule says: the tool would
// refuse it, and nobody should be asked first.

#include "minimal/tools/permission.hpp"

namespace minimal::subagents {

inline constexpr tools::PermissionMode kTrustedSpawnMode = tools::PermissionMode::AlwaysAllow;
inline constexpr tools::PermissionMode kUnnamedSpawnMode = tools::PermissionMode::Ask;
inline constexpr tools::PermissionMode kUntrustedSpawnMode = tools::PermissionMode::Ask;
inline constexpr tools::PermissionMode kUnlistedSpawnMode = tools::PermissionMode::AlwaysDeny;

}  // namespace minimal::subagents
