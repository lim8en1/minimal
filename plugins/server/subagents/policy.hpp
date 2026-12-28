#pragma once

// subagents policy: every value here is a judgment call, not a fact or a
// derivation, and states why it is what it is. See ARCHITECTURE.md
// "Policy constants".

#include <cstddef>
#include <cstdint>

namespace minimal::subagents {

// plugins.d/subagents.json defaults.
// Concurrent children of one session: enough to fan a task out, few enough
// that a model looping on spawns cannot flood the provider.
inline constexpr std::int64_t kDefaultMaxConcurrent = 4;
// How deep children may nest: 1 is a flat tree (a subagent spawns nothing).
// Deeper needs a reason: each level is a preset's own authority, and the
// cost multiplies.
inline constexpr std::int64_t kDefaultMaxDepth = 1;
// Children live at once under one top-level session, once max_depth > 1:
// max_concurrent multiplies per level, and this bounds the product.
inline constexpr std::int64_t kDefaultMaxPerRun = 8;
// max_concurrent above this draws a config-check warning, never a refusal:
// past it the task has outgrown the harness, but that is the operator's call.
inline constexpr std::int64_t kMaxConcurrentWarning = 8;

// (A task's label width is tools::kTaskLabelChars; a permission prompt's
// quote is agent::kPermissionPreviewChars.)

// The spawn tool's `task` takes each node preset's input schema as one of its
// forms, up to this many bytes in all: a node contract is what the model
// writes a JSON task against, but the schema rides every request. Past it a
// preset is named as taking JSON, and a call that does not match is answered
// with the schema.
inline constexpr std::size_t kSchemaListingBytes = 6000;
// A refusal quoting a node preset's input schema (a task that does not match
// it) cuts it here: the schema is the model's way to a valid call, not a
// payload.
inline constexpr std::size_t kSchemaInRefusalBytes = 16000;

}  // namespace minimal::subagents
