#pragma once

// chat-renderers policy: every value here is a judgment call, not a fact or a
// derivation, and states why it is what it is. See ARCHITECTURE.md
// "Policy constants".

#include <chrono>
#include <cstddef>
#include <cstdint>

#include "minimal/common/units.hpp"

namespace minimal::client::chat_renderers {

// Long row content renders in chunks of at most this many source lines, so a
// streamed delta re-renders one small chunk, not the whole row.
inline constexpr std::size_t kMaxAnchorLines = 20;

// An expanded attachment renders at most this many bytes: an accidentally
// expanded huge file must not wedge the renderer.
inline constexpr std::size_t kAttachmentExpandedRenderCapBytes = 200'000;

// A tool result's body shown on its row (the tail window): orientation, not
// an archive -- the persisted result is the record.
inline constexpr std::size_t kToolResultBodyPreviewBytes = 4000;

// An expanded tool row's input summary (a whole heredoc, say) shows at most
// this many lines and bytes: it says what was run, the result under it is
// what the row is for.
inline constexpr std::size_t kToolSummaryExpandedLines = 12;
inline constexpr std::size_t kToolSummaryExpandedBytes = 2 * common::kKiB;

}  // namespace minimal::client::chat_renderers
