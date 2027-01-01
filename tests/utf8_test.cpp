// Utf8ColumnWidth/TruncateUtf8Columns (src/client/include/minimal/client/sdk/utf8.hpp):
// DISPLAY-COLUMN measurement and ellipsis truncation. Originally added because
// tab_bar.cpp and status_bar.cpp budgeted/truncated labels by raw UTF-8 BYTE
// length (std::string::size()), which over-counts every non-ASCII character
// 2-4x and can cut a multi-byte sequence in half; then corrected from
// codepoint counting to column counting, because CJK/emoji are 2 terminal
// columns each and codepoint counting under-measured those labels 2x.

#include <catch2/catch_test_macros.hpp>

#include "minimal/client/sdk/utf8.hpp"

using minimal::client::StripControlChars;
using minimal::client::TruncateUtf8Columns;
using minimal::client::Utf8ColumnWidth;
using minimal::client::Utf8PopGrapheme;

TEST_CASE("Utf8ColumnWidth counts display columns, not bytes or codepoints", "[utf8]") {
    CHECK(Utf8ColumnWidth("") == 0);
    CHECK(Utf8ColumnWidth("hello") == 5);
    // Each of these is one 3-byte CJK codepoint that occupies TWO columns:
    // byte length would be 9, codepoint count would be 3.
    CHECK(Utf8ColumnWidth("\xE6\x97\xA5\xE6\x9C\xAC\xE8\xAA\x9E") == 6);
    // Combining marks occupy no column of their own.
    CHECK(Utf8ColumnWidth("e\xCC\x81") == 1);  // e + U+0301 COMBINING ACUTE
}

TEST_CASE("TruncateUtf8Columns is a no-op under the limit", "[utf8]") {
    CHECK(TruncateUtf8Columns("hello", 10) == "hello");
    CHECK(TruncateUtf8Columns("hello", 5) == "hello");
}

TEST_CASE("TruncateUtf8Columns truncates and appends an ellipsis", "[utf8]") {
    const std::string result = TruncateUtf8Columns("hello world", 5);
    CHECK(Utf8ColumnWidth(result) == 5);
    CHECK(result == "hell\xE2\x80\xA6");  // 4 kept chars + ellipsis = 5 columns
}

TEST_CASE("TruncateUtf8Columns never splits a codepoint", "[utf8]") {
    // Three CJK codepoints, 2 columns each. Budget 2 reserves one column for
    // the ellipsis (keep = 1), so the first codepoint (2 columns) does NOT
    // fit: nothing is kept and the result is the ellipsis alone -- a wide
    // character is never half-kept.
    const std::string text = "\xE6\x97\xA5\xE6\x9C\xAC\xE8\xAA\x9E";
    const std::string result = TruncateUtf8Columns(text, 2);
    CHECK(result == "\xE2\x80\xA6");

    // Budget 4 (keep = 3): the first codepoint fits, the second does not.
    const std::string one = TruncateUtf8Columns(text, 4);
    CHECK(one == "\xE6\x97\xA5\xE2\x80\xA6");  // first codepoint + ellipsis
    CHECK(Utf8ColumnWidth(one) == 3);
}

TEST_CASE("TruncateUtf8Columns at budget 0 returns empty", "[utf8]") {
    CHECK(TruncateUtf8Columns("hello", 0) == "");
}

TEST_CASE("TruncateUtf8Columns at budget 1 returns only the ellipsis", "[utf8]") {
    CHECK(TruncateUtf8Columns("hello", 1) == "\xE2\x80\xA6");
}

// The bug: the loop checked whether the codepoint NEWLY EXPOSED after a pop
// is glue, when a variation selector or combining mark is glue for the
// codepoint BEFORE it -- so it stopped one codepoint too early every time,
// leaving the base character behind.
TEST_CASE("Utf8PopGrapheme removes a variation-selector-glued emoji as one unit",
          "[utf8]") {
    // 'x' + U+2764 HEAVY BLACK HEART + U+FE0F VARIATION SELECTOR-16.
    const std::string heart_vs16 = "x\xE2\x9D\xA4\xEF\xB8\x8F";
    CHECK(Utf8PopGrapheme(heart_vs16) == "x");
}

TEST_CASE("Utf8PopGrapheme removes a combining-mark-glued character as one unit",
          "[utf8]") {
    // 'x' + 'e' + U+0301 COMBINING ACUTE ACCENT (decomposed "xé").
    const std::string e_acute = "xe\xCC\x81";
    CHECK(Utf8PopGrapheme(e_acute) == "x");
}

TEST_CASE("Utf8PopGrapheme removes a ZWJ-joined emoji sequence as one unit", "[utf8]") {
    // man U+1F468, ZWJ U+200D, woman U+1F469, ZWJ U+200D, girl U+1F467 -- a
    // 3-person family emoji, one grapheme cluster.
    const std::string family =
        "\xF0\x9F\x91\xA8\xE2\x80\x8D\xF0\x9F\x91\xA9\xE2\x80\x8D\xF0\x9F\x91\xA7";
    CHECK(Utf8PopGrapheme(family) == "");
}

// An untrusted display string (a server-titler-generated session name, e.g.)
// must never carry a raw ESC or newline into a terminal write: either breaks
// a table's layout or, for ESC specifically, is a terminal escape-sequence
// injection.
TEST_CASE("StripControlChars drops C0/C1 controls and DEL, keeps everything else",
          "[utf8]") {
    CHECK(StripControlChars("hello") == "hello");
    CHECK(StripControlChars("hello\x1bworld") == "helloworld");   // ESC
    CHECK(StripControlChars("line1\nline2") == "line1line2");     // newline
    // Bidi overrides and isolates reorder what is shown: dropped.
    CHECK(StripControlChars("ab\xE2\x80\xAE" "cd\xE2\x81\xA9") == "abcd");
    // Each range's ends, the marks, and the neighbours that stay.
    CHECK(StripControlChars("\xE2\x80\xAA" "a\xE2\x81\xA6" "b\xD8\x9C" "c\xE2\x80\x8E"
                            "d\xE2\x80\x8F") == "abcd");
    CHECK(StripControlChars("\xE2\x80\xA9" "\xE2\x80\xAF" "\xE2\x81\xA5" "\xE2\x81\xAA") ==
          "\xE2\x80\xA9" "\xE2\x80\xAF" "\xE2\x81\xA5" "\xE2\x81\xAA");
    CHECK(StripControlChars("a\x7f" "b") == "ab");                 // DEL
    CHECK(StripControlChars("a\xC2\x80" "b") == "ab");             // C1 control U+0080
    // A raw C1 byte is no UTF-8: copied as is it was CSI to an 8-bit terminal.
    CHECK(StripControlChars("a\x9B" "2J") == "a\xEF\xBF\xBD" "2J");
    CHECK(StripControlChars("\xEF\xBF\xBD") == "\xEF\xBF\xBD");    // a real U+FFFD stays
    // Wide/multi-byte text untouched.
    CHECK(StripControlChars("\xE6\x97\xA5\x1b\xE6\x9C\xAC") == "\xE6\x97\xA5\xE6\x9C\xAC");
}

// A raw Latin-1 paste (or any other byte-broken prompt) must degrade to the
// replacement character client-side instead of aborting the turn with a
// confusing server-side INTERNAL error over invalid UTF-8.
TEST_CASE("an argv prompt is scrubbed to valid UTF-8, overlongs and surrogates included",
          "[utf8]") {
    using minimal::common::ScrubUtf8;
    CHECK(ScrubUtf8("hello") == "hello");
    // 0xE9 alone ('é' in Latin-1) is not a valid UTF-8 lead byte for a
    // 1-byte sequence and has no continuation byte following -- malformed.
    CHECK(ScrubUtf8("caf\xE9") == "caf\xEF\xBF\xBD");
    // Already-valid multi-byte text passes through byte-identical.
    const std::string valid = "\xE6\x97\xA5\xE6\x9C\xAC";
    CHECK(ScrubUtf8(valid) == valid);
    // Regression: the client's own SanitizeUtf8 used the lenient decoder and
    // passed an encoded surrogate and an overlong NUL through, which the
    // server's proto parser then refused.
    CHECK(ScrubUtf8("\xED\xA0\x80").find("\xED\xA0\x80") == std::string::npos);
    CHECK(ScrubUtf8("\xC0\x80").find("\xC0\x80") == std::string::npos);
}

TEST_CASE("Utf8CharColumnWidth follows the renderer's table, emoji planes included",
          "[utf8][regression]") {
    using minimal::client::Utf8CharColumnWidth;
    // The old hand-kept ranges missed the transport block: a rocket measured
    // 1 column while FTXUI drew 2, so the prompt caret drifted after one.
    CHECK(Utf8CharColumnWidth(U'\U0001F680') == 2);
    CHECK(Utf8CharColumnWidth(U'中') == 2);   // CJK, unchanged
    CHECK(Utf8CharColumnWidth(U'a') == 1);
    CHECK(Utf8CharColumnWidth(U'́') == 0);   // combining acute
}

TEST_CASE("Utf8PopGrapheme removes a skin-toned emoji and a keycap as one unit", "[utf8]") {
    // U+1F44D THUMBS UP + U+1F3FD MEDIUM SKIN TONE.
    CHECK(minimal::client::Utf8PopGrapheme("x\xF0\x9F\x91\x8D\xF0\x9F\x8F\xBD") == "x");
    // 1 + U+FE0F + U+20E3 COMBINING ENCLOSING KEYCAP.
    CHECK(minimal::client::Utf8PopGrapheme("x1\xEF\xB8\x8F\xE2\x83\xA3") == "x");
}

TEST_CASE("ExpandTabs counts a wide character's two columns toward the stop", "[utf8]") {
    using minimal::client::ExpandTabs;
    using minimal::client::kTabStopColumns;
    // One CJK character (two columns), then a tab: padded to the stop.
    const std::string expanded = ExpandTabs("\xE6\x97\xA5\tx");
    CHECK(expanded == "\xE6\x97\xA5" + std::string(kTabStopColumns - 2, ' ') + "x");
    CHECK(ExpandTabs("ab\tx") == "ab" + std::string(kTabStopColumns - 2, ' ') + "x");
}
