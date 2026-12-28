#pragma once

// ui-kit policy: every value here is a judgment call, not a fact or a
// derivation, and states why it is what it is. See ARCHITECTURE.md
// "Policy constants".

#include <chrono>
#include <cstddef>
#include <cstdint>

#include "minimal/common/units.hpp"

namespace minimal::client::ui_kit {

// A picker menu's scrolling height.
inline constexpr int kMenuMaxHeight = 20;
// Modals: the default width (the body's hints get 78 columns inside a
// 2-column margin); rows reserved around a modal body (borders and the
// pinned hint line, plus slack for the tab bar and editor it overlays); a
// body always gets at least the minimum.
inline constexpr int kModalMaxWidth = 82;
inline constexpr int kModalFrameRows = 3;
inline constexpr int kModalOverlaySlackRows = 3;
// A window()'s top and bottom border: what a modal's inside height leaves
// out of the terminal's (ModalInnerHeight).
inline constexpr int kModalBorderRows = 2;
inline constexpr int kMinModalBodyRows = 2;
// A modal's pinned rows (ModalFrame's `pinned`: a selected row's details, the
// last outcome) take at most this many rows.
inline constexpr int kModalPinnedMaxRows = 8;
// The schema form (/config): a field's label and value columns -- room for a
// dotted key and a typical value; longer ones are clipped, the full value is
// one keypress away in the editor.
inline constexpr std::size_t kSchemaFormLabelWidth = 28;
inline constexpr std::size_t kSchemaFormValueWidth = 30;

// The list widget: the rows an embedded list draws when its host does not
// say how tall its panel is (HostUi::PanelRows answering 0) -- a panel's
// usual height less its header; the rows a finder's chrome takes from its
// window (the text line, the controls, two rules, the hint line); the
// columns each tree level indents by (the fold glyph's width).
inline constexpr int kListDefaultRows = 10;
inline constexpr int kListFinderChromeRows = 5;
inline constexpr int kListIndentColumns = 2;
// A drop-down's choice in a compact header: what a few short chips leave of
// a side column's 30 columns, so the row is not cut at its edge.
inline constexpr std::size_t kCompactChoiceColumns = 6;
// What a finder's hint line wraps short of the window's width: its two
// borders and a column of padding each side.
inline constexpr int kListFinderSideColumns = 4;

}  // namespace minimal::client::ui_kit
