#pragma once

// `minimal run --output-format jsonl`: one JSON object per ServerEvent, one per
// line. Every line has "type" and "session_id"; the rest is the event's own
// fields, named as in the proto (enums by their proto names) -- except a
// plugin's stop, whose plugin and code are one derived field, "stop_code":
// "<plugin>.<code>" (QualifiedStopCode), on the error and turn_completed
// lines, and turn_completed's result_json and result_failure, carried as
// "result" (parsed, in band) and "failure". Not every proto field is carried:
// among those left out are a prompt's options, detail, preview and grants,
// and a command's display and view hint. A ServerEvent
// kind this build does not know yet prints as {"type": "event"}, so a newer
// server never breaks the stream. The line before the first event,
// {"type": "session_created"}, is the headless client's own (headless.cpp).
// A /command that needs no session, run without --resume, creates none: its
// run prints only its command_result line, with an empty session_id (unless
// the command list could not be read, when it runs in a new session).
//
// The stream is for scripts: what the client receives, it prints -- token
// usage per turn (turn_completed.usage) and per provider round
// (stream usage), tool inputs and results, the session's model and preset.

#include <string>

#include <nlohmann/json.hpp>

#include "minimal/v1/fwd.hpp"

namespace minimal::client {

nlohmann::json ServerEventToJsonLine(const v1::ServerEvent& event);

// A plugin's stop as scripts match it: "<plugin>.<code>", or "<plugin>" when
// the plugin gave no code; "" when no plugin stopped anything. The jsonl
// `stop_code` field and text mode's `[stopped ...]` line.
std::string QualifiedStopCode(const std::string& plugin, const std::string& code);

}  // namespace minimal::client
