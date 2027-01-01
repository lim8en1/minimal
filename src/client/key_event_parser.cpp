#include "minimal/client/sdk/key_event_parser.hpp"

#include <algorithm>
#include <array>
#include <cctype>
#include <optional>
#include <string>
#include <string_view>
#include <unordered_map>

#include "minimal/client/sdk/utf8.hpp"   // ToLower

namespace minimal::client {
namespace {

using ftxui::Event;

// "ctrl+shift+tab" -> {"ctrl", "shift", "tab"}. An empty token ("+a",
// "ctrl++a", "ctrl+c+") makes the whole spec malformed: nullopt, so the
// caller reports "no mapping" instead of silently binding what is left.
std::optional<std::vector<std::string>> Split(const std::string& s, char sep) {
    std::vector<std::string> out;
    std::string current;
    for (char c : s) {
        if (c == sep) {
            if (current.empty()) return std::nullopt;
            out.push_back(std::move(current));
            current.clear();
        } else {
            current.push_back(c);
        }
    }
    if (current.empty()) return std::nullopt;
    out.push_back(std::move(current));
    return out;
}

// FTXUI's own encoding, read off event.cpp (Event::==  compares only the raw
// byte string, never the Character-vs-Special tag, so building everything
// through Special() here is exactly equivalent to whichever constructor
// FTXUI's own per-letter constants happen to use).
Event CtrlLetter(char lower_letter) {
    // FTXUI uniformizes two of these bytes on input (terminal_input_parser's
    // g_uniformize): 0x0D arrives as \n and 0x08 as DEL. Bound to the raw
    // byte, ctrl+m and ctrl+h never fired; bound to what arrives, they are
    // the enter/backspace aliases NormalizeKeySpec already reports them as.
    if (lower_letter == 'm') return Event::Return;
    if (lower_letter == 'h') return Event::Backspace;
    return Event::Special(std::string(1, static_cast<char>(lower_letter - 'a' + 1)));
}
// ESC + the key's byte: the classic Alt encoding (xterm metaSendsEscape,
// macOS "Use Option as Meta Key" / iTerm2 "Esc+").
Event EscPrefixed(char byte) {
    return Event::Special(std::string("\x1b") + byte);
}
Event CtrlAltLetter(char lower_letter) {
    return EscPrefixed(static_cast<char>(lower_letter - 'a' + 1));
}

// The xterm modifier parameter: 1 + shift(1) + alt(2) + ctrl(4).
int ModifierParameter(bool ctrl, bool alt, bool shift) {
    constexpr int kBase = 1;   // NOLINT(readability-magic-numbers): xterm's "no modifier"
    constexpr int kShiftBit = 1;  // NOLINT(readability-magic-numbers): xterm's encoding
    constexpr int kAltBit = 2;   // NOLINT(readability-magic-numbers): xterm's encoding
    constexpr int kCtrlBit = 4;  // NOLINT(readability-magic-numbers): xterm's encoding
    return kBase + (shift ? kShiftBit : 0) + (alt ? kAltBit : 0) + (ctrl ? kCtrlBit : 0);
}

// What a terminal speaking the kitty keyboard protocol (CSI <code>;<mod>u)
// or xterm's modifyOtherKeys (CSI 27;<mod>;<code>~) sends for the key whose
// code point is `code`. Neither is the default anywhere, but a terminal
// configured for one sends nothing else for these chords -- without these
// candidates every alt binding was dead there.
std::vector<Event> ExtendedForms(int code, int modifier) {
    const std::string mod = std::to_string(modifier);
    const std::string key = std::to_string(code);
    return {Event::Special("\x1b[" + key + ";" + mod + "u"),
            Event::Special("\x1b[27;" + mod + ";" + key + "~")};
}

// After ESC, these bytes open a longer sequence (CSI, OSC, DCS, SS3 and the
// two-byte ESC #/%/(/)/*/+/space/N forms): FTXUI waits for the rest, so ESC +
// one of them is never a key on its own. Copied from FTXUI's ParseESC as of
// 7.0.3, the vcpkg baseline's version (its parser is not an installed
// header, so nothing here can ask it): a baseline bump re-checks this set.
// key_event_parser_test pins every byte of it.
bool OpensEscapeSequence(char byte) {
    return std::string_view("[]PON #%()*+").find(byte) != std::string_view::npos;
}

// Every encoding of alt+<c> (`c` a lowercase letter, a digit or
// punctuation; `shift` already applied to `c` for a letter): the ESC
// prefix, unless that byte opens a sequence, plus the extended forms --
// those name the UNshifted key with the shift bit set (kitty), or the
// shifted character (xterm), so both spellings are listed.
std::vector<Event> AltCandidates(char c, bool shift) {
    const char typed = shift ? static_cast<char>(std::toupper(static_cast<unsigned char>(c))) : c;
    std::vector<Event> out;
    if (!OpensEscapeSequence(typed)) out.push_back(EscPrefixed(typed));
    const int modifier = ModifierParameter(false, true, shift);
    for (auto& form : ExtendedForms(static_cast<unsigned char>(c), modifier)) {
        out.push_back(std::move(form));
    }
    if (typed != c) {
        out.push_back(ExtendedForms(static_cast<unsigned char>(typed), modifier).back());
    }
    return out;
}

const std::unordered_map<std::string, Event>& NamedKeys() {
    static const std::unordered_map<std::string, Event> table = {
        {"tab", Event::Tab},
        {"escape", Event::Escape},
        {"esc", Event::Escape},
        {"backspace", Event::Backspace},
        {"delete", Event::Delete},
        {"del", Event::Delete},
        {"insert", Event::Insert},
        {"ins", Event::Insert},
        {"home", Event::Home},
        {"end", Event::End},
        {"pageup", Event::PageUp},
        {"pgup", Event::PageUp},
        {"pagedown", Event::PageDown},
        {"pgdn", Event::PageDown},
        {"return", Event::Return},
        {"enter", Event::Return},
        {"space", Event::Character(" ")},
    };
    return table;
}

// index 0 = F1 .. index 11 = F12.
constexpr std::size_t kFunctionKeyCount = 12;  // NOLINT(readability-magic-numbers): F1-F12
const std::array<Event, kFunctionKeyCount>& FunctionKeys() {
    static const std::array<Event, 12> table = {
        Event::F1, Event::F2, Event::F3,  Event::F4,  Event::F5,  Event::F6,
        Event::F7, Event::F8, Event::F9,  Event::F10, Event::F11, Event::F12,
    };
    return table;
}

// The C0 control-code aliases: a bare ctrl+letter shares its encoding byte
// with another key's whole event (FTXUI uniformizes \r and 0x08 on input, so
// every row below is byte-identical to its target, not merely similar). The
// ctrl+letter MAPPINGS themselves must stay -- real terminals send these
// bytes and removing them breaks working bindings -- but a user who binds
// "ctrl+j" while something else owns Enter gets a binding that silently
// never fires: the alias table is what keybindings.cpp's collision warning
// consults to make that visible at startup.
// Base-key spelling aliases: NamedKeys() above maps every pair here to the
// identical ftxui::Event, but without this table NormalizeKeySpec emitted
// the raw spelling verbatim -- a user's "esc" vs. the default
// turn.cancel=escape (keybindings.cpp's DefaultBindings, which already
// spells these out long-form) is a real collision over one physical key
// that the startup warning never saw. Canonicalizes to the long spelling,
// matching the defaults.
const std::unordered_map<std::string, std::string>& NamedKeyAliases() {
    static const std::unordered_map<std::string, std::string> table = {
        {"esc", "escape"},
        {"return", "enter"},
        {"del", "delete"},
        {"ins", "insert"},
        {"pgup", "pageup"},
        {"pgdn", "pagedown"},
    };
    return table;
}

const std::unordered_map<std::string, std::string>& CtrlLetterAliases() {
    static const std::unordered_map<std::string, std::string> table = {
        {"j", "enter"},      // 0x0A == Event::Return
        {"m", "enter"},      // 0x0D, uniformized to \n == Event::Return
        {"i", "tab"},        // 0x09 == Event::Tab
        {"h", "backspace"},  // 0x08, uniformized to DEL == Event::Backspace
    };
    return table;
}

enum class ModifierToken { kCtrl, kAlt, kShift, kSuper, kUnknown };

// The one place modifier spellings are recognized -- NormalizeKeySpec and
// ParseKeySpec used to each keep their own copy of this list, and a future
// alias added to one and not the other would silently desync collision
// detection from event matching. "meta" is Emacs' and X11's name for the
// key that sends ESC -- Alt on a PC keyboard, Option on a Mac -- so it is
// alt. Cmd/Super/Windows is recognized only to be refused with a reason
// (UnmappedKeyHint): terminals keep those chords for themselves or the OS.
ModifierToken ClassifyModifier(const std::string& token) {
    if (token == "ctrl" || token == "control") return ModifierToken::kCtrl;
    if (token == "alt" || token == "option" || token == "opt" || token == "meta") {
        return ModifierToken::kAlt;
    }
    if (token == "shift") return ModifierToken::kShift;
    if (token == "super" || token == "cmd" || token == "command" || token == "win") {
        return ModifierToken::kSuper;
    }
    return ModifierToken::kUnknown;
}

// ctrl+alt+<letter>s whose ESC + control byte is ANOTHER key's alt
// encoding: ESC LF / ESC CR are alt+enter, ESC BS alt+backspace, ESC TAB
// alt+tab (FTXUI uniformizes only a LONE \r or 0x08, never one after ESC).
const std::unordered_map<std::string, std::string>& CtrlAltLetterAliases() {
    static const std::unordered_map<std::string, std::string> table = {
        {"j", "alt+enter"},
        {"m", "alt+enter"},
        {"h", "alt+backspace"},
        {"i", "alt+tab"},
    };
    return table;
}

bool IsSingleLetter(const std::string& base) {
    return base.size() == 1 && std::isalpha(static_cast<unsigned char>(base[0])) != 0;
}

}  // namespace

// The collision identity of a key spec: modifiers are canonicalized
// ("control" -> "ctrl", "option"/"opt"/"meta" -> "alt" -- the same aliases
// ParseKeySpec accepts) and sorted, so spellings that parse to identical
// events -- "alt+down" vs "option+down", "shift+ctrl+tab" vs
// "ctrl+shift+tab" -- share one identity and keybindings.cpp's collision
// warnings see them as the fight over one physical key that they are. On
// top of that, a "ctrl+<letter>" or "ctrl+alt+<letter>" whose bytes double
// as another key's WHOLE event normalizes to that key's name (see the alias
// tables). Informational only: used for startup warnings, never for event
// matching (ParseKeySpec owns that; keybindings.cpp also compares the
// parsed candidates, which catches what no alias table lists).
std::string NormalizeKeySpec(const std::string& spec) {
    const std::string lower = ToLower(spec);
    const auto split = Split(lower, '+');
    if (!split) return lower;
    const std::vector<std::string>& parts = *split;

    // Canonical modifier spellings, sorted so the identity is
    // order-insensitive the way ParseKeySpec is.
    std::vector<std::string> modifiers;
    modifiers.reserve(parts.size() - 1);
    for (std::size_t i = 0; i + 1 < parts.size(); ++i) {
        std::string canon;
        switch (ClassifyModifier(parts[i])) {
            case ModifierToken::kCtrl: canon = "ctrl"; break;
            case ModifierToken::kAlt: canon = "alt"; break;
            case ModifierToken::kShift: canon = "shift"; break;
            case ModifierToken::kSuper: canon = "super"; break;
            case ModifierToken::kUnknown: return lower;   // unknown token: keep the raw spelling visible
        }
        // Repeated modifiers ("ctrl+ctrl+c") must collapse to one identity --
        // ParseKeySpec's bool flags are naturally idempotent.
        if (std::find(modifiers.begin(), modifiers.end(), canon) == modifiers.end()) {
            modifiers.push_back(canon);
        }
    }
    const auto has = [&](const char* m) {
        return std::find(modifiers.begin(), modifiers.end(), m) != modifiers.end();
    };
    // With ctrl, a letter's case is lost: the control byte has none, so
    // "ctrl+shift+c" parses to exactly "ctrl+c" (and ctrl+alt the same).
    // With alt alone, shift is a different key (ESC C, not ESC c).
    if (IsSingleLetter(parts.back()) && has("ctrl")) {
        modifiers.erase(std::remove(modifiers.begin(), modifiers.end(), "shift"),
                        modifiers.end());
    }
    std::sort(modifiers.begin(), modifiers.end());
    std::string out;
    for (const auto& m : modifiers) {
        out += m;
        out += '+';
    }
    // Merge base-key aliases (esc/escape, return/enter, ...) onto one
    // canonical spelling -- see NamedKeyAliases()'s comment.
    std::string base = parts.back();
    if (const auto it = NamedKeyAliases().find(base); it != NamedKeyAliases().end()) {
        base = it->second;
    }
    out += base;

    if (modifiers.size() == 1 && modifiers.front() == "ctrl") {
        if (const auto it = CtrlLetterAliases().find(base); it != CtrlLetterAliases().end()) {
            return it->second;
        }
    }
    if (modifiers.size() == 2 && has("ctrl") && has("alt")) {
        if (const auto it = CtrlAltLetterAliases().find(base);
            it != CtrlAltLetterAliases().end()) {
            return it->second;
        }
    }
    return out;
}

std::vector<Event> ParseKeySpec(const std::string& spec) {
    const std::string lower = ToLower(spec);
    if (lower.empty()) return {};

    auto split = Split(lower, '+');
    if (!split) return {};   // "+a", "ctrl++a": malformed, never a guess
    std::vector<std::string> parts = std::move(*split);
    const std::string base = parts.back();
    parts.pop_back();

    bool ctrl = false, alt = false, shift = false;
    for (const auto& modifier : parts) {
        switch (ClassifyModifier(modifier)) {
            case ModifierToken::kCtrl: ctrl = true; break;
            case ModifierToken::kAlt: alt = true; break;
            case ModifierToken::kShift: shift = true; break;
            case ModifierToken::kSuper: return {};   // never delivered; UnmappedKeyHint says so
            case ModifierToken::kUnknown: return {};   // an unrecognized modifier is "no mapping", not a guess
        }
    }

    // Tab/BackTab: ambiguous multi-byte combos that predate this parser and
    // must keep byte-identical candidates -- no general rule derives these
    // (they are workarounds for what specific terminals actually send
    // without the kitty keyboard protocol / CSI-u). Keyed on the PARSED
    // modifier set, not the raw spec string: "shift+ctrl+tab" (reordered)
    // and "control+tab" (the alias every other modifier already accepts)
    // must match identically to "ctrl+shift+tab" and "ctrl+tab". shift+tab
    // ("backtab") also lists FTXUI's own Event::TabReverse, since legacy
    // terminals send the CSI Z sequence FTXUI already decodes to that
    // constant -- both candidates listed so a Match() succeeds on whichever
    // arrives.
    // The kitty keyboard protocol reports these as CSI 9;<mod>u, listed
    // beside the modifyOtherKeys form.
    if (base == "tab") {
        if (alt) return {};   // alt+tab and combinations: no known encoding
        if (ctrl && shift) {
            return {Event::Special("\x1b[27;6;9~"), Event::Special("\x1b[9;6u")};
        }
        if (ctrl) return {Event::Special("\x1b[27;5;9~"), Event::Special("\x1b[9;5u")};
        if (shift) {
            return {Event::TabReverse, Event::Special("\x1b[27;2;9~"),
                    Event::Special("\x1b[9;2u")};
        }
        // unmodified "tab" falls through to the NamedKeys() lookup below.
    }

    // Arrow keys: the xterm CSI 1;<mod> form for every modifier set a
    // terminal encodes that way -- what FTXUI's own Arrow*Ctrl constants
    // are (Event::ArrowUpCtrl is Event::Special("\x1B[1;5A")), and what the
    // kitty protocol keeps for arrows. alt is 3, alt+shift 4, ctrl 5,
    // ctrl+shift 6, shift 2. (The old ESC ESC [X alt candidate never
    // matched: FTXUI reads ESC ESC as one event and types the "[X" rest.)
    if (base == "left" || base == "right" || base == "up" || base == "down") {
        const char csi = base == "left" ? 'D' : base == "right" ? 'C' : base == "up" ? 'A' : 'B';
        if (ctrl && alt) return {};   // ctrl+alt+arrow: taken by desktops, no portable use
        if (!ctrl && !alt && !shift) {
            if (base == "left") return {Event::ArrowLeft};
            if (base == "right") return {Event::ArrowRight};
            if (base == "up") return {Event::ArrowUp};
            return {Event::ArrowDown};
        }
        return {Event::Special("\x1b[1;" + std::to_string(ModifierParameter(ctrl, alt, shift)) +
                               csi)};
    }

    // Enter/Return with a modifier: prompt_editor.cpp's newline-insert key
    // (default "prompt.newline": "alt+enter"). Unlike other named keys
    // (unmodified only, below), Alt+Enter needs every encoding a terminal
    // might emit for it -- the classic ESC-prefixed CR or LF, the kitty
    // keyboard protocol's CSI 13;3u, and xterm modifyOtherKeys' CSI
    // 27;3;13~ -- PLUS the CSI 13;2u / 27;2;13~ pair an actual Shift+Enter
    // reports on those same protocols, so either gesture inserts a newline.
    // A user whose terminal cannot distinguish macOS's plain-\r Option+Enter
    // (docs/CONFIGURATION.md) can rebind prompt.newline to "shift+enter"
    // alone (just its own two CSI-u candidates -- there is no legacy
    // encoding for bare Shift+Enter) or to any key unrelated to Enter.
    // Every other modifier set (ctrl, alt+shift, ...) has no legacy byte
    // form -- a legacy terminal sends plain CR for it -- only the two
    // extended forms, which those protocols do send.
    if (base == "enter" || base == "return") {
        if (alt && !ctrl && !shift) {
            return {Event::Character("\x1b\r"),      Event::Character("\x1b\n"),
                    Event::Special("\x1b[13;3u"),     Event::Special("\x1b[27;3;13~"),
                    Event::Special("\x1b[13;2u"),     Event::Special("\x1b[27;2;13~")};
        }
        if (ctrl || alt || shift) {
            constexpr int kEnterCode = 13;  // NOLINT(readability-magic-numbers): CR, the key's code
            return ExtendedForms(kEnterCode, ModifierParameter(ctrl, alt, shift));
        }
        // unmodified "enter"/"return" falls through to NamedKeys() below.
    }

    // Backspace with a modifier: the prompt editor's delete-word-backward
    // (prompt_editor.cpp). alt+backspace is ESC + the key's own byte -- DEL,
    // or BS where backspace sends ^H (FTXUI uniformizes a LONE 0x08 to DEL,
    // never one after ESC, so both are listed) -- or the kitty / xterm
    // modifyOtherKeys forms. Every other modifier set (ctrl, alt+shift, ...)
    // has only those two: ctrl's legacy byte is ^H, which arrives as plain
    // Backspace and cannot be told apart, and the rest have none.
    if (base == "backspace") {
        if (alt && !ctrl && !shift) {
            return {Event::Special("\x1b\x7f"), Event::Special("\x1b\x08"),
                    Event::Special("\x1b[127;3u"), Event::Special("\x1b[27;3;127~")};
        }
        if (ctrl || alt || shift) {
            constexpr int kBackspaceCode = 127;  // NOLINT(readability-magic-numbers): DEL, the key's code
            return ExtendedForms(kBackspaceCode, ModifierParameter(ctrl, alt, shift));
        }
        // unmodified "backspace" falls through to NamedKeys() below.
    }

    // Named non-alphanumeric keys: unmodified only (ctrl/alt/shift combined
    // with e.g. tab or escape have no one universal encoding beyond the
    // cases handled above).
    if (!ctrl && !alt && !shift) {
        if (const auto it = NamedKeys().find(base); it != NamedKeys().end()) return {it->second};
    }

    // F1..F12.
    if (!ctrl && !alt && !shift && base.size() >= 2 && base.front() == 'f' &&
        std::all_of(base.begin() + 1, base.end(),
                    [](unsigned char c) { return std::isdigit(c) != 0; })) {
        int n = 0;
        try {
            n = std::stoi(base.substr(1));
        } catch (const std::exception&) {
            // The digit check above only proves DECIMAL DIGITS, not range:
            // "f99999999999999" reached std::stoi and threw out_of_range --
            // straight out of a user's keybindings.json to a startup crash.
            // Out of range is just "no mapping", like every other unparsable
            // spec here.
            return {};
        }
        if (n >= 1 && static_cast<std::size_t>(n) <= kFunctionKeyCount) {
            return {FunctionKeys()[static_cast<std::size_t>(n - 1)]};
        }
    }

    // A single letter, any modifier combination. With ctrl the legacy
    // control byte has no case, so ctrl+shift+c sends what ctrl+c does
    // there; the extended forms carry the shift bit and tell them apart --
    // kitty naming the unshifted key, xterm's modifyOtherKeys the shifted
    // character, as for alt (AltCandidates).
    if (IsSingleLetter(base)) {
        const char c = base[0];
        std::vector<Event> out;
        if (ctrl) {
            out.push_back(alt ? CtrlAltLetter(c) : CtrlLetter(c));
            const int modifier = ModifierParameter(true, alt, shift);
            for (auto& form : ExtendedForms(static_cast<unsigned char>(c), modifier)) {
                out.push_back(std::move(form));
            }
            if (shift) {
                const auto upper = static_cast<unsigned char>(std::toupper(static_cast<unsigned char>(c)));
                out.push_back(ExtendedForms(upper, modifier).back());
            }
            return out;
        }
        if (alt) return AltCandidates(c, shift);
        const char typed = shift ? static_cast<char>(std::toupper(static_cast<unsigned char>(c))) : c;
        return {Event::Character(std::string(1, typed))};
    }

    // A single digit: alt+digit (ESC + digit, and the extended forms) and
    // plain digit are well-defined; ctrl+digit and shift+digit have no
    // single standard byte encoding across terminals/layouts (unlike a
    // letter, where shift just changes case, a digit's shifted form is a
    // different, layout-dependent symbol -- US shift+5 sends '%', not a
    // distinguishable "shifted 5"), so both are left unmapped rather than
    // guessed.
    if (base.size() == 1 && std::isdigit(static_cast<unsigned char>(base[0]))) {
        if (alt && !ctrl && !shift) return AltCandidates(base[0], /*shift=*/false);
        if (!ctrl && !alt && !shift) return {Event::Character(base)};
        return {};
    }

    // alt+punctuation ("alt+," / "alt+."): ESC + the character, which FTXUI
    // delivers as one two-byte event, and the extended forms. Not the
    // characters that open a longer sequence after ESC ('[' CSI, ']' OSC,
    // ...): FTXUI's parser waits for the rest, so the press is lost or
    // swallows the next key. Plain punctuation is the typed character, as a
    // plain letter is -- for a key a view takes while it has the keyboard
    // (a list's "/"); bound globally it would take the character from the
    // prompt. ctrl/shift with punctuation have no layout-independent
    // encoding.
    if (base.size() == 1 && std::ispunct(static_cast<unsigned char>(base[0])) != 0) {
        if (alt && !ctrl && !shift && !OpensEscapeSequence(base[0])) {
            return AltCandidates(base[0], /*shift=*/false);
        }
        if (!alt && !ctrl && !shift) return {Event::Character(base)};
        return {};
    }

    return {};
}

bool KeysCollide(const std::string& a, const std::string& b) {
    if (a.empty() || b.empty()) return false;
    // A spec that maps to no key is never pressed, so it fights nothing --
    // its own "no key mapping" warning says what is wrong with it.
    const auto left = ParseKeySpec(a);
    const auto right = ParseKeySpec(b);
    if (left.empty() || right.empty()) return false;
    if (NormalizeKeySpec(a) == NormalizeKeySpec(b)) return true;
    return std::any_of(left.begin(), left.end(), [&](const Event& event) {
        return std::find(right.begin(), right.end(), event) != right.end();
    });
}

std::string UnmappedKeyHint(const std::string& spec) {
    const std::string lower = ToLower(spec);
    if (lower.empty()) return "";
    const auto split = Split(lower, '+');
    if (!split) return "an empty part between '+' signs";
    const auto& parts = *split;
    bool alt = false;
    for (std::size_t i = 0; i + 1 < parts.size(); ++i) {
        switch (ClassifyModifier(parts[i])) {
            case ModifierToken::kSuper:
                return "terminals do not pass Cmd/Super/Windows-key chords to programs -- "
                       "use ctrl or alt";
            case ModifierToken::kUnknown:
                return "'" + parts[i] + "' is not a modifier (ctrl, alt/option/meta, shift)";
            case ModifierToken::kAlt: alt = true; break;
            default: break;
        }
    }
    // "space" is the one named key that is a single byte: ESC+' ' opens a
    // sequence too, and alt+space went unmapped with no reason.
    const std::string base = parts.back() == "space" ? " " : parts.back();
    if (alt && base.size() == 1 && OpensEscapeSequence(base[0])) {
        return "after ESC, '" + base + "' starts a terminal escape sequence -- pick another key";
    }
    // A key that maps alone but not with these modifiers (ctrl+1, alt+tab,
    // ctrl+alt+left): the terminal sends nothing that tells the chord apart.
    if (parts.size() > 1 && ParseKeySpec(spec).empty() && !ParseKeySpec(parts.back()).empty()) {
        return "terminals send no code of its own for this combination -- pick another key";
    }
    return "";
}

}  // namespace minimal::client
