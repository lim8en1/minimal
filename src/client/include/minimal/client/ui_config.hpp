#pragma once

// ui.json: the client's UI config, seeded alongside keybindings.json and
// governed by the same rules -- degrade-don't-throw (a broken file is warned
// about and defaults applied, never fatal: it can only affect decoration),
// unknown keys kept by the round-trip... there is no rewrite here (the file is
// user-owned, seeded once), so "kept" means simply ignored.
//
// Keys:
//   status_segments -- {segment id: false | {"side": "left"|"right",
//     "order": int}}: hides a status-bar segment, or moves it (a field left
//     out keeps the segment's own placement). Segments place themselves; this
//     is only the user's exceptions, never seeded. Ids exist only at plugin
//     load time, so an unknown one is warned about after the load, not here.
//     `minimal status-bar` prints a complete block to start from.
//   scrollback_window_max_messages -- the per-tab scrollback window's message
//     cap (track R2: the window is a bounded sliding window, not an
//     unbounded append; loading older pages beyond the cap evicts the
//     newest-loaded pages, flagged in the view). The byte budget
//     (kScrollbackWindowMaxBytes) bounds it the same way, and is not here.
//   tool_output_buffer_bytes -- the per-tool live-stdout ring buffer's byte
//     cap, applied at append time (head + marker + tail), mirroring the
//     server's persisted-result cap.
//   side_panel -- {"width": int, "shown": bool}: the side column a side view
//     (ViewPlacement::Side) takes, and whether one opens with the TUI.
//   theme -- the name of a themes/<name>.json file (without extension), e.g.
//     "dark" or "light". A name Theme::Load cannot find falls back to the
//     terminal-default theme with a startup warning, the same degrade rule
//     as everything else here.
//
// THE ONE MANAGED WRITE. ui.json is otherwise user-owned and never rewritten
// by the client -- the exception is SaveThemePreference (which /theme uses to
// persist a runtime switch). It round-trips the whole document (every other
// key survives verbatim) and refuses to touch a file it cannot parse, the
// same rule client-plugins.json's writer follows. An empty file holds
// nothing to lose, and is written like a missing one.

#include <filesystem>
#include <map>
#include <string>

#include "minimal/client/status_layout.hpp"
#include "minimal/client/ui_policy.hpp"

namespace minimal::client {

// ui.json's side_panel: the column a side view takes.
struct SidePanelConfig {
    // Columns, border included; ui.json values outside
    // [kMinSidePanelColumns, kMaxSidePanelColumns] are warned and ignored.
    int width = kDefaultSidePanelColumns;
    // Whether the TUI starts with the first registered side view open (it
    // does not take the keyboard). Off: side views open by their key.
    bool shown = false;
};

struct UiConfig {
    // By segment id; empty = every segment where its plugin places it. A
    // malformed entry is warned about and skipped.
    std::map<std::string, StatusSegmentOverride> status_segments;

    // 0/missing = built-in default. Non-positive-int values are warned and
    // defaulted.
    int scrollback_window_max_messages = 0;
    int tool_output_buffer_bytes = 0;
    // The tools panel's (and every plugin panel's) height in rows; 0 (unset)
    // = the built-in kDefaultPanelRows. ui.json values below kMinPanelRows
    // are ignored (ui_policy.hpp).
    int panel_height = 0;
    SidePanelConfig side_panel;

    // Empty = "dark" (the built-in default).
    std::string theme;
};

UiConfig LoadUiConfig(const std::filesystem::path& config_dir);

// Sets the "theme" key in <config_dir>/ui.json to `name`, preserving every
// other key. Best-effort: a malformed ui.json, an unwritable config dir or a
// failed rename is warned about through the logger and otherwise ignored --
// the in-session theme switch has already applied, this only records it for
// the next launch. Creates the config dir when missing. Returns whether it
// was recorded: the caller tells the user when it was not, the log being
// file-only.
bool SaveThemePreference(const std::filesystem::path& config_dir, const std::string& name);

}  // namespace minimal::client
