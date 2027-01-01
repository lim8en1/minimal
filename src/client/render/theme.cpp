#include "minimal/client/sdk/theme.hpp"

#include <algorithm>
#include <atomic>
#include <charconv>
#include <cmath>
#include <optional>
#include <stdexcept>
#include <string_view>
#include <tuple>

#include <ftxui/dom/node.hpp>
#include <ftxui/screen/screen.hpp>
#include <nlohmann/json.hpp>

#include "minimal/common/logger.hpp"
#include "minimal/common/read_file.hpp"
#include "minimal/common/units.hpp"
#include "minimal/common/policy.hpp"

namespace minimal::client {

std::optional<std::tuple<uint8_t, uint8_t, uint8_t>> TryParseHexColor(std::string_view value) {
    // "#rrggbb", or CSS shorthand "#rgb" where each digit stands for itself
    // twice ("#f80" is "#ff8800").
    constexpr std::size_t kLong = std::string_view("#rrggbb").size();
    constexpr std::size_t kShort = std::string_view("#rgb").size();
    if ((value.size() != kLong && value.size() != kShort) || value[0] != '#') return std::nullopt;
    const bool shorthand = value.size() == kShort;
    // One channel from its two hex digits. from_chars validates every digit,
    // so a valid high nibble cannot hide an invalid low one.
    const auto channel = [](char high, char low) -> std::optional<uint8_t> {
        constexpr int kHex = 16;  // NOLINT(readability-magic-numbers): hexadecimal
        const char pair[] = {high, low};
        uint8_t out = 0;
        const auto [end, error] = std::from_chars(pair, pair + 2, out, kHex);
        if (error != std::errc{} || end != pair + 2) return std::nullopt;
        return out;
    };
    const auto digit = [&](std::size_t i) { return shorthand ? value[1 + i / 2] : value[1 + i]; };
    const auto r = channel(digit(0), digit(1));
    const auto g = channel(digit(2), digit(3));
    const auto b = channel(digit(4), digit(5));
    if (!r || !g || !b) return std::nullopt;
    return std::make_tuple(*r, *g, *b);
}

namespace {

// "#rrggbb" or "#rgb". Anything else is a malformed theme, and a malformed
// theme is a load error naming the key -- silently defaulting one role would
// leave the user hunting for which of their colors is off.
std::tuple<uint8_t, uint8_t, uint8_t> ParseHexColor(std::string_view value,
                                                    std::string_view role) {
    if (const auto rgb = TryParseHexColor(value)) return *rgb;
    throw std::runtime_error("theme role '" + std::string(role) + "': color '" +
                             std::string(value) + "' is not #rrggbb or #rgb");
}

// WCAG 2 relative luminance of an sRGB color (a definition, not a policy).
double RelativeLuminance(uint8_t r, uint8_t g, uint8_t b) {
    const auto channel = [](uint8_t value) {
        // NOLINTBEGIN(readability-magic-numbers): the sRGB transfer curve
        const double c = value / 255.0;
        return c <= 0.03928 ? c / 12.92 : std::pow((c + 0.055) / 1.055, 2.4);
        // NOLINTEND(readability-magic-numbers)
    };
    // NOLINTNEXTLINE(readability-magic-numbers): WCAG 2's channel weights
    return 0.2126 * channel(r) + 0.7152 * channel(g) + 0.0722 * channel(b);
}

// Black or white text, whichever contrasts more with the fill: one of the
// two is always 4.5:1 or better (WCAG's offset is 0.05 on both ends).
std::tuple<uint8_t, uint8_t, uint8_t> TextOn(uint8_t r, uint8_t g, uint8_t b) {
    constexpr double kFlare = 0.05;  // NOLINT(readability-magic-numbers): WCAG's
    const double lum = RelativeLuminance(r, g, b);
    const bool dark_text = (lum + kFlare) / kFlare >= (1.0 + kFlare) / (lum + kFlare);
    constexpr uint8_t kFull = 255;  // NOLINT(readability-magic-numbers): white
    return dark_text ? std::tuple<uint8_t, uint8_t, uint8_t>{0, 0, 0}
                     : std::tuple<uint8_t, uint8_t, uint8_t>{kFull, kFull, kFull};
}

// FillBackground's node: lays out exactly like its child, then back-fills the
// cells still at the default background once the child has drawn.
class BackgroundFill : public ftxui::Node {
public:
    BackgroundFill(ftxui::Element child, ftxui::Color bg)
        : Node(ftxui::Elements{std::move(child)}), bg_(bg) {}

    void ComputeRequirement() override {
        Node::ComputeRequirement();
        requirement_ = children_[0]->requirement();
    }

    void SetBox(ftxui::Box box) override {
        Node::SetBox(box);
        children_[0]->SetBox(box);
    }

    void Render(ftxui::Screen& screen) override {
        Node::Render(screen);
        const int x_max = std::min(box_.x_max, screen.dimx() - 1);
        const int y_max = std::min(box_.y_max, screen.dimy() - 1);
        for (int y = std::max(box_.y_min, 0); y <= y_max; ++y) {
            for (int x = std::max(box_.x_min, 0); x <= x_max; ++x) {
                auto& cell = screen.CellAt(x, y);
                if (cell.background_color == ftxui::Color::Default) cell.background_color = bg_;
            }
        }
    }

private:
    ftxui::Color bg_;
};

}  // namespace

ftxui::Decorator SelectionStyle(const Theme& theme) {
    // `cursor`, not `attention`-valued row_focused: a cursor that looks like
    // "act on this" misreads every picker row it lands on.
    const ftxui::Color fg = theme.ColorForOr("cursor", "row_focused");
    const ftxui::Color bg = theme.ColorFor("status_bar_bg");
    if (fg == ftxui::Color::Default || bg == ftxui::Color::Default) return ftxui::inverted;
    return ftxui::color(fg) | ftxui::bgcolor(bg);
}

ftxui::Decorator CaretStyle(const Theme& theme) {
    const ftxui::Color block = theme.ColorForOr("cursor", "row_focused");
    const ftxui::Color glyph = theme.ColorFor("status_bar_bg");
    if (block == ftxui::Color::Default || glyph == ftxui::Color::Default) return ftxui::inverted;
    return ftxui::color(glyph) | ftxui::bgcolor(block);
}

ftxui::Decorator ToolBadgeStyle(const Theme& theme) {
    const ftxui::Color fill = theme.ColorForOr("tool", "syntax_function");
    if (fill == ftxui::Color::Default) return ftxui::inverted;
    // Parse derives `on_tool` for a theme that sets neither it nor
    // `background`: the terminal's default foreground on a light tool color
    // was 1.4:1 on a transparent theme.
    const ftxui::Color text = theme.ColorForOr("on_tool", "background");
    if (text == ftxui::Color::Default) return ftxui::color(fill) | ftxui::inverted;
    return ftxui::color(text) | ftxui::bgcolor(fill);
}

ftxui::Color MutedColor(const Theme& theme) {
    return theme.ColorForOr("muted", "system_message");
}

ftxui::Decorator Muted(const Theme& theme) {
    const ftxui::Color c = MutedColor(theme);
    // Not color(Default): that would reset an enclosing tint (a modal's
    // attention color) back to the terminal's foreground.
    if (c == ftxui::Color::Default) return [](ftxui::Element e) { return e; };
    return ftxui::color(c);
}

ftxui::Decorator FillBackground(ftxui::Color bg) {
    return [bg](ftxui::Element child) -> ftxui::Element {
        if (bg == ftxui::Color::Default) return child;
        return std::make_shared<BackgroundFill>(std::move(child), bg);
    };
}

Theme Theme::Parse(std::string_view json, ColorDepth depth,
                   const std::vector<std::string>* known_plugins) {
    nlohmann::json doc;
    try {
        doc = nlohmann::json::parse(json);
    } catch (const nlohmann::json::exception& e) {
        throw std::runtime_error(std::string("theme: malformed JSON: ") + e.what());
    }

    Theme theme;
    // Fresh generation per built theme (see Theme::epoch).
    static std::atomic<uint64_t> next_epoch{1};
    theme.epoch_ = next_epoch.fetch_add(1, std::memory_order_relaxed);
    theme.depth_ = depth;
    // Shape first: json::value() throws type_error (not the runtime_error
    // Theme::Load catches) on a non-object document or a non-string name.
    if (!doc.is_object()) throw std::runtime_error("theme: not a JSON object");
    if (doc.contains("name") && !doc.at("name").is_string()) {
        throw std::runtime_error("theme: \"name\" must be a string");
    }
    theme.name_ = doc.value("name", std::string{});
    if (!doc.contains("colors") || !doc.at("colors").is_object()) {
        throw std::runtime_error("theme '" + theme.name_ + "': no \"colors\" object");
    }
    std::optional<std::tuple<uint8_t, uint8_t, uint8_t>> tool_fill;
    for (const auto& [role, value] : doc.at("colors").items()) {
        if (!value.is_string()) {
            throw std::runtime_error("theme role '" + role + "': color must be a string");
        }
        const auto [r, g, b] = ParseHexColor(value.get_ref<const std::string&>(), role);
        theme.colors_.emplace(role, Downsample(r, g, b, depth));
        // The tool color as ToolBadgeStyle resolves it: `tool`, else
        // syntax_function.
        if (role == "tool" || (role == "syntax_function" && !tool_fill.has_value())) {
            tool_fill = std::tuple<uint8_t, uint8_t, uint8_t>{r, g, b};
        }
    }
    // Text on the tool color: a theme that sets neither `on_tool` nor
    // `background` (one for a transparent terminal) gets black or white,
    // whichever reads on its tool color -- never the terminal's own
    // foreground on a fill the theme painted.
    if (tool_fill.has_value() && theme.colors_.count("on_tool") == 0 &&
        theme.colors_.count("background") == 0) {
        const auto [r, g, b] = std::apply(TextOn, *tool_fill);
        theme.colors_.emplace("on_tool", Downsample(r, g, b, depth));
    }

    // Plugin sections (docs/EXTENSIBILITY.md 4.2): optional namespaced roles,
    // addressable only as `section.role` and merged AFTER the core roles, so a
    // plugin can never shadow one -- emplace keeps the first (core) entry, and
    // a dotted key colliding with an earlier section's is likewise first-wins.
    // Duplicate section NAMES cannot be detected here: a JSON object keeps one
    // entry per key, so a repeated name in one file collapses before we see it.
    const auto sections = doc.find("sections");
    if (sections != doc.end() && !sections->is_object()) {
        common::DefaultLogger().warn(
            "theme '{}': 'sections' is not an object of plugin sections; ignored", theme.name_);
    }
    if (sections != doc.end() && sections->is_object()) {
        for (const auto& [section, roles] : sections->items()) {
            if (known_plugins != nullptr &&
                std::find(known_plugins->begin(), known_plugins->end(), section) ==
                    known_plugins->end()) {
                // The naming_model rule: a section naming no loaded plugin is
                // reported, not fatal -- it may be this theme predates the
                // plugin's removal, and colors are decoration.
                common::DefaultLogger().warn(
                    "theme '{}': section '{}' names no loaded client plugin; its roles are "
                    "unreachable",
                    theme.name_, section);
            }
            // Tolerated, not fatal (colors are decoration), but said: a
            // skipped role is otherwise a color that silently never applies.
            if (!roles.is_object()) {
                common::DefaultLogger().warn(
                    "theme '{}': section '{}' is not an object of roles; skipped", theme.name_,
                    section);
                continue;
            }
            for (const auto& [role, value] : roles.items()) {
                const std::string full = section + "." + role;
                if (!value.is_string()) {
                    common::DefaultLogger().warn(
                        "theme '{}': '{}' is not a \"#rrggbb\" string; skipped", theme.name_, full);
                    continue;
                }
                // Only a FULL-key collision skips: the bare-role half of the
                // old test dropped a plugin role whose NAME matched a core
                // role -- even though it is stored under section.role and
                // could never shadow the core entry it "collided" with.
                if (theme.colors_.contains(full)) continue;
                // Skipped, not fatal, like a non-string: one bad decorative
                // color must not cost the whole theme.
                const auto rgb = TryParseHexColor(value.get_ref<const std::string&>());
                if (!rgb) {
                    common::DefaultLogger().warn(
                        "theme '{}': '{}' is not a \"#rrggbb\" color; skipped", theme.name_, full);
                    continue;
                }
                const auto [r, g, b] = *rgb;
                theme.colors_.emplace(full, Downsample(r, g, b, depth));
            }
        }
    }
    return theme;
}

Theme Theme::Load(const std::filesystem::path& themes_dir, const std::string& name,
                  ColorDepth depth, const std::vector<std::string>* known_plugins) {
    const std::filesystem::path file = themes_dir / (name + ".json");
    const common::ReadFileResult read = common::ReadFile(file, common::kMaxConfigFileBytes);
    if (!read.ok()) throw std::runtime_error("theme: " + read.error);
    try {
        // Named by its file, as ThemeNames lists it and SetTheme takes it:
        // the document's own "name" may say anything ("My Theme"), and the
        // picker's current mark compared the two.
        Theme theme = Parse(read.contents, depth, known_plugins);
        theme.name_ = name;
        return theme;
    } catch (const std::runtime_error& e) {
        throw std::runtime_error(file.string() + ": " + e.what());
    }
}

ftxui::Color Theme::ColorFor(std::string_view role) const {
    const auto it = colors_.find(role);
    return it != colors_.end() ? it->second : ftxui::Color::Default;
}

ftxui::Color Theme::ColorForOr(std::string_view role, std::string_view fallback) const {
    const auto it = colors_.find(role);
    return it != colors_.end() ? it->second : ColorFor(fallback);
}

}  // namespace minimal::client
