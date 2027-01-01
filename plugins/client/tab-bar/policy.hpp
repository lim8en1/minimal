#pragma once

// tab-bar policy: every value here is a judgment call, not a fact or a
// derivation, and states why it is what it is. See ARCHITECTURE.md
// "Policy constants".

namespace minimal::client::tab_bar {

// "«123! " / " !123»": digits, the glyph, the '!' when a hidden tab waits on
// the user, plus a hair of room. Fixed rather than measured: a count wider
// than this is 1000+ tabs.
inline constexpr int kOverflowMarkerWidth = 6;

// A tab name's column cap: an even share of the width less a label's usual
// chrome (index, glyphs, markers, separator), clamped -- past 32 a name is
// a sentence, and under 12 most names are cut to nothing useful. On a
// terminal narrower than a minimum cell the floor gives way to the width.
inline constexpr int kTabLabelChromeColumns = 10;
inline constexpr int kTabNameMinColumns = 12;
inline constexpr int kTabNameMaxColumns = 32;

}  // namespace minimal::client::tab_bar
