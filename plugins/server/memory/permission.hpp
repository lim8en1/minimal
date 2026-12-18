#pragma once

// The permissions of memory's tools: their defaults, and the keys an
// operator (plugins.d/memory.json "permissions") or a preset (`plugins:
// - memory: {...}`) may set over them. The standard slice shape --
// minimal/tools/permission_spec.hpp.

#include "minimal/tools/permission_spec.hpp"

namespace minimal::memory {

// Reading memory is free. Saving and forgetting ask while saved memory is
// written into the system prompt (`writes_prompt`, the default) -- a save
// then steers every later turn -- and are free otherwise.
inline tools::PermissionSpec MakePermissionSpec(bool writes_prompt) {
    using tools::PermissionMode;
    const PermissionMode write = writes_prompt ? PermissionMode::Ask : PermissionMode::AlwaysAllow;
    return {.tools = {{"memory_read", PermissionMode::AlwaysAllow},
                      {"memory_save", write},
                      {"memory_forget", write}}};
}

}  // namespace minimal::memory
