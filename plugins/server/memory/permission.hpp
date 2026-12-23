#pragma once

// The permissions of memory's tools: their defaults, and the keys an
// operator (plugins.d/memory.json "permissions") or a preset (`plugins:
// - memory: {...}`) may set over them. The standard slice shape --
// minimal/tools/permission_spec.hpp.

#include "minimal/tools/permission_spec.hpp"

namespace minimal::memory {

// All three are free: the memory is the agent's own, every entry is a file
// under .minimal/memory/ (or the global dir) the user can read and delete in
// /memory, and a prompt on each save is a confirmation nobody reads. An
// operator who wants saves gated sets `memory_save: ask`.
inline tools::PermissionSpec MakePermissionSpec() {
    using tools::PermissionMode;
    return {.tools = {{"memory_read", PermissionMode::AlwaysAllow},
                      {"memory_save", PermissionMode::AlwaysAllow},
                      {"memory_forget", PermissionMode::AlwaysAllow}}};
}

}  // namespace minimal::memory
