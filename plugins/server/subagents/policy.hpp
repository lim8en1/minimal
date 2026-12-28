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
// Deeper needs a reason; the ceiling chain keeps it safe, not cheap.
inline constexpr std::int64_t kDefaultMaxDepth = 1;
// Children live at once under one top-level session, once max_depth > 1:
// max_concurrent multiplies per level, and this bounds the product.
inline constexpr std::int64_t kDefaultMaxPerRun = 8;
// max_concurrent above this draws a config-check warning, never a refusal:
// past it the task has outgrown the harness, but that is the operator's call.
inline constexpr std::int64_t kMaxConcurrentWarning = 8;

// A non-blocking child's background-task label ("<preset>: <task>"): the
// task's first line, cut here -- a tasks-panel row and a wait_tasks line, not
// the brief itself.
inline constexpr std::size_t kTaskLabelChars = 80;

// How much of a spawn's task a permission prompt quotes: enough to judge the
// call on one line.
inline constexpr std::size_t kPermissionPreviewChars = 100;

// The spawn tool's description lists each node preset's input and output
// schemas, up to this many bytes in all: a node contract is what the model
// writes `input` against, but every description rides every request. Past
// it a preset is named without its schemas, and a call without `input`
// returns them.
inline constexpr std::size_t kSchemaListingBytes = 6000;
// A refusal quoting a node preset's input schema (a missing or invalid
// `input`) cuts it here: the schema is the model's way to a valid call, not
// a payload.
inline constexpr std::size_t kSchemaInRefusalBytes = 16000;

}  // namespace minimal::subagents
