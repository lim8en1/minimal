#pragma once

// UTF-8 helpers for text that reaches a model, a terminal or a proto3
// string: a byte cut could split a multi-byte sequence and render U+FFFD (or
// fail a proto parse). Shared by server, client and plugins.
//
// The ONE home of UTF-8's bit layout (RFC 3629, Unicode Table 3-7): code
// elsewhere asks these helpers instead of masking bytes itself.

#include <algorithm>
#include <cctype>
#include <cstddef>
#include <string>
#include <string_view>

// NOLINTBEGIN(readability-magic-numbers) -- the encoding's own constants.

namespace minimal::common {

// The last Unicode code point.
inline constexpr char32_t kMaxCodePoint = U'\U0010FFFF';

// U+FEFF BYTE ORDER MARK, encoded: what a UTF-8 stream may start with.
inline constexpr std::string_view kUtf8Bom = "\xEF\xBB\xBF";

// U+FFFD REPLACEMENT CHARACTER, encoded.
inline constexpr std::string_view kUtf8Replacement = "\xEF\xBF\xBD";

// A 7-bit ASCII byte: never part of a multi-byte sequence, so byte-wise
// classification (isspace, isalnum) is safe on it and only on it.
inline bool IsAscii(char c) { return static_cast<unsigned char>(c) < 0x80; }

// ASCII whitespace only: a multi-byte sequence's bytes are never treated as
// spaces, so trimming or splitting on this never cuts a character.
inline bool IsAsciiSpace(char c) {
    return IsAscii(c) && std::isspace(static_cast<unsigned char>(c)) != 0;
}

// A continuation byte (10xxxxxx): never the start of a character.
inline bool IsUtf8Continuation(char c) {
    return (static_cast<unsigned char>(c) & 0xC0) == 0x80;
}

// The sequence length a lead byte announces (1..4), by bit pattern alone; 0
// for a byte that cannot lead (a continuation byte, F8..FF). Says nothing
// about whether the continuation bytes are there or well-formed.
inline std::size_t Utf8LeadLength(char lead) {
    const unsigned char c = static_cast<unsigned char>(lead);
    if (c < 0x80) return 1;
    if ((c & 0xE0) == 0xC0) return 2;
    if ((c & 0xF0) == 0xE0) return 3;
    if ((c & 0xF8) == 0xF0) return 4;
    return 0;
}

// Code points in `text`, counting each byte that is not a continuation byte.
inline std::size_t CountCodePoints(std::string_view text) {
    std::size_t count = 0;
    for (const char c : text) {
        if (!IsUtf8Continuation(c)) ++count;
    }
    return count;
}

// Appends the UTF-8 encoding of `cp`. A surrogate or a value past U+10FFFF
// has no encoding: nothing is appended and false is returned, so the caller
// decides between dropping it and keeping its source text.
inline bool AppendUtf8(std::string& out, char32_t cp) {
    if ((cp >= 0xD800 && cp <= 0xDFFF) || cp > kMaxCodePoint) return false;
    if (cp < 0x80) {
        out += static_cast<char>(cp);
    } else if (cp < 0x800) {
        out += static_cast<char>(0xC0 | (cp >> 6));
        out += static_cast<char>(0x80 | (cp & 0x3F));
    } else if (cp < 0x10000) {
        out += static_cast<char>(0xE0 | (cp >> 12));
        out += static_cast<char>(0x80 | ((cp >> 6) & 0x3F));
        out += static_cast<char>(0x80 | (cp & 0x3F));
    } else {
        out += static_cast<char>(0xF0 | (cp >> 18));
        out += static_cast<char>(0x80 | ((cp >> 12) & 0x3F));
        out += static_cast<char>(0x80 | ((cp >> 6) & 0x3F));
        out += static_cast<char>(0x80 | (cp & 0x3F));
    }
    return true;
}

// Decodes the code point at text[i] and advances i past it. LENIENT, for
// measuring and display: a bad lead, a truncated sequence or a
// non-continuation tail consumes one byte as U+FFFD, so a walk always
// terminates and never over-reads. Overlong forms and encoded surrogates are
// NOT rejected -- use ScrubUtf8 where validity matters.
inline char32_t Utf8Decode(std::string_view text, std::size_t& i) {
    const std::size_t length = Utf8LeadLength(text[i]);
    if (length == 0 || i + length > text.size()) {
        ++i;
        return U'�';
    }
    const unsigned char lead = static_cast<unsigned char>(text[i]);
    char32_t cp = length == 1 ? lead : lead & (0x7F >> length);
    for (std::size_t k = 1; k < length; ++k) {
        if (!IsUtf8Continuation(text[i + k])) {
            ++i;
            return U'�';
        }
        cp = (cp << 6) | (static_cast<unsigned char>(text[i + k]) & 0x3F);
    }
    i += length;
    return cp;
}


// The largest index <= pos that does not split a character, for cutting the
// END of a kept head. Walks back at most 3 continuation bytes (the longest a
// well-formed sequence has); past that the text is malformed and `pos` stands.
// The lead found must announce a sequence reaching `pos`: otherwise the
// continuation at `pos` is stray, already a boundary, and stepping back
// would drop the whole character before it ("a\x80" cut at 1 gave "").
inline std::size_t Utf8FloorToBoundary(std::string_view text, std::size_t pos) {
    if (pos >= text.size()) return text.size();
    for (std::size_t back = 0; back <= 3 && back <= pos; ++back) {
        if (!IsUtf8Continuation(text[pos - back])) {
            return Utf8LeadLength(text[pos - back]) > back ? pos - back : pos;
        }
    }
    return pos;
}

// The smallest index >= pos that does not split a character, for cutting the
// START of a kept tail. Same 3-byte bound as the floor. A lead behind `pos`
// whose sequence reaches it bounds the walk at that sequence's end: stray
// continuation bytes after it are no part of it, and walking on through them
// stopped inside the character ("\xF0\x9F\x98\x80\x80" cut at 1 gave 1).
inline std::size_t Utf8CeilToBoundary(std::string_view text, std::size_t pos) {
    if (pos >= text.size()) return text.size();  // and pos + 4 cannot wrap below
    std::size_t end = pos + 4;  // no lead covers pos: the plain 3-byte walk
    if (pos < text.size() && IsUtf8Continuation(text[pos])) {
        for (std::size_t back = 1; back <= 3 && back <= pos; ++back) {
            if (IsUtf8Continuation(text[pos - back])) continue;
            const std::size_t length = Utf8LeadLength(text[pos - back]);
            if (length > back) end = pos - back + length;
            break;
        }
    }
    for (std::size_t at = pos; at < end; ++at) {
        if (at >= text.size()) return text.size();
        if (!IsUtf8Continuation(text[at])) return at;
    }
    return end == pos + 4 ? pos : end;
}

// At most `max_bytes`, never ending mid-character: a sequence straddling the
// limit is dropped whole.
inline std::string TruncateUtf8Bytes(std::string_view text, std::size_t max_bytes) {
    return std::string(text.substr(0, Utf8FloorToBoundary(text, max_bytes)));
}

// The first `max_chars` code points. Walks as Utf8Decode does: a byte that
// does not start a complete sequence counts as one character on its own, so
// malformed input still terminates, never over-reads, and a bad lead byte
// never swallows the valid character after it (and with it a cut through
// that character's bytes).
inline std::string TruncateCodePoints(std::string_view text, std::size_t max_chars) {
    std::size_t chars = 0, i = 0;
    while (i < text.size() && chars < max_chars) {
        Utf8Decode(text, i);
        ++chars;
    }
    return std::string(text.substr(0, i));
}

namespace utf8_detail {

// The well-formed sequence starting at text[i] (Unicode Table 3-7: no
// overlong forms, no surrogates, nothing above U+10FFFF). Returns its length
// (1..4), or 0 when ill-formed; then `prefix` is how many bytes formed a valid
// prefix (the maximal subpart one U+FFFD replaces) and `cut` whether that
// prefix was cut by the end of the text rather than by a bad byte.
inline std::size_t SequenceAt(std::string_view text, std::size_t i, std::size_t& prefix,
                              bool& cut) {
    prefix = 1;
    cut = false;
    const unsigned char c = static_cast<unsigned char>(text[i]);
    if (c < 0x80) return 1;
    std::size_t len = 0;
    unsigned char lo = 0x80, hi = 0xBF;   // the second byte's range
    if (c >= 0xC2 && c <= 0xDF) {
        len = 2;
    } else if (c == 0xE0) {
        len = 3, lo = 0xA0;
    } else if ((c >= 0xE1 && c <= 0xEC) || c == 0xEE || c == 0xEF) {
        len = 3;
    } else if (c == 0xED) {
        len = 3, hi = 0x9F;
    } else if (c == 0xF0) {
        len = 4, lo = 0x90;
    } else if (c >= 0xF1 && c <= 0xF3) {
        len = 4;
    } else if (c == 0xF4) {
        len = 4, hi = 0x8F;
    } else {
        return 0;   // a continuation byte, C0/C1, or F5..FF
    }
    for (std::size_t k = 1; k < len; ++k) {
        if (i + k >= text.size()) {
            cut = true;
            return 0;
        }
        const unsigned char b = static_cast<unsigned char>(text[i + k]);
        if (b < (k == 1 ? lo : 0x80) || b > (k == 1 ? hi : 0xBF)) return 0;
        prefix = k + 1;
    }
    return len;
}

}  // namespace utf8_detail

// Valid UTF-8, for text headed into a proto3 `string` field (which a peer's
// parser rejects outright when ill-formed -- the whole message is lost). Each
// ill-formed subsequence becomes one U+FFFD; valid input comes back unchanged.
inline std::string ScrubUtf8(std::string_view text) {
    std::string out;
    out.reserve(text.size());
    std::size_t i = 0;
    while (i < text.size()) {
        std::size_t prefix = 0;
        bool cut = false;
        if (const std::size_t n = utf8_detail::SequenceAt(text, i, prefix, cut)) {
            out.append(text.substr(i, n));
            i += n;
        } else {
            out.append(kUtf8Replacement);
            i += prefix;
        }
    }
    return out;
}

// A C0 control, DEL or a C1 control (U+0080..U+009F: U+009B is a
// one-character CSI to some terminals): what must not reach a terminal raw.
inline bool IsControlCodePoint(char32_t cp) {
    // NOLINTNEXTLINE(readability-magic-numbers) -- the C0, DEL and C1 ranges
    return cp < 0x20 || (cp >= 0x7f && cp <= 0x9f);
}

// Untrusted text safe to draw: every control code point (IsControlCodePoint)
// a space -- a newline kept when `keep_newlines`, else it too is folded, so
// the text stays on one line -- and ill-formed UTF-8 U+FFFD rather than raw
// bytes (an encoded surrogate, an overlong form or a value past U+10FFFF
// included), one per ill-formed subsequence as in ScrubUtf8. Checked before
// decoding: the lenient decoder reads an overlong "\xC0\xAF" as '/'.
inline std::string FoldControls(std::string_view text, bool keep_newlines = false) {
    std::string out;
    out.reserve(text.size());
    std::size_t i = 0;
    while (i < text.size()) {
        std::size_t prefix = 0;
        bool cut = false;
        if (utf8_detail::SequenceAt(text, i, prefix, cut) == 0) {
            out.append(kUtf8Replacement);
            i += prefix;
            continue;
        }
        const char32_t cp = Utf8Decode(text, i);
        const bool fold = IsControlCodePoint(cp) && !(keep_newlines && cp == U'\n');
        AppendUtf8(out, fold ? U' ' : cp);
    }
    return out;
}

// How many trailing bytes are the start of a character the text was cut in
// the middle of (0..3): what a chunked stream holds back for its next chunk,
// so a character split between two reads is not turned into U+FFFD.
inline std::size_t IncompleteUtf8Tail(std::string_view text) {
    const std::size_t floor = text.size() > 3 ? text.size() - 3 : 0;
    for (std::size_t start = text.size(); start-- > floor;) {
        if (IsUtf8Continuation(text[start])) continue;   // keep looking for its lead
        std::size_t prefix = 0;
        bool cut = false;
        utf8_detail::SequenceAt(text, start, prefix, cut);
        return cut && prefix == text.size() - start ? text.size() - start : 0;
    }
    return 0;
}

}  // namespace minimal::common

// NOLINTEND(readability-magic-numbers)
