#pragma once

#include <cstdint>

#include <ftxui/screen/color.hpp>

namespace minimal::client {

// What the terminal can actually display. Themes are authored in truecolor and
// degraded automatically: authored once, mapped down at load time.
enum class ColorDepth { None, Truecolor, Palette256, Palette16 };

// Reads the environment (COLORTERM, TERM, NO_COLOR, TERM_PROGRAM), first rule
// that matches: NO_COLOR (set and
// non-empty, the de-facto standard) or TERM=dumb disable color entirely;
// COLORTERM "truecolor"/"24bit" is truecolor; so is a TERM naming a
// truecolor terminal or a "-direct" entry (kitty, alacritty, wezterm, foot,
// ghostty), or a TERM_PROGRAM that is one (iTerm.app, WezTerm, vscode, ...);
// TERM containing "256color" is 256; else 16. Checked ONCE at startup, not
// per render.
ColorDepth DetectColorDepth();

// The env-reading split out so the decision is testable without mutating the
// process environment. Any pointer may be null (variable unset).
ColorDepth ColorDepthFromEnv(const char* colorterm, const char* term,
                             const char* no_color = nullptr,
                             const char* term_program = nullptr);

// Truecolor -> the nearest palette entry for the given depth. Identity for
// Truecolor; Color::Default (no color sequence at all) for None. Nearest means smallest squared RGB distance, with the 256-color
// gray ramp considered alongside the 6x6x6 cube.
ftxui::Color Downsample(uint8_t r, uint8_t g, uint8_t b, ColorDepth depth);

}  // namespace minimal::client
