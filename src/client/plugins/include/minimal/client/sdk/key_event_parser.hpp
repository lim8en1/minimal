#pragma once

// Turns a keybindings.json key spec ("ctrl+shift+tab", "alt+j", "f5", "q")
// into every ftxui::Event a terminal might actually send for it.
//
// Before this, app.cpp's KeyToEvents was a closed if-ladder over twelve
// literal key names (ARCHITECTURE.md/the customization surface promises
// keybindings.json as real remapping precisely BECAUSE terminals disagree on
// what they can encode -- "write user config" only means something if the
// config can name more than twelve keys). Anything else -- ctrl+p, f2,
// alt+j -- matched nothing; the startup warning ("no key mapping for
// 'action' -> 'key'") was honest about the gap but did not close it.
//
// grammar: key := modifier* base
//   modifier := "ctrl" (or "control") | "alt" (or "option"/"opt" -- the Mac
//               key's name -- or "meta", the Emacs/X11 name for the key
//               that sends ESC) | "shift", joined by '+', any order,
//               repeats ignored. "cmd"/"command"/"super"/"win" are
//               recognized only to be refused: terminals keep those chords
//               (UnmappedKeyHint).
//   base     := a single a-z/0-9 character, an F-key ("f1".."f12"), a
//               named key (see the .cpp for the full table), or a
//               punctuation character -- plain ("/", the typed character,
//               for a key a view takes while it has the keyboard) or with
//               alt ("alt+,"), except, with alt, one that opens a longer
//               sequence after ESC ('[', ']', '#', '%', '(', ')', '*', '+',
//               space): FTXUI waits for the rest of the sequence, so those
//               presses are refused. '+' is the
//               separator and cannot be a base at all. alt+shift+o/p/n
//               ('O', 'P', 'N' after ESC open SS3/DCS/SS2 the same way) are
//               accepted, but match only in their kitty / modifyOtherKeys
//               encodings, never the legacy ESC-prefixed one.
//
// Terminal encoding is genuinely ambiguous for some combinations, so
// ParseKeySpec returns every candidate encoding it knows of for the spec --
// the legacy ESC-prefixed / control-byte form plus, where one exists, the
// kitty keyboard protocol's and xterm modifyOtherKeys' -- and the caller
// matches any of them (ResolvedKeymap::Matches, PromptEditorHost::Matches).
// An empty vector means "no mapping": the spec is malformed or names a key
// no terminal encodes portably (ctrl+digit, ctrl+alt+arrow, alt+tab).
//
// macOS: Option+letter types a character (å, ∫, ©) unless the terminal
// sends Option as Meta/Esc+, and those characters are text, never bindings
// -- alt bindings need that setting (or a kitty-protocol terminal).

#include <string>
#include <vector>

#include <ftxui/component/event.hpp>

namespace minimal::client {

std::vector<ftxui::Event> ParseKeySpec(const std::string& spec);

// The collision identity of a key spec: modifier spellings are canonicalized
// ("control" -> ctrl; "option"/"opt"/"meta" -> alt; "cmd"/"command"/"win"
// -> super) and sorted, shift is dropped where it changes nothing (ctrl on a
// letter), and a spec whose bytes are another key's WHOLE event takes that
// key's name: ctrl+j/m -> enter, ctrl+i -> tab, ctrl+h -> backspace (FTXUI
// uniformizes \r and 0x08 to \n and DEL on input), ctrl+alt+j/m ->
// alt+enter, ctrl+alt+h -> alt+backspace, ctrl+alt+i -> alt+tab.
// Informational only: used for startup warnings, never for event matching
// (ParseKeySpec owns that).
std::string NormalizeKeySpec(const std::string& spec);

// Whether two key specs fight over one press: the same collision identity,
// or any parsed candidate in common -- which catches what no alias table
// lists. Empty specs (unbound), and specs that parse to nothing (never
// pressed; their own warning names them), collide with nothing.
bool KeysCollide(const std::string& a, const std::string& b);

// Why `spec` parses to nothing, for the startup warning: a Cmd/Super
// chord, an unknown modifier, a character that opens an escape sequence
// after ESC, a malformed spec, modifiers on a key no terminal encodes them for. Empty when there is nothing more specific to
// say than "no mapping".
std::string UnmappedKeyHint(const std::string& spec);

}  // namespace minimal::client
