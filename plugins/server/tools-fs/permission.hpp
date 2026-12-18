#pragma once

// The permissions of tools-fs's tools: their defaults, and the keys an
// operator (plugins.d/tools-fs.json "permissions") or a preset (`plugins:
// - tools-fs: {...}`) may set over them. The standard slice shape --
// minimal/tools/permission_spec.hpp.

#include "minimal/tools/permission_spec.hpp"

namespace minimal::tools_fs {

// read, write and edit take path patterns (matched against the canonical
// absolute path) and an out_of_workdir rule; dotenv files are denied unless
// a layer sets its own `deny`. edit's `view` is governed by read's rule.
inline tools::PermissionSpec MakePermissionSpec() {
    using tools::PatternSubjectKind;
    using tools::PermissionMode;
    const std::vector<std::string> dotenv{"**/.env", "**/.env.*"};
    return {.tools = {{"read", PermissionMode::AlwaysAllow, PatternSubjectKind::kPath, true, dotenv},
                      {"write", PermissionMode::Ask, PatternSubjectKind::kPath, true, dotenv},
                      {"edit", PermissionMode::Ask, PatternSubjectKind::kPath, true, dotenv}},
            .out_of_workdir = PermissionMode::Ask};
}

}  // namespace minimal::tools_fs
