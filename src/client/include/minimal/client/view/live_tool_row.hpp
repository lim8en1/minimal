#pragma once

// The pieces of a LIVE tool row (a ToolExecutionState, not a persisted
// ChatRow) that ToolActivityOf hands the chat view's live block and the
// running-tools panel -- the two used to derive each piece separately. The
// status and timing are theirs to derive from ToolActivity's running/failed
// and duration: a row exists only from its start event, so not running
// means finished.

#include <string>

#include "minimal/client/sdk/chat_model.hpp"
#include "minimal/client/state.hpp"

namespace minimal::client {

inline std::string LiveToolName(const ToolExecutionState& tool) {
    return tool.tool_name.empty() ? std::string("tool") : tool.tool_name;
}

// The wire summary when one came (a background bash row's command), else the
// client's own summary of the call's input -- the usual case: summary is
// empty on the wire. One line either way: text() draws a single row whatever
// newlines the source carried.
inline std::string LiveToolSummary(const ToolExecutionState& tool) {
    return (tool.summary.has_value() && !tool.summary->empty())
               ? OneLineSummary(*tool.summary)
               : SummarizeToolInput(*tool.input);
}

}  // namespace minimal::client
