#pragma once

// peek's "format": "text": a watched session's events as the lines a person
// reads -- the assistant's words, and a bracketed note for what is not words
// (a late join, a subagent, an error). Every payload is whole lines, so
// `minimal plugin subscribe` prints them as they are.

#include <string>
#include <vector>

#include <nlohmann/json.hpp>

namespace minimal::peek {

class TextFormatter {
public:
    // One event (core.session_events' JSON) in; the lines it completes out,
    // each ending in a newline. Text that does not end a line yet is held.
    std::vector<std::string> Feed(const nlohmann::json& event);
    // What is held, as a last line (turn end, session end). Empty if nothing.
    std::vector<std::string> Flush();

private:
    std::string partial_;
};

}  // namespace minimal::peek
