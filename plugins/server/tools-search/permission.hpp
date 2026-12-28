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
// its own `deny` (glob lists names only).
inline tools::PermissionSpec MakePermissionSpec() {
    using tools::PatternSubjectKind;
    using tools::PermissionMode;
    return {.tools = {{"grep", PermissionMode::AlwaysAllow, PatternSubjectKind::kPath, true,
                       {"**/.env", "**/.env.*"}},
                      {"grep_files", PermissionMode::AlwaysAllow, PatternSubjectKind::kPath, true,
                       {"**/.env", "**/.env.*"}},
                      {"glob", PermissionMode::AlwaysAllow, PatternSubjectKind::kPath, true, {}}},
            .out_of_workdir = PermissionMode::Ask};
}

}  // namespace minimal::tools_search
