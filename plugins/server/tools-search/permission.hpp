#pragma once

// The permissions of tools-search's tools: their defaults, and the keys an
// operator (plugins.d/tools-search.json "permissions") or a preset (`plugins:
// - tools-search: {...}`) may set over them. The standard slice shape --
// minimal/tools/permission_spec.hpp.

#include "minimal/tools/permission_spec.hpp"

namespace minimal::tools_search {

// grep, grep_files and glob take path patterns and an out_of_workdir rule;
// a walk skips the files a pattern treats more strictly than the call. grep
// and grep_files read content, so they deny dotenv files unless a layer sets
// its own `deny` (glob lists names only). All three only read: in a read
// root a plugin contributes (a skill's directory) the out_of_workdir default
// does not apply, their patterns still do.
inline tools::PermissionSpec MakePermissionSpec() {
    using tools::PatternSubjectKind;
    using tools::PermissionMode;
    return {.tools = {{.tool = "grep",
                       .mode = PermissionMode::AlwaysAllow,
                       .patterns = PatternSubjectKind::kPath,
                       .path_confined = true,
                       .deny = {"**/.env", "**/.env.*"},
                       .reads_only = true},
                      {.tool = "grep_files",
                       .mode = PermissionMode::AlwaysAllow,
                       .patterns = PatternSubjectKind::kPath,
                       .path_confined = true,
                       .deny = {"**/.env", "**/.env.*"},
                       .reads_only = true},
                      {.tool = "glob",
                       .mode = PermissionMode::AlwaysAllow,
                       .patterns = PatternSubjectKind::kPath,
                       .path_confined = true,
                       .reads_only = true}},
            .out_of_workdir = PermissionMode::Ask};
}

}  // namespace minimal::tools_search
