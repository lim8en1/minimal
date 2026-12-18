#pragma once

// The permissions of tools-bash's tools: their defaults, and the keys an
// operator (plugins.d/tools-bash.json "permissions") or a preset (`plugins:
// - tools-bash: {...}`) may set over them. The standard slice shape --
// minimal/tools/permission_spec.hpp.

#include "minimal/tools/permission_spec.hpp"

namespace minimal::tools_bash {

// bash asks; pattern rules match the command line and each of its stages
// (`allow` needs every stage covered, a `deny` on any stage wins).
inline tools::PermissionSpec MakePermissionSpec() {
    return {.tools = {{"bash", tools::PermissionMode::Ask, tools::PatternSubjectKind::kCommand}}};
}

}  // namespace minimal::tools_bash
