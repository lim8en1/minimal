#pragma once

// sdk-tools' permission defaults (docs/PLUGINS.md "Permissions"): the one
// place they live. The tools are the connected SDK client's own code, opted
// into by a preset's `plugins: {sdk-tools: {options: {toolsets: [...]}}}`, so a call runs without
// asking unless the operator or a preset says otherwise.

#include "minimal/tools/permission.hpp"

namespace minimal::sdk_tools {

inline constexpr tools::PermissionMode kDefaultToolsetMode = tools::PermissionMode::AlwaysAllow;

}  // namespace minimal::sdk_tools
