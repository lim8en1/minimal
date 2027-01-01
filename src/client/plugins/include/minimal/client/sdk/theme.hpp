#pragma once

#include <cstdint>
#include <filesystem>
#include <optional>
#include <string>
#include <string_view>
#include <tuple>
#include <unordered_map>
#include <vector>

#include <ftxui/dom/elements.hpp>
#include <ftxui/screen/color.hpp>

#include "minimal/client/sdk/color_downsample.hpp"

namespace minimal::client {

// "#rrggbb" or "#rgb" -> its channels; nullopt for anything else. The one
// color-literal parser: theme loading (which turns nullopt into a load error
// naming the role) and a picker row's own tint (which falls back silently).
std::optional<std::tuple<uint8_t, uint8_t, uint8_t>> TryParseHexColor(std::string_view value);

// A loaded theme: role/category name -> color, downsampled at load to what the
// terminal can display. Roles are open-ended -- the syntax highlighter and the
// views name them, and a theme may carry roles nothing in this build reads yet
// (kept, not rejected: a theme shared with a newer build must stay loadable).
class Theme {
public:
    // Loads <themes_dir>/<name>.json. Throws std::runtime_error naming the file
    // and the offending key on unreadable or malformed content -- except a
    // plugin section's value that is not a string (or a section that is not
    // an object): tolerated, logged and skipped.
    static Theme Load(const std::filesystem::path& themes_dir, const std::string& name,
                      ColorDepth depth, const std::vector<std::string>* known_plugins = nullptr);

    // Parses a theme document directly. The test seam; Load() is this over a file.
    // `known_plugins`, when given, feeds the naming_model rule for plugin
    // sections: a `sections` entry naming no loaded plugin is WARNED about
    // (its roles are unreachable), while section roles themselves merge AFTER
    // the core roles -- a plugin section can never shadow a core role.
    static Theme Parse(std::string_view json, ColorDepth depth,
                       const std::vector<std::string>* known_plugins = nullptr);

    // The color for a role, or Color::Default when the theme does not set it.
    // Missing roles fall back rather than failing: a partially-written theme is
    // usable, and every call site would otherwise duplicate the fallback.
    ftxui::Color ColorFor(std::string_view role) const;

    // ColorFor(role), or ColorFor(fallback) when the theme does not set `role`.
    // For the semantic chrome roles (`tool`, `success`, `cursor`) that newer
    // themes define and older ones do not: an older theme keeps its previous
    // look instead of dropping to the terminal default.
    ftxui::Color ColorForOr(std::string_view role, std::string_view fallback) const;

    // Loaded: the file's name (<name>.json's <name>, what a theme is chosen
    // by); parsed: the document's "name".
    const std::string& name() const { return name_; }
    // Number of roles the theme defines. Visible for tests.
    std::size_t size() const { return colors_.size(); }
    // The depth the roles were downsampled to, for colors that arrive from
    // outside the theme (agent preset colors) and must be degraded the same way.
    ColorDepth depth() const { return depth_; }
    // Process-wide generation counter: every Load/Parse stamps a fresh value.
    // RunTui's /theme path swaps the LIVE Theme object's contents in place
    // (`theme = std::move(loaded)`), so consumers holding a reference see a
    // changed palette with no pointer change -- a per-frame cache keyed only
    // on state would keep stale colors until an unrelated rebuild. An epoch
    // in the cache key (frame_renderer's tools panel) detects the swap.
    uint64_t epoch() const { return epoch_; }

private:
    std::string name_;
    ColorDepth depth_ = ColorDepth::Truecolor;
    // Transparent hash + equality: ColorFor(string_view) looks up WITHOUT
    // constructing a std::string key per call (called per frame by the bars
    // and per highlight span stream).
    struct TransparentHash {
        using is_transparent = void;
        std::size_t operator()(std::string_view v) const {
            return std::hash<std::string_view>{}(v);
        }
    };
    struct TransparentEqual {
        using is_transparent = void;
        bool operator()(std::string_view a, std::string_view b) const { return a == b; }
    };
    std::unordered_map<std::string, ftxui::Color, TransparentHash, TransparentEqual> colors_;
    // See epoch(). Stamped by Load/Parse from a process-wide counter; a
    // default-constructed Theme is epoch 0 (no consumer caches anything
    // against it before bootstrap builds the real one).
    uint64_t epoch_ = 0;
};

// The focused-row style for pickers and option lists: the `cursor` role
// (falling back to row_focused) on status_bar_bg, so the cursor follows the
// theme instead of swapping the
// terminal's own fg/bg. Falls back to `inverted` when either role is unset (a
// partial theme, or ColorDepth::None) -- a cursor must never vanish.
ftxui::Decorator SelectionStyle(const Theme& theme);

// The prompt caret's cell: the `cursor` role (falling back to row_focused) as
// the BACKGROUND, status_bar_bg on top -- a block painted into the frame
// itself, so the caret stays visible whatever the terminal's own cursor
// shape, blink phase or window focus. Falls back to `inverted` like
// SelectionStyle -- a caret must never vanish either.
ftxui::Decorator CaretStyle(const Theme& theme);

// A badge in the tool color -- another session's question, marked in a
// prompt: `on_tool` text (falling back to `background`) on `tool` (falling
// back to syntax_function). A theme that sets neither text role has one
// derived from its tool color when it loads -- black or white, whichever
// contrasts more, never under 4.5:1 -- and one with no tool color gets
// plain `inverted`: a badge must never fade into its own fill.
ftxui::Decorator ToolBadgeStyle(const Theme& theme);

// Secondary text -- hints, footers, gutters, collapse affordances: the `muted`
// role, falling back to system_message. The one resolution rule: every
// de-emphasized element uses MutedColor or the Muted() decorator. This
// replaces SGR `dim`, which the terminal renders however it likes
// (unreadable in practice). With neither role set (NO_COLOR) it is a no-op:
// plain text, never dim.
ftxui::Color MutedColor(const Theme& theme);
ftxui::Decorator Muted(const Theme& theme);

// Paints `bg` into every cell the element leaves at the terminal-default
// background, AFTER the element renders -- so it also reaches cells a Modal's
// clear_under reset. Default `bg` is a no-op: transparent terminals keep
// showing through (the mid-tone themes rely on that).
ftxui::Decorator FillBackground(ftxui::Color bg);

}  // namespace minimal::client
