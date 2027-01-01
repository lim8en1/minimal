// minimal/common/utf8.hpp: the scrub that keeps proto3 string fields
// parseable, and the tail hold-back that keeps a character split between two
// reads intact.

#include <catch2/catch_test_macros.hpp>

#include <string>

#include "minimal/common/group_title.hpp"
#include "minimal/common/utf8.hpp"

using minimal::common::IncompleteUtf8Tail;
using minimal::common::ScrubUtf8;
using minimal::common::TruncateCodePoints;

namespace {
const std::string kReplacement = "\xEF\xBF\xBD";
}  // namespace

TEST_CASE("ScrubUtf8 keeps valid text unchanged", "[utf8]") {
    const std::string text = "plain, caf\xC3\xA9, \xE2\x82\xAC, \xF0\x9F\x98\x80";
    CHECK(ScrubUtf8(text) == text);
    CHECK(ScrubUtf8("").empty());
}

TEST_CASE("ScrubUtf8 replaces each ill-formed subsequence once", "[utf8]") {
    CHECK(ScrubUtf8("a\xFF" "b") == "a" + kReplacement + "b");            // never valid
    CHECK(ScrubUtf8("a\x80" "b") == "a" + kReplacement + "b");            // stray continuation
    CHECK(ScrubUtf8("\xE9t\xE9") == kReplacement + "t" + kReplacement);   // Latin-1
    CHECK(ScrubUtf8("\xC0\xAF") == kReplacement + kReplacement);          // overlong
    CHECK(ScrubUtf8("\xED\xA0\x80") == kReplacement + kReplacement + kReplacement);   // surrogate
    CHECK(ScrubUtf8("\xE2\x82" "x") == kReplacement + "x");               // truncated: one U+FFFD
    CHECK(ScrubUtf8("x\xF0\x9F\x98") == "x" + kReplacement);              // cut at the end
}

TEST_CASE("IncompleteUtf8Tail holds back only a character cut by the end", "[utf8]") {
    CHECK(IncompleteUtf8Tail("abc") == 0);
    CHECK(IncompleteUtf8Tail("ab\xE2\x82\xAC") == 0);   // complete
    CHECK(IncompleteUtf8Tail("ab\xE2") == 1);
    CHECK(IncompleteUtf8Tail("ab\xE2\x82") == 2);
    CHECK(IncompleteUtf8Tail("\xF0\x9F\x98") == 3);
    CHECK(IncompleteUtf8Tail("ab\xFF") == 0);            // not a prefix of anything: scrubbed instead
    CHECK(IncompleteUtf8Tail("ab\xE2x") == 0);           // broken, not cut

    // Two chunks of one euro sign reassemble to the character, not U+FFFD.
    std::string first = "price \xE2\x82";
    const std::size_t tail = IncompleteUtf8Tail(first);
    std::string pending = first.substr(first.size() - tail);
    first.erase(first.size() - tail);
    CHECK(ScrubUtf8(first) == "price ");
    CHECK(ScrubUtf8(pending + "\xAC" "5") == "\xE2\x82\xAC" "5");
}

TEST_CASE("Utf8FloorToBoundary and Utf8CeilToBoundary never split a character", "[utf8]") {
    using minimal::common::Utf8CeilToBoundary;
    using minimal::common::Utf8FloorToBoundary;
    // "a" + U+1F600 (4 bytes, indices 1..4) + "b"
    const std::string text = "a\xF0\x9F\x98\x80" "b";
    CHECK(Utf8FloorToBoundary(text, 0) == 0);
    CHECK(Utf8FloorToBoundary(text, 1) == 1);
    for (std::size_t inside = 2; inside <= 4; ++inside) {
        CHECK(Utf8FloorToBoundary(text, inside) == 1);
        CHECK(Utf8CeilToBoundary(text, inside) == 5);
    }
    CHECK(Utf8CeilToBoundary(text, 5) == 5);
    CHECK(Utf8FloorToBoundary(text, 99) == text.size());
    CHECK(Utf8CeilToBoundary(text, 99) == text.size());
    // Past the end, even where pos + 4 would wrap: clamped to the size.
    CHECK(Utf8CeilToBoundary(text, std::string_view::npos - 1) == text.size());
}

TEST_CASE("the boundary walks are bounded on malformed runs of continuation bytes", "[utf8]") {
    using minimal::common::Utf8CeilToBoundary;
    using minimal::common::Utf8FloorToBoundary;
    // Longer than any well-formed sequence: the cut stands instead of the
    // walk eating an arbitrary amount of binary junk.
    const std::string junk(16, '\x80');
    CHECK(Utf8FloorToBoundary(junk, 10) == 10);
    CHECK(Utf8CeilToBoundary(junk, 5) == 5);
}

TEST_CASE("a tail cut inside a character ends at that character, whatever strays follow",
          "[utf8][regression]") {
    using minimal::common::Utf8CeilToBoundary;
    // The walk looked only at the next four bytes for a lead: a stray
    // continuation after the character made them all continuations, and
    // the cut stood inside it, so the kept tail began mid-character.
    CHECK(Utf8CeilToBoundary("\xF0\x9F\x98\x80\x80", 1) == 4);
    CHECK(Utf8CeilToBoundary("\xE2\x82\xAC\x80\x80", 1) == 3);
    CHECK(Utf8CeilToBoundary("\xE2\x82\xAC\x80\x80", 2) == 3);
    // A sequence cut short by the next character ends where that one starts.
    CHECK(Utf8CeilToBoundary("\xF0\x9F" "b", 1) == 2);
    // A stray byte after a whole character is walked past as before.
    CHECK(Utf8CeilToBoundary("a\x80\x80" "b", 1) == 3);
}

TEST_CASE("a cut on a stray continuation byte keeps the character before it",
          "[utf8][regression]") {
    using minimal::common::TruncateUtf8Bytes;
    using minimal::common::Utf8FloorToBoundary;
    // The walk stepped back to the previous lead without asking whether its
    // sequence reached the cut, so a whole valid character was dropped.
    CHECK(TruncateUtf8Bytes("a\x80", 1) == "a");
    CHECK(TruncateUtf8Bytes("abc\x80\x80", 4) == "abc\x80");
    // A two-byte character followed by a stray byte: the character is whole.
    CHECK(Utf8FloorToBoundary("\xC3\xA9\x80", 2) == 2);
    // A lead whose sequence does reach the cut still pulls it back.
    CHECK(Utf8FloorToBoundary("x\xE2\x82\xAC", 3) == 1);
}

TEST_CASE("truncating valid multi-byte text keeps whole characters only", "[utf8]") {
    // Moved from the headless suite, which only ever called the helper.
    using minimal::common::TruncateUtf8Bytes;
    const std::string emoji = "\xf0\x9f\x99\x82";  // 4 bytes
    std::string text;
    for (int i = 0; i < 20; ++i) text += emoji;  // 80 bytes
    CHECK(TruncateUtf8Bytes(text, 60) == text.substr(0, 60));  // 15 whole emoji
    CHECK(TruncateUtf8Bytes(text, 62) == text.substr(0, 60));  // not half of the 16th
    CHECK(TruncateUtf8Bytes(emoji + emoji, 6) == emoji);
    CHECK(TruncateUtf8Bytes("ascii", 60) == "ascii");
}

// --- the primitives: the one home of the bit layout every encoder/decoder in
// the tree goes through.

TEST_CASE("AppendUtf8 encodes every length and refuses what has no encoding", "[utf8]") {
    using minimal::common::AppendUtf8;
    std::string out;
    CHECK(AppendUtf8(out, U'A'));
    CHECK(AppendUtf8(out, U'é'));       // 2 bytes
    CHECK(AppendUtf8(out, U'€'));       // 3 bytes
    CHECK(AppendUtf8(out, U'\U0001F680'));   // 4 bytes
    CHECK(out == "A\xC3\xA9\xE2\x82\xAC\xF0\x9F\x9A\x80");
    std::string refused;
    CHECK_FALSE(AppendUtf8(refused, 0xD800));     // surrogate
    CHECK_FALSE(AppendUtf8(refused, 0x110000));   // past U+10FFFF
    CHECK(refused.empty());
}

TEST_CASE("Utf8Decode and Utf8LeadLength agree with the encoder", "[utf8]") {
    using minimal::common::Utf8Decode;
    using minimal::common::Utf8LeadLength;
    const std::string text = "A\xC3\xA9\xE2\x82\xAC\xF0\x9F\x9A\x80";
    std::size_t i = 0;
    CHECK(Utf8LeadLength(text[i]) == 1);
    CHECK(Utf8Decode(text, i) == U'A');
    CHECK(Utf8LeadLength(text[i]) == 2);
    CHECK(Utf8Decode(text, i) == U'é');
    CHECK(Utf8LeadLength(text[i]) == 3);
    CHECK(Utf8Decode(text, i) == U'€');
    CHECK(Utf8LeadLength(text[i]) == 4);
    CHECK(Utf8Decode(text, i) == U'\U0001F680');
    CHECK(i == text.size());
    // A stray continuation byte or a truncated tail costs one byte as U+FFFD.
    CHECK(Utf8LeadLength('\x80') == 0);
    const std::string bad = "\x80\xE2\x82";
    i = 0;
    CHECK(Utf8Decode(bad, i) == U'�');
    CHECK(i == 1);
    CHECK(Utf8Decode(bad, i) == U'�');
    CHECK(i == 2);
}

TEST_CASE("CountCodePoints and IsAsciiSpace never look inside a sequence", "[utf8]") {
    using minimal::common::CountCodePoints;
    using minimal::common::IsAsciiSpace;
    CHECK(CountCodePoints("") == 0);
    CHECK(CountCodePoints("A\xC3\xA9\xE2\x82\xAC\xF0\x9F\x9A\x80") == 4);
    CHECK(IsAsciiSpace(' '));
    CHECK(IsAsciiSpace('\n'));
    CHECK_FALSE(IsAsciiSpace('\xA0'));   // Latin-1 NBSP byte: part of a sequence here
    CHECK_FALSE(IsAsciiSpace('a'));
}

TEST_CASE("TruncateCodePoints never cuts a valid character after a bad lead byte",
          "[utf8][regression]") {
    const std::string e_acute = "\xC3\xA9";
    CHECK(TruncateCodePoints("caf" + e_acute + "s", 4) == "caf" + e_acute);
    // A lone E2 announces three bytes; it used to swallow the 'a' and the
    // lead of the e-acute, leaving that character cut in half.
    const std::string text = "\xE2" "a" + e_acute;
    CHECK(TruncateCodePoints(text, 1) == "\xE2");
    CHECK(TruncateCodePoints(text, 2) == "\xE2" "a");
    CHECK(TruncateCodePoints(text, 3) == text);
}

TEST_CASE("a group title must be valid UTF-8", "[utf8][regression]") {
    // Invalid bytes passed the control check and the length limit, and the
    // server's proto parser then refused the whole request.
    std::string error;
    CHECK(minimal::common::NormalizeGroupTitle("  caf\xC3\xA9 run ", error) == "caf\xC3\xA9 run");
    CHECK_FALSE(minimal::common::NormalizeGroupTitle("bad \xFF byte", error).has_value());
    CHECK(error.find("UTF-8") != std::string::npos);
}

TEST_CASE("FoldControls blanks C0, DEL and C1 and keeps text drawable", "[utf8]") {
    using minimal::common::FoldControls;
    // ESC, a tab, DEL and the two-byte C1 CSI (U+009B) each read as a space.
    CHECK(FoldControls("a\x1b[2Jb\tc\x7f" "d\xc2\x9b" "e") == "a [2Jb c d e");
    // A newline folds too, unless the caller keeps line breaks.
    CHECK(FoldControls("one\ntwo") == "one two");
    CHECK(FoldControls("one\ntwo\r", /*keep_newlines=*/true) == "one\ntwo ");
    // Text that is not a control stays, multi-byte included; a stray byte is
    // U+FFFD, never raw.
    CHECK(FoldControls("caf\xc3\xa9") == "caf\xc3\xa9");
    CHECK(FoldControls("a\xff" "b") == "a\xef\xbf\xbd" "b");
}

TEST_CASE("FoldControls turns an overlong form into U+FFFD", "[utf8][regression]") {
    using minimal::common::FoldControls;
    // The lenient decoder read C0 AF as '/': ill-formed text became ASCII.
    CHECK(FoldControls("a\xc0\xaf" "b") == "a\xef\xbf\xbd\xef\xbf\xbd" "b");
    // One U+FFFD per maximal subpart, as ScrubUtf8 gives.
    CHECK(FoldControls("a\xe2\x82" "b") == minimal::common::ScrubUtf8("a\xe2\x82" "b"));
}

TEST_CASE("a group title refuses a C1 control", "[utf8][regression]") {
    // The byte loop saw C2 9B (CSI) as two UTF-8 bytes, not a control.
    std::string error;
    CHECK_FALSE(minimal::common::NormalizeGroupTitle("run \xC2\x9B" "2J", error).has_value());
    CHECK(error.find("control") != std::string::npos);
    CHECK_FALSE(minimal::common::NormalizeGroupTitle("a\xC2\x85" "b", error).has_value());
}
