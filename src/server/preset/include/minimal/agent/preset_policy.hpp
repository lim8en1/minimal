#pragma once

// preset policy: every value here is a judgment call, not a fact or a
// derivation, and states why it is what it is. See ARCHITECTURE.md
// "Policy constants".

#include <cstddef>

namespace minimal::agent {

// The values a preset's frontmatter lowers to JSON (parameters:, tool_config:,
// a tools:/plugins: entry's slice), counted across the whole file. The file
// is capped in bytes, but a YAML alias is a reference: a few anchors that each
// repeat the last expand a sub-kilobyte file into billions of values. A real
// preset lowers a few dozen.
inline constexpr std::size_t kMaxPresetLoweredValues = 100000;

// How deep one lowered value may nest. yaml-cpp's own parse stops at 2000;
// the lowering recurses on the session worker's stack, and no request field
// nests past a handful.
inline constexpr int kMaxPresetValueDepth = 64;

}  // namespace minimal::agent
