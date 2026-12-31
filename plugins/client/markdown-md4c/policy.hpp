#pragma once

// markdown-md4c policy: every value here is a judgment call, not a fact or a
// derivation, and states why it is what it is. See ARCHITECTURE.md
// "Policy constants".

#include <chrono>
#include <cstddef>
#include <cstdint>

#include "minimal/common/units.hpp"

namespace minimal::client::markdown_md4c {

// Markdown of a streaming message is reparsed whole (md4c has no incremental
// API), at most this often; past the threshold the interval grows with the
// buffer up to the ceiling, so a long reply's tail still updates without the
// reparse eating every frame.
inline constexpr std::chrono::milliseconds kMarkdownReparseDebounce{120};
inline constexpr std::chrono::milliseconds kMaxMarkdownReparseDebounce{500};
inline constexpr std::size_t kMarkdownReparseScaleThresholdBytes = 8 * common::kKiB;
// Past the threshold the interval grows by a millisecond per this many bytes.
inline constexpr std::size_t kMarkdownReparseBytesPerExtraMs = 64;

// A word (a run with no space: a URL, a path, base64) at least this many
// columns wide may break mid-word when a line cannot hold it, rather than
// clip at the edge. Narrower words never need to on any usable terminal, and
// each breakable word costs a scratch draw, so ordinary prose stays plain.
inline constexpr std::size_t kBreakableWordColumns = 20;

// A stacked table's header label wider than this many columns takes a line
// of its own, its value indented below it: sizing the shared label column by
// such a label squeezed every value into what was left, or off the screen.
// Wide enough for the labels tables usually carry ("Input tokens", "Decision")
// to stay beside their values.
inline constexpr std::size_t kStackedLabelMaxColumns = 24;

}  // namespace minimal::client::markdown_md4c
