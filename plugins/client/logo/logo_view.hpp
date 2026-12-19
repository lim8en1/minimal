#pragma once

// The logo start view and its config, apart from the plugin's extern "C"
// entry points so the tests compile it directly and drive it at any terminal
// width.
//
// Two kinds of banner. The `wordmark` style (the default) is fixed art:
// `# minimal_` from wordmark_art.hpp at the largest size the terminal fits,
// the `#` in the theme's `error` colour. Every other style is generated
// (logo_generator.hpp): a random style from the allowed pool with a random
// fill, so each session can look different. The wordmark spells only the
// default text: with a custom `text` it is skipped and the pool's block
// styles (or, if it held only the wordmark, every block style) draw it.

#include <cstdint>
#include <deque>
#include <functional>
#include <map>
#include <mutex>
#include <random>
#include <string>
#include <string_view>
#include <vector>

#include <ftxui/dom/elements.hpp>
#include <nlohmann/json.hpp>

#include "minimal/client/sdk/views.hpp"
#include "wordmark_art.hpp"

namespace minimal::logo {

inline constexpr std::string_view kWordmarkStyle = "wordmark";
inline constexpr std::string_view kDefaultText = "minimal";

struct LogoConfig {
    std::string text = std::string(kDefaultText);
    // Allowed style names, `wordmark` or a block style; empty = the wordmark.
    std::vector<std::string> styles;
    std::string charset;               // empty = each block style's own pool
    bool regenerate_per_session = true;
};

// Strict about shape (wrong types and unknown fields throw, naming the
// field); lenient about cosmetic content -- a non-printable charset
// character or an unknown style name warns and is dropped.
LogoConfig ParseConfig(const nlohmann::json& config);

// The largest wordmark that fits `terminal_columns` with the margin, or null
// when even the smallest does not.
const WordmarkArt* FitWordmark(int terminal_columns);

class LogoStartView final : public client::plugins::StartView {
public:
    // `terminal_columns` is read per frame (the terminal can be resized);
    // the default asks FTXUI for the real terminal.
    LogoStartView(LogoConfig config, std::uint32_t rng_seed,
                  std::function<int()> terminal_columns = {});

    const client::plugins::ViewSpec& spec() const override { return spec_; }
    ftxui::Element Render(const std::string& session_id,
                          const client::Theme& theme) const override;

private:
    // What a session shows: the wordmark (sized per frame), or generated
    // art (empty when the config cannot be rendered).
    struct Banner {
        bool wordmark = false;
        std::vector<std::string> art;
    };

    Banner BannerFor(const std::string& session_id) const;
    Banner Generate(std::uint32_t seed) const;
    ftxui::Element Fallback(const client::Theme& theme, bool wordmark) const;
    ftxui::Element Title(const client::Theme& theme) const;
    ftxui::Element Hint(const client::Theme& theme) const;

    client::plugins::ViewSpec spec_{"logo.banner", "minimal banner",
                                    client::plugins::ViewPlacement::Panel, ""};
    LogoConfig config_;
    std::function<int()> terminal_columns_;
    mutable std::mutex mtx_;
    mutable std::map<std::string, Banner> cache_;
    // FIFO eviction order, kept alongside cache_ (regenerate_per_session=true
    // means one entry PER SESSION ID ever opened, unbounded for a
    // long-running client -- a session closed an hour ago has no other event
    // that would ever remove its art). kCacheCap is generous for what a
    // process realistically has open or recently open at once; eviction
    // order is FIFO, not true LRU -- simplicity over precision for a cache
    // this cheap to regenerate and this small per entry (a handful of
    // lines).
    mutable std::deque<std::string> cache_order_;
    mutable std::mt19937 rng_;  // Render is loop-thread only; the mutex covers it anyway
};

}  // namespace minimal::logo
