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
//               repeats ignored. "cmd"/"super"/"win" are recognized only to
//               be refused: terminals keep those chords (UnmappedKeyHint).
//   base     := a single a-z/0-9 character, an F-key ("f1".."f12"), a
//               named key (see the .cpp for the full table), or -- with alt
//               only -- a punctuation character ("alt+,")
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
// and sorted (see the .cpp), and a bare "ctrl+<letter>" whose C0
// control byte doubles as another key's WHOLE event (ctrl+j/m -> enter,
// ctrl+i -> tab, ctrl+h -> backspace; FTXUI uniformizes \r and 0x08 to \n
// and DEL on input, so these are byte-identical matches, not near misses)
// normalizes to that key's name, so keybindings.cpp can warn when two
// bindings -- or a user binding and a default -- fight over the same
// physical key despite spelling differently. Informational only: used for startup
// warnings, never for event matching (ParseKeySpec above owns that).
std::string NormalizeKeySpec(const std::string& spec);

// Whether two key specs fight over one press: the same collision identity,
// or any parsed candidate in common -- "ctrl+alt+j" sends the very bytes
// "alt+enter" lists (ESC LF), which no spelling rule reveals. Empty specs
// (unbound) collide with nothing.
bool KeysCollide(const std::string& a, const std::string& b);

// Why `spec` parses to nothing, for the startup warning: a Cmd/Super
// chord, an unknown modifier, a character that opens an escape sequence
// after ESC, a malformed spec. Empty when there is nothing more specific to
// say than "no mapping".
std::string UnmappedKeyHint(const std::string& spec);

}  // namespace minimal::client
