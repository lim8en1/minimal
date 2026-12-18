#pragma once

// `minimal -p --output-format jsonl`: one JSON object per ServerEvent, one per
// line. Every line has "type" and "session_id"; the rest is the event's own
// fields, named as in the proto (enums by their proto names). A ServerEvent
// kind this build does not know yet prints as {"type": "event"}, so a newer
// server never breaks the stream. The line before the first event,
// {"type": "session_created"}, is the headless client's own (headless.cpp).
//
// The stream is for scripts: what the client receives, it prints -- token
// usage per turn (turn_completed.usage) and per provider round
// (stream usage), tool inputs and results, the session's model and preset.

#include <nlohmann/json.hpp>

#include "minimal/v1/session_service.pb.h"

namespace minimal::client {

nlohmann::json ServerEventToJsonLine(const v1::ServerEvent& event);

}  // namespace minimal::client
