#include "minimal/agent/session_naming.hpp"
#include "minimal/common/utf8.hpp"
#include "minimal/agent/policy.hpp"

#include <cctype>

namespace minimal::agent {
namespace {

// ASCII-only whitespace is what keeps this from splitting a UTF-8 sequence:
// isspace() is locale-dependent above ASCII -- under a Latin-1 locale 0xA0 is
// a space, so an unguarded call would delete bytes out of the middle of a
// character. The server never calls setlocale today; this makes that not
// matter. The other ASCII control bytes (ESC, NUL, DEL, ...) count as
// whitespace too: a tab label is printed, and an escape sequence in it would
// drive the client's terminal.
bool IsAsciiControl(char c) {
    return common::IsAscii(c) && common::IsControlCodePoint(static_cast<unsigned char>(c));
}

std::string CollapseWhitespace(std::string_view text) {
    std::string out;
    bool pending_space = false;
    for (const char c : text) {
        if (common::IsAsciiSpace(c) || IsAsciiControl(c)) {
            pending_space = true;
        } else {
            if (!out.empty() && pending_space) out += ' ';
            pending_space = false;
            out += c;
        }
    }
    return out;
}

}  // namespace

std::string DefaultSessionName(std::string_view text) {
    std::string name =
        common::TruncateCodePoints(CollapseWhitespace(text), kDefaultSessionNameMaxChars);
    // The cut can land just after a collapsed space.
    if (!name.empty() && name.back() == ' ') name.pop_back();
    return name;
}

}  // namespace minimal::agent
