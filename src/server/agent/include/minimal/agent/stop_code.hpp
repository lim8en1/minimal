#pragma once

// STOP CODES: the machine-readable half of a plugin stopping a turn (a round
// gate's refusal, a stream or round guard's stop; StopReason::Guarded). The
// reason is prose for a person and may change wording; the code is a short
// id the PLUGIN owns and keeps stable -- what a script branches on ("the
// group's budget ran out" versus "the model looped"). Core never interprets
// one: it checks the shape, carries it with the plugin's name to the client
// (ErrorEvent.plugin/code, TurnCompletedEvent.stop_plugin/stop_code), and a
// client qualifies it as "<plugin>.<code>" (`minimal run`'s `[stopped ...]`
// line and jsonl `stop_code`).

#include <string>
#include <string_view>

#include "minimal/common/logger.hpp"

namespace minimal::agent {

// [a-z0-9_]+, at most kMaxStopCodeChars: an id, never prose.
bool IsValidStopCode(std::string_view code);

// `code` when it is "" or valid; otherwise "" and a warning naming the plugin
// -- a malformed code is the plugin's bug, and the stop itself still stands.
std::string CheckedStopCode(const std::string& plugin, const std::string& code,
                            common::Logger& logger);

}  // namespace minimal::agent
