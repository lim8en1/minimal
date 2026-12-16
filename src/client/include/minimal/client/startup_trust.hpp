#pragma once

// The TUI's startup question: "trust this directory?", asked when the server
// has no answer recorded for the project the TUI starts in (the `trust`
// endpoint, PluginCall("trust", ...)). Answers: yes (trust it), no (record a
// no, so it is not asked again), quit (exit, nothing recorded). Escape
// leaves it undecided -- asked again next start. Never asked headless.

#include <optional>
#include <string>
#include <string_view>
#include <vector>

namespace minimal::client {

inline const std::vector<std::string>& TrustOptions() {
    static const std::vector<std::string> options = {"yes", "no", "quit"};
    return options;
}

struct TrustQuestion {
    std::string root;  // the git root the answer covers
    std::string title;
    std::string detail;
};

// From a `status` answer: the question to ask, or nullopt when there is
// nothing to ask (an answer recorded, a mode other than "trusted", no
// project directory, or an answer that does not parse).
std::optional<TrustQuestion> TrustQuestionFrom(std::string_view status_json);

}  // namespace minimal::client
