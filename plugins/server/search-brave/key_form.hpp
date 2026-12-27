#pragma once

#include <algorithm>
#include <string_view>

namespace minimal::search_brave {

inline constexpr unsigned char kAsciiDelete = 0x7F;  // NOLINT(readability-magic-numbers): ASCII DEL

// Whether `key` can go out as the X-Subscription-Token header's value: no
// whitespace and no control byte (a CR or LF would end the header). One
// rule for both ends: the importer refuses such a key before it replaces a
// working `brave` secret, and the backend refuses it per search.
inline bool HeaderSafeKey(std::string_view key) {
    return std::none_of(key.begin(), key.end(),
                        [](unsigned char c) { return c <= ' ' || c == kAsciiDelete; });
}

}  // namespace minimal::search_brave
