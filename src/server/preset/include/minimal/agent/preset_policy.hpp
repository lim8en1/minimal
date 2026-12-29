#pragma once

// preset policy: every value here is a judgment call, not a fact or a
// derivation, and states why it is what it is. See ARCHITECTURE.md
// "Policy constants".

#include <cstddef>

#include "minimal/common/units.hpp"

namespace minimal::agent {

// The values a preset's frontmatter lowers to JSON (parameters:, tool_config:,
// a tools:/plugins: entry's slice), counted across the whole file. The file
// is capped in bytes, but a YAML alias is a reference: a few anchors that each
// repeat the last expand a sub-kilobyte file into billions of values. A real
// preset lowers a few dozen.
inline constexpr std::size_t kMaxPresetLoweredValues = 100000;

// The bytes those values' strings and keys add up to, for the same reason:
// an alias to one long string repeated stays under the value count while
// copying the string each time. Four times the file cap a preset is read
// with leaves every real file (which lowers to less than itself) room.
inline constexpr std::size_t kMaxPresetLoweredBytes = 4 * common::kMiB;

// Project roots the preset caches (resolved presets, listings) hold at once,
// least recently used out: a client names any root, and each kept full
// preset and model copies for the process's life. Well past the projects one
// server's sessions span; an evicted root is resolved again from its files.
inline constexpr std::size_t kMaxCachedPresetRoots = 64;

// How deep one lowered value may nest. yaml-cpp's parse has its own guard
// (2000 levels), far past what the lowering's recursion on the session
// worker's stack should take, and no request field nests past a handful.
inline constexpr int kMaxPresetValueDepth = 64;

}  // namespace minimal::agent
