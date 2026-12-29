#pragma once

// The tags that open the User-role notices the server writes into a turn
// itself (llm/turn_notices.hpp builds them). Shared rather than mirrored:
// the server refuses these rows as rewind targets, steers and wakes, and the
// client keeps them off a typed message's place (echo retirement, the rewind
// picker) -- two copies of the strings would drift apart silently.

#include <string_view>

namespace minimal::common {

// A non-blocking subagent's or background task's late result.
inline constexpr std::string_view kTaskResultTag = "<task-result";
// The last round of a bounded loop.
inline constexpr std::string_view kFinalRoundTag = "<final-round>";
// A required-tool turn the model ended without the call.
inline constexpr std::string_view kTurnEndTag = "<turn-end>";

// How the budget line a child's task carries opens (the subagents plugin
// appends it to the task the model reads). The child's chat shows the task
// as its launcher wrote it, without this harness line.
inline constexpr std::string_view kTaskBudgetOpening = "\n\n(Budget: ";

// How a delivered signal's User row opens: the signal router's frame always
// names its source first. A signal is not a notice -- it wakes the session and
// steers like a message -- but it is not something a person typed either.
inline constexpr std::string_view kSignalFrameOpening = "<signal source=\"";

// Whether a User-role text is one of the notices above (the task-result,
// final-round and turn-end tags), not something a person typed. The
// task-result tag is open (its attributes follow), so only as a whole tag
// name: typed "<task-results" is the user's.
constexpr bool IsServerNoticeText(std::string_view text) {
    if (text.starts_with(kTaskResultTag)) {
        const std::string_view rest = text.substr(kTaskResultTag.size());
        return rest.starts_with(' ') || rest.starts_with('>');
    }
    return text.starts_with(kFinalRoundTag) || text.starts_with(kTurnEndTag);
}

}  // namespace minimal::common
