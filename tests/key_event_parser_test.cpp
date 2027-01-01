// Pure-logic tier for src/client/key_event_parser.{hpp,cpp}: the real
// modifier+key parser that replaced app.cpp's closed twelve-key if-ladder.
// No FTXUI screen/terminal needed -- ftxui::Event is a plain comparable
// value type (operator== compares only the raw byte string, never the
// Character-vs-Special construction tag), so every case here is a direct
// construction + comparison.
//
// The first block locks in exact backward compatibility with every one of
// the twelve keys the old KeyToEvents recognized, byte for byte -- a parser
// that covers more keys but silently changes one of the twelve that already
// worked would be a regression wearing a feature's clothes.

#include <catch2/catch_test_macros.hpp>

#include "minimal/client/sdk/key_event_parser.hpp"

using ftxui::Event;
using minimal::client::NormalizeKeySpec;
using minimal::client::ParseKeySpec;

namespace {
bool Has(const std::vector<Event>& events, const Event& target) {
    for (const auto& e : events) {
        if (e == target) return true;
    }
    return false;
}
}  // namespace

TEST_CASE("ParseKeySpec: exact backward compatibility with the old 12-key table",
         "[key_event_parser][regression]") {
    CHECK(Has(ParseKeySpec("ctrl+tab"), Event::Special("\x1b[27;5;9~")));
    CHECK(Has(ParseKeySpec("ctrl+shift+tab"), Event::Special("\x1b[27;6;9~")));
    CHECK(Has(ParseKeySpec("alt+left"), Event::Special("\x1b[1;3D")));
    // ESC ESC [D never arrived as one event (FTXUI splits it): dropped.
    CHECK_FALSE(Has(ParseKeySpec("alt+left"), Event::Special("\x1b\x1b[D")));
    CHECK(Has(ParseKeySpec("alt+right"), Event::Special("\x1b[1;3C")));
    CHECK(Has(ParseKeySpec("alt+a"), Event::AltA));
    CHECK(Has(ParseKeySpec("ctrl+o"), Event::CtrlO));
    CHECK(Has(ParseKeySpec("ctrl+t"), Event::CtrlT));
    CHECK(Has(ParseKeySpec("ctrl+w"), Event::CtrlW));
    CHECK(Has(ParseKeySpec("ctrl+q"), Event::CtrlQ));
    CHECK(Has(ParseKeySpec("pageup"), Event::PageUp));
    CHECK(Has(ParseKeySpec("escape"), Event::Escape));
    CHECK(Has(ParseKeySpec("ctrl+c"), Event::CtrlC));
}

TEST_CASE("ParseKeySpec: shift+tab (backtab) matches both terminal encodings",
          "[key_event_parser]") {
    // permission.cycle's binding: the legacy CSI Z sequence most terminals
    // send, plus the explicit CSI-u modifier form -- Match() tries every
    // candidate, so either arrival is recognized.
    CHECK(Has(ParseKeySpec("shift+tab"), Event::TabReverse));
    CHECK(Has(ParseKeySpec("shift+tab"), Event::Special("\x1b[27;2;9~")));
}

// The bug: the tab special cases matched the raw spec STRING before modifier
// parsing ran, so a reordered modifier ("shift+ctrl+tab") or the "control"
// alias every other modifier already accepts ("control+tab") fell through
// to no mapping at all.
TEST_CASE("ParseKeySpec: tab's modifier combos match regardless of order or alias spelling",
          "[key_event_parser]") {
    CHECK(ParseKeySpec("shift+ctrl+tab") == ParseKeySpec("ctrl+shift+tab"));
    CHECK(Has(ParseKeySpec("shift+ctrl+tab"), Event::Special("\x1b[27;6;9~")));
    CHECK(ParseKeySpec("control+tab") == ParseKeySpec("ctrl+tab"));
    CHECK(Has(ParseKeySpec("control+tab"), Event::Special("\x1b[27;5;9~")));
}

// The bug: the arrow dispatch only tested ctrl/alt, so "shift+up" parsed to
// the same candidate list as plain "up" -- a configured shift+up binding
// fired on every ArrowUp, not just a shift-held one.
TEST_CASE("ParseKeySpec: shift+arrow is distinct from a plain arrow",
          "[key_event_parser]") {
    CHECK_FALSE(Has(ParseKeySpec("shift+up"), Event::ArrowUp));
    CHECK(Has(ParseKeySpec("shift+up"), Event::Special("\x1b[1;2A")));
    CHECK_FALSE(Has(ParseKeySpec("shift+down"), Event::ArrowDown));
    CHECK(Has(ParseKeySpec("shift+down"), Event::Special("\x1b[1;2B")));
    // ctrl+shift+arrow is likewise distinct from plain ctrl+arrow.
    CHECK_FALSE(Has(ParseKeySpec("ctrl+shift+up"), Event::ArrowUpCtrl));
    CHECK(Has(ParseKeySpec("ctrl+shift+up"), Event::Special("\x1b[1;6A")));
}

// The bug: a digit's shifted form is a different, layout-dependent symbol
// (US shift+5 sends '%', not a distinguishable "shifted 5"), so there is no
// safe single encoding to guess -- but the old code silently collapsed
// "shift+5" onto plain Character("5") anyway, matching every bare "5" press.
TEST_CASE("ParseKeySpec: shift+digit has no guessed encoding, unlike shift+letter",
          "[key_event_parser]") {
    CHECK(ParseKeySpec("shift+5").empty());
    CHECK_FALSE(Has(ParseKeySpec("shift+5"), Event::Character("5")));
}

TEST_CASE("ParseKeySpec: plain letters and digits", "[key_event_parser]") {
    CHECK(Has(ParseKeySpec("q"), Event::Character("q")));
    CHECK(Has(ParseKeySpec("Q"), Event::Character("q")));   // case-insensitive spec
    CHECK(Has(ParseKeySpec("5"), Event::Character("5")));
}

TEST_CASE("ParseKeySpec: shift+letter produces the uppercase character",
         "[key_event_parser]") {
    CHECK(Has(ParseKeySpec("shift+q"), Event::Character("Q")));
}

TEST_CASE("ParseKeySpec: ctrl+letter matches FTXUI's own per-letter constants",
         "[key_event_parser]") {
    CHECK(Has(ParseKeySpec("ctrl+p"), Event::CtrlP));
    CHECK(Has(ParseKeySpec("ctrl+z"), Event::CtrlZ));
    CHECK(Has(ParseKeySpec("ctrl+a"), Event::CtrlA));
}

TEST_CASE("ParseKeySpec: ctrl+m and ctrl+h bind to the events FTXUI delivers for them",
         "[key_event_parser]") {
    // FTXUI uniformizes 0x0D to \n and 0x08 to DEL on input, so a binding
    // on the raw byte (Event::CtrlM / Event::CtrlH) never fired.
    CHECK(Has(ParseKeySpec("ctrl+m"), Event::Return));
    CHECK(Has(ParseKeySpec("ctrl+h"), Event::Backspace));
    CHECK_FALSE(Has(ParseKeySpec("ctrl+h"), Event::CtrlH));
}

TEST_CASE("ParseKeySpec: alt+letter matches FTXUI's own per-letter constants",
         "[key_event_parser]") {
    CHECK(Has(ParseKeySpec("alt+j"), Event::AltJ));
    CHECK(Has(ParseKeySpec("alt+z"), Event::AltZ));
}

TEST_CASE("ParseKeySpec: ctrl+alt+letter matches FTXUI's own per-letter constants",
         "[key_event_parser]") {
    CHECK(Has(ParseKeySpec("ctrl+alt+d"), Event::CtrlAltD));
    CHECK(Has(ParseKeySpec("alt+ctrl+d"), Event::CtrlAltD));   // order doesn't matter
}

TEST_CASE("ParseKeySpec: function keys f1 through f12", "[key_event_parser]") {
    CHECK(Has(ParseKeySpec("f1"), Event::F1));
    CHECK(Has(ParseKeySpec("f5"), Event::F5));
    CHECK(Has(ParseKeySpec("f12"), Event::F12));
    CHECK(ParseKeySpec("f13").empty());
    CHECK(ParseKeySpec("f0").empty());
}

TEST_CASE("ParseKeySpec: named keys", "[key_event_parser]") {
    CHECK(Has(ParseKeySpec("tab"), Event::Tab));
    CHECK(Has(ParseKeySpec("backspace"), Event::Backspace));
    CHECK(Has(ParseKeySpec("delete"), Event::Delete));
    CHECK(Has(ParseKeySpec("del"), Event::Delete));
    CHECK(Has(ParseKeySpec("home"), Event::Home));
    CHECK(Has(ParseKeySpec("end"), Event::End));
    CHECK(Has(ParseKeySpec("pagedown"), Event::PageDown));
    CHECK(Has(ParseKeySpec("enter"), Event::Return));
    CHECK(Has(ParseKeySpec("return"), Event::Return));
    CHECK(Has(ParseKeySpec("space"), Event::Character(" ")));
}

TEST_CASE("ParseKeySpec: alt+enter matches every newline-insert encoding",
         "[key_event_parser]") {
    // The default "prompt.newline" binding (keybindings.cpp): every wire
    // encoding prompt_editor.cpp's IsNewlineEvent used to hardcode, PLUS
    // (deliberately) actual Shift+Enter's CSI-u pair, matching that
    // function's pre-existing leniency exactly.
    CHECK(Has(ParseKeySpec("alt+enter"), Event::Character("\x1b\r")));
    CHECK(Has(ParseKeySpec("alt+enter"), Event::Character("\x1b\n")));
    CHECK(Has(ParseKeySpec("alt+enter"), Event::Special("\x1b[13;3u")));
    CHECK(Has(ParseKeySpec("alt+enter"), Event::Special("\x1b[27;3;13~")));
    CHECK(Has(ParseKeySpec("alt+enter"), Event::Special("\x1b[13;2u")));
    CHECK(Has(ParseKeySpec("alt+enter"), Event::Special("\x1b[27;2;13~")));
    CHECK(Has(ParseKeySpec("alt+return"), Event::Character("\x1b\r")));
}

TEST_CASE("ParseKeySpec: shift+enter alone matches only its own CSI-u pair",
         "[key_event_parser]") {
    // No ESC CR/LF fallback -- there is no legacy byte encoding for bare
    // Shift+Enter, only the two protocol-reported forms.
    const auto candidates = ParseKeySpec("shift+enter");
    CHECK(Has(candidates, Event::Special("\x1b[13;2u")));
    CHECK(Has(candidates, Event::Special("\x1b[27;2;13~")));
    CHECK(candidates.size() == 2);
    CHECK_FALSE(Has(candidates, Event::Character("\x1b\r")));
}

TEST_CASE("ParseKeySpec: other modified enter and backspace presses are their extended forms",
         "[key_event_parser]") {
    // No legacy byte form (a legacy terminal sends plain CR, or ^H), but the
    // kitty protocol and modifyOtherKeys report each modifier set.
    CHECK(ParseKeySpec("ctrl+enter") ==
          std::vector<Event>{Event::Special("\x1b[13;5u"), Event::Special("\x1b[27;5;13~")});
    CHECK(ParseKeySpec("ctrl+alt+enter") ==
          std::vector<Event>{Event::Special("\x1b[13;7u"), Event::Special("\x1b[27;7;13~")});
    CHECK(ParseKeySpec("alt+shift+enter") ==
          std::vector<Event>{Event::Special("\x1b[13;4u"), Event::Special("\x1b[27;4;13~")});
    CHECK(ParseKeySpec("alt+shift+backspace") ==
          std::vector<Event>{Event::Special("\x1b[127;4u"), Event::Special("\x1b[27;4;127~")});
    CHECK(ParseKeySpec("shift+backspace") ==
          std::vector<Event>{Event::Special("\x1b[127;2u"), Event::Special("\x1b[27;2;127~")});
    // Not the legacy alt forms: those are alt alone.
    CHECK_FALSE(Has(ParseKeySpec("alt+shift+enter"), Event::Character("\x1b\r")));
    CHECK_FALSE(Has(ParseKeySpec("alt+shift+backspace"), Event::Special("\x1b\x7f")));
}

TEST_CASE("ParseKeySpec: modified tab lists the kitty protocol's form too",
          "[key_event_parser]") {
    CHECK(Has(ParseKeySpec("shift+tab"), Event::Special("\x1b[9;2u")));
    CHECK(Has(ParseKeySpec("ctrl+tab"), Event::Special("\x1b[9;5u")));
    CHECK(Has(ParseKeySpec("ctrl+shift+tab"), Event::Special("\x1b[9;6u")));
}

TEST_CASE("ParseKeySpec: alt never pairs with a byte that opens an escape sequence",
          "[key_event_parser]") {
    // Every byte FTXUI's ParseESC (7.0.3) treats as the start of a longer
    // sequence after ESC: no ESC-prefixed candidate, and as punctuation no
    // candidate at all.
    for (const char byte : std::string("[]#%()*")) {
        INFO(byte);
        CHECK(ParseKeySpec(std::string("alt+") + byte).empty());
    }
    for (const char letter : std::string("PON")) {
        INFO(letter);
        const char lower = static_cast<char>(letter - 'A' + 'a');
        const auto shifted = ParseKeySpec(std::string("alt+shift+") + lower);
        CHECK_FALSE(Has(shifted, Event::Special(std::string("\x1b") + letter)));
        CHECK(Has(shifted, Event::Special("\x1b[" + std::to_string(int(lower)) + ";4u")));
    }
    // '+' is the separator, and space is no base: neither parses.
    CHECK(ParseKeySpec("alt++").empty());
    CHECK(ParseKeySpec("alt+ ").empty());
    // Punctuation outside the set keeps its ESC-prefixed form.
    for (const char byte : std::string(",.;'/-=")) {
        INFO(byte);
        CHECK(Has(ParseKeySpec(std::string("alt+") + byte),
                  Event::Special(std::string("\x1b") + byte)));
    }
}

TEST_CASE("ParseKeySpec: arrow keys generalize alt+ to all four directions",
         "[key_event_parser]") {
    // Not just left/right (the old table's special case) -- up/down too.
    CHECK(Has(ParseKeySpec("alt+up"), Event::Special("\x1b[1;3A")));
    CHECK(Has(ParseKeySpec("alt+down"), Event::Special("\x1b[1;3B")));
    CHECK(Has(ParseKeySpec("left"), Event::ArrowLeft));
    CHECK(Has(ParseKeySpec("right"), Event::ArrowRight));
    CHECK(Has(ParseKeySpec("up"), Event::ArrowUp));
    CHECK(Has(ParseKeySpec("down"), Event::ArrowDown));
    CHECK(Has(ParseKeySpec("ctrl+left"), Event::ArrowLeftCtrl));
    CHECK(Has(ParseKeySpec("ctrl+up"), Event::ArrowUpCtrl));
}

TEST_CASE("ParseKeySpec: option/opt/meta are aliases for alt (the macOS key)",
          "[key_event_parser]") {
    // Every spelling parses to the same events -- a user who writes
    // "option+down" in keybindings.json gets exactly what "alt+down" gives.
    for (const char* spec : {"alt+down", "option+down", "opt+down", "meta+down"}) {
        CAPTURE(spec);
        CHECK(Has(ParseKeySpec(spec), Event::Special("\x1b[1;3B")));
    }
    CHECK(Has(ParseKeySpec("option+j"), Event::AltJ));
    CHECK(Has(ParseKeySpec("meta+j"), Event::AltJ));
    CHECK(Has(ParseKeySpec("control+a"), Event::CtrlA));   // control -> ctrl
    CHECK(ParseKeySpec("hyper+j").empty());                // unknown stays unknown
}

TEST_CASE("ParseKeySpec: an Option glyph is text, never a binding",
          "[key_event_parser]") {
    // With the terminal's "Use Option as Meta Key" off, option+g types "©":
    // the user typing that character must get it in the prompt, so no alt
    // binding lists it (they work through ESC, kitty or modifyOtherKeys).
    for (const auto& [spec, glyph] : std::vector<std::pair<std::string, std::string>>{
             {"alt+g", "©"}, {"alt+j", "∆"}, {"alt+a", "å"}, {"alt+b", "∫"}, {"alt+1", "¡"},
             {"alt+3", "£"}, {"alt+,", "≤"}}) {
        CAPTURE(spec);
        CHECK_FALSE(Has(ParseKeySpec(spec), Event::Character(glyph)));
    }
}

TEST_CASE("ParseKeySpec: alt chords list the kitty and modifyOtherKeys forms",
          "[key_event_parser]") {
    const auto alt_g = ParseKeySpec("alt+g");
    CHECK(Has(alt_g, Event::AltG));
    CHECK(Has(alt_g, Event::Special("\x1b[103;3u")));
    CHECK(Has(alt_g, Event::Special("\x1b[27;3;103~")));
    const auto alt_1 = ParseKeySpec("alt+1");
    CHECK(Has(alt_1, Event::Special("\x1b" "1")));
    CHECK(Has(alt_1, Event::Special("\x1b[49;3u")));
    CHECK(Has(alt_1, Event::Special("\x1b[27;3;49~")));
    const auto ctrl_alt_b = ParseKeySpec("ctrl+alt+b");
    CHECK(Has(ctrl_alt_b, Event::Special("\x1b\x02")));
    CHECK(Has(ctrl_alt_b, Event::Special("\x1b[98;7u")));
    CHECK(Has(ctrl_alt_b, Event::Special("\x1b[27;7;98~")));
    CHECK(Has(ParseKeySpec("ctrl+w"), Event::Special("\x1b[119;5u")));
    CHECK(Has(ParseKeySpec("alt+,"), Event::Special("\x1b[44;3u")));
}

TEST_CASE("ParseKeySpec: shift with alt is its own key", "[key_event_parser]") {
    // alt+shift+up was parsed as alt+up, so it matched the wrong press and
    // never the one a terminal sends for Alt+Shift+Up.
    CHECK(ParseKeySpec("alt+shift+up") == std::vector<Event>{Event::Special("\x1b[1;4A")});
    CHECK_FALSE(Has(ParseKeySpec("alt+up"), Event::Special("\x1b[1;4A")));
    // alt+shift+letter: ESC + the capital, kitty's base key with the shift
    // bit, xterm's shifted character.
    const auto alt_shift_k = ParseKeySpec("alt+shift+k");
    CHECK(Has(alt_shift_k, Event::Special("\x1b" "K")));
    CHECK(Has(alt_shift_k, Event::Special("\x1b[107;4u")));
    CHECK(Has(alt_shift_k, Event::Special("\x1b[27;4;75~")));
    CHECK_FALSE(Has(alt_shift_k, Event::Special("\x1b" "k")));
    CHECK_FALSE(Has(ParseKeySpec("alt+k"), Event::Special("\x1b" "K")));
    // ESC O / ESC P / ESC N open sequences: only the extended forms.
    CHECK_FALSE(Has(ParseKeySpec("alt+shift+o"), Event::Special("\x1b" "O")));
    CHECK(Has(ParseKeySpec("alt+shift+o"), Event::Special("\x1b[111;4u")));
    // A shifted digit is a layout's symbol: no guess.
    CHECK(ParseKeySpec("alt+shift+1").empty());
    // With ctrl the legacy byte has no case: ctrl+shift+c sends ctrl+c's
    // there, but its extended forms carry the shift bit.
    const auto ctrl_shift_c = ParseKeySpec("ctrl+shift+c");
    CHECK(ctrl_shift_c.front() == ParseKeySpec("ctrl+c").front());
    CHECK(Has(ctrl_shift_c, Event::Special("\x1b[99;6u")));
    CHECK(Has(ctrl_shift_c, Event::Special("\x1b[27;6;99~")));
    // xterm's modifyOtherKeys reports the shifted character, as for alt.
    CHECK(Has(ctrl_shift_c, Event::Special("\x1b[27;6;67~")));
    CHECK_FALSE(Has(ParseKeySpec("ctrl+c"), Event::Special("\x1b[27;5;67~")));
    CHECK_FALSE(Has(ParseKeySpec("ctrl+c"), Event::Special("\x1b[99;6u")));
}

TEST_CASE("KeysCollide: the same press, by spelling or by bytes", "[key_event_parser]") {
    using minimal::client::KeysCollide;
    CHECK(KeysCollide("alt+down", "option+down"));          // spelling
    CHECK(KeysCollide("ctrl+alt+j", "alt+enter"));          // ESC LF
    CHECK(KeysCollide("ctrl+alt+h", "alt+backspace"));      // ESC BS
    CHECK(KeysCollide("ctrl+shift+c", "ctrl+c"));           // the legacy byte
    CHECK(KeysCollide("ctrl+m", "enter"));
    CHECK_FALSE(KeysCollide("alt+k", "alt+shift+k"));
    CHECK_FALSE(KeysCollide("alt+left", "ctrl+left"));
    CHECK_FALSE(KeysCollide("", ""));                        // unbound
    CHECK_FALSE(KeysCollide("alt+b", ""));
    // Never pressed, so never in a fight: each has its own warning.
    CHECK_FALSE(KeysCollide("super+x", "super+x"));
    CHECK_FALSE(KeysCollide("alt+[", "option+["));
    CHECK(NormalizeKeySpec("ctrl+alt+i") == "alt+tab");
    CHECK(ParseKeySpec("alt+tab").empty());
    CHECK(minimal::client::UnmappedKeyHint("").empty());
    CHECK(minimal::client::UnmappedKeyHint("[").empty());   // no alt: not an ESC sequence
}

TEST_CASE("ParseKeySpec: Cmd/Super and malformed specs map to nothing, with a reason",
          "[key_event_parser]") {
    for (const char* spec : {"cmd+k", "super+k", "command+left", "win+e"}) {
        CAPTURE(spec);
        CHECK(ParseKeySpec(spec).empty());
        CHECK(minimal::client::UnmappedKeyHint(spec).find("Cmd/Super") != std::string::npos);
    }
    for (const char* spec : {"+a", "ctrl++a", "ctrl+c+", "alt+"}) {
        CAPTURE(spec);
        CHECK(ParseKeySpec(spec).empty());
        CHECK_FALSE(minimal::client::UnmappedKeyHint(spec).empty());
    }
    CHECK(minimal::client::UnmappedKeyHint("alt+[").find("escape sequence") != std::string::npos);
    CHECK(ParseKeySpec("alt+space").empty());
    CHECK(minimal::client::UnmappedKeyHint("alt+space").find("escape sequence") !=
          std::string::npos);
    CHECK(minimal::client::UnmappedKeyHint("hyper+j").find("hyper") != std::string::npos);
    CHECK(minimal::client::UnmappedKeyHint("alt+j").empty());
    // A key that maps alone, under modifiers no terminal encodes for it.
    for (const char* spec : {"alt+tab", "ctrl+alt+left"}) {
        CAPTURE(spec);
        REQUIRE(ParseKeySpec(spec).empty());
        CHECK(minimal::client::UnmappedKeyHint(spec).find("no code of its own") !=
              std::string::npos);
    }
}

TEST_CASE("NormalizeKeySpec: alias spellings share one collision identity",
          "[key_event_parser]") {
    // keybindings.cpp's collision warnings compare these, so "option+down"
    // vs the default "alt+down" must be seen as the same physical key.
    CHECK(NormalizeKeySpec("alt+down") == "alt+down");
    CHECK(NormalizeKeySpec("option+down") == "alt+down");
    CHECK(NormalizeKeySpec("OPT+Down") == "alt+down");
    CHECK(NormalizeKeySpec("meta+a") == "alt+a");
    CHECK(NormalizeKeySpec("control+a") == "ctrl+a");
    CHECK(NormalizeKeySpec("shift+ctrl+tab") == "ctrl+shift+tab");   // order-insensitive
    CHECK(NormalizeKeySpec("ctrl+j") == "enter");                    // C0 alias, kept
    CHECK(NormalizeKeySpec("control+j") == "enter");                 // ...via the alias too
    CHECK(NormalizeKeySpec("hyper+q") == "hyper+q");                 // unknown: raw spelling
    // ctrl+alt+letters whose bytes are another key's alt encoding.
    CHECK(NormalizeKeySpec("ctrl+alt+j") == "alt+enter");            // ESC LF
    CHECK(NormalizeKeySpec("alt+ctrl+m") == "alt+enter");            // ESC CR
    CHECK(NormalizeKeySpec("ctrl+alt+h") == "alt+backspace");        // ESC BS
    // Shift: dropped with ctrl (the byte has no case), kept with alt.
    CHECK(NormalizeKeySpec("ctrl+shift+c") == "ctrl+c");
    CHECK(NormalizeKeySpec("alt+shift+c") == "alt+shift+c");
    CHECK(NormalizeKeySpec("alt+shift+up") == "alt+shift+up");
}

// The bug: NamedKeys() maps every one of these pairs to the identical
// ftxui::Event, but NormalizeKeySpec emitted the raw spelling verbatim --
// a user's "esc" vs. the default turn.cancel=escape never collided in the
// startup warning.
TEST_CASE("NormalizeKeySpec: base-key alias spellings share one collision identity",
          "[key_event_parser]") {
    CHECK(NormalizeKeySpec("esc") == NormalizeKeySpec("escape"));
    CHECK(NormalizeKeySpec("return") == NormalizeKeySpec("enter"));
    CHECK(NormalizeKeySpec("del") == NormalizeKeySpec("delete"));
    CHECK(NormalizeKeySpec("ins") == NormalizeKeySpec("insert"));
    CHECK(NormalizeKeySpec("pgup") == NormalizeKeySpec("pageup"));
    CHECK(NormalizeKeySpec("pgdn") == NormalizeKeySpec("pagedown"));
    // Canonicalizes to the long spelling, matching keybindings.cpp's own
    // defaults (e.g. turn.cancel=escape, chat.load_older=pageup).
    CHECK(NormalizeKeySpec("esc") == "escape");
    CHECK(NormalizeKeySpec("ctrl+pgup") == "ctrl+pageup");
}

TEST_CASE("ParseKeySpec: unrecognized specs return empty, never a guess",
          "[key_event_parser]") {
    CHECK(ParseKeySpec("").empty());
    CHECK(ParseKeySpec("banana").empty());
    CHECK(ParseKeySpec("hyper+q").empty());     // unknown modifier
    CHECK(ParseKeySpec("ctrl+digit9").empty());
    CHECK(ParseKeySpec("ctrl+9").empty());      // no single standard encoding
    CHECK(ParseKeySpec("ctrl+alt+left").empty());   // no known single encoding
}

// The prompt editor's word keys (prompt_editor.cpp), in every encoding a
// terminal sends for them. Option+arrow on macOS arrives as ESC b / ESC f
// (Terminal.app, iTerm2's "Esc+") or as the CSI 1;3 arrow; ctrl+arrow as
// CSI 1;5. FTXUI delivers ESC + one byte as a single event.
TEST_CASE("ParseKeySpec: the word-motion keys match each terminal encoding",
          "[key_event_parser][word]") {
    CHECK(Has(ParseKeySpec("alt+b"), Event::Special("\x1b" "b")));
    CHECK(Has(ParseKeySpec("alt+f"), Event::Special("\x1b" "f")));
    CHECK(Has(ParseKeySpec("alt+d"), Event::Special("\x1b" "d")));
    CHECK(Has(ParseKeySpec("alt+left"), Event::Special("\x1b[1;3D")));
    CHECK(Has(ParseKeySpec("alt+right"), Event::Special("\x1b[1;3C")));
    CHECK(Has(ParseKeySpec("ctrl+left"), Event::Special("\x1b[1;5D")));
    CHECK(Has(ParseKeySpec("ctrl+right"), Event::Special("\x1b[1;5C")));
}

TEST_CASE("ParseKeySpec: alt+backspace and ctrl+backspace", "[key_event_parser][word]") {
    const auto alt = ParseKeySpec("alt+backspace");
    CHECK(Has(alt, Event::Special("\x1b\x7f")));            // ESC DEL
    CHECK(Has(alt, Event::Special("\x1b\x08")));            // ESC BS (backspace sends ^H)
    CHECK(Has(alt, Event::Special("\x1b[127;3u")));         // kitty
    CHECK(Has(alt, Event::Special("\x1b[27;3;127~")));      // modifyOtherKeys
    CHECK_FALSE(Has(alt, Event::Backspace));

    const auto ctrl = ParseKeySpec("ctrl+backspace");
    CHECK(Has(ctrl, Event::Special("\x1b[127;5u")));
    CHECK(Has(ctrl, Event::Special("\x1b[27;5;127~")));
    // Its legacy ^H arrives as plain Backspace: never claimed.
    CHECK_FALSE(Has(ctrl, Event::Backspace));

    // Other modifier sets: the extended forms only, never a legacy byte.
    CHECK_FALSE(Has(ParseKeySpec("shift+backspace"), Event::Backspace));
    CHECK(ParseKeySpec("ctrl+alt+backspace") ==
          std::vector<Event>{Event::Special("\x1b[127;7u"), Event::Special("\x1b[27;7;127~")});
    CHECK(ParseKeySpec("backspace") == std::vector<Event>{Event::Backspace});
}

TEST_CASE("ParseKeySpec: alt+punctuation is ESC + the character", "[key_event_parser]") {
    CHECK(ParseKeySpec("alt+,").front() == Event::Special("\x1b,"));
    CHECK(ParseKeySpec("alt+.").front() == Event::Special("\x1b."));
    CHECK(ParseKeySpec("option+/").front() == Event::Special("\x1b/"));
    // Plain punctuation is the typed character (a view's own key, like a
    // list's "/"); ctrl/shift have no portable encoding.
    CHECK(ParseKeySpec(",") == std::vector<Event>{Event::Character(",")});
    CHECK(ParseKeySpec("/") == std::vector<Event>{Event::Character("/")});
    CHECK(ParseKeySpec("+").empty());   // the separator is never a key
    CHECK(ParseKeySpec("ctrl+,").empty());
    CHECK(ParseKeySpec("alt+shift+,").empty());
    // After ESC these open a longer sequence FTXUI waits to complete.
    CHECK(ParseKeySpec("alt+[").empty());
    CHECK(ParseKeySpec("alt+]").empty());
    CHECK(ParseKeySpec("alt+#").empty());
}
