#pragma once

// A user's display title for a run group, as both ends check it: the CLI
// before it dials a server (a bad title is a usage error, exit 64), the server
// on every request that sets one. One function, so the two cannot disagree.

#include <optional>
#include <string>
#include <string_view>

#include "minimal/common/policy.hpp"
#include "minimal/common/utf8.hpp"

namespace minimal::common {

// `title` trimmed of surrounding ASCII whitespace -- a trailing newline from
// a shell substitution included -- or nullopt with `error` set: a control
// character left inside (a title is shown in one list row) or more than
// kGroupTitleMaxChars code points. "" is a valid title -- it clears one.
inline std::optional<std::string> NormalizeGroupTitle(std::string_view title,
                                                      std::string& error) {
    std::size_t begin = 0;
    std::size_t end = title.size();
    while (begin < end && IsAsciiSpace(title[begin])) ++begin;
    while (end > begin && IsAsciiSpace(title[end - 1])) --end;
    std::string trimmed(title.substr(begin, end - begin));
    for (const char c : trimmed) {
        const auto byte = static_cast<unsigned char>(c);
        // C0 and DEL; bytes >= 0x80 are UTF-8, not controls.
        if (byte < 0x20 || byte == 0x7F) {  // NOLINT(readability-magic-numbers): ASCII
            error = "a group title is one line of text: no control characters";
            return std::nullopt;
        }
    }
    // Checked here, not left to the server's proto parser, which refuses
    // the whole message; and before the count, which assumes well-formed
    // text.
    if (ScrubUtf8(trimmed) != trimmed) {
        error = "a group title must be valid UTF-8 text";
        return std::nullopt;
    }
    if (CountCodePoints(trimmed) > kGroupTitleMaxChars) {
        // std::string first, not `"..." + std::to_string(...)`: GCC 13 reads that
        // one's buffer copy as out of bounds (-Warray-bounds) in the tests' PCH.
        error = std::string("a group title is at most ") + std::to_string(kGroupTitleMaxChars) +
                " characters";
        return std::nullopt;
    }
    return trimmed;
}

}  // namespace minimal::common
