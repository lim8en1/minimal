// logo -- the bundled start view: the `wordmark` banner by default, or a
// random ASCII banner per session from the generated block styles.
//
// The FIRST bundled client plugin, exercising exactly the surface a
// third-party plugin would: one StartView registration, art of the plugin's
// own (wordmark_art.hpp, logo_generator.{hpp,cpp}), colors from theme roles,
// config from this plugin's client-plugins.d/logo.json. The view itself is in
// logo_view.{hpp,cpp}.
//
// RANDOMNESS (block styles): every start (and, by default, every new
// session) gets a different banner -- a random style from the allowed pool,
// and a random fill character per glyph cell. The art is generated ONCE per
// session id and cached: Render runs at ~20 Hz, and regenerating per frame
// would re-randomize the banner faster than anyone could read it.
//
// DEGRADE: a terminal narrower than the art renders a plain styled text
// fallback instead of wrapped glyphs. Every render path is also covered by
// the host's throw containment, but the plugin throws nothing by design.

#include <chrono>
#include <cstdint>
#include <cstdio>
#include <exception>
#include <memory>
#include <random>
#include <utility>

#include <ftxui/screen/terminal.hpp>

#include "logo_generator.hpp"
#include "logo_view.hpp"
#include "minimal/client/sdk/client_plugin_abi.h"
#include "minimal/client/sdk/host.hpp"
#include "minimal/common/abi_tag.hpp"

namespace plugins = minimal::client::plugins;

namespace {

// The banner's randomness is cosmetic: a random_device that throws (no
// entropy source) or is unavailable must not fail a bundled plugin -- which
// refuses the TUI's start -- so the clock stands in.
std::uint32_t Seed() {
    try {
        std::random_device device;
        return device();
    } catch (const std::exception&) {
        return static_cast<std::uint32_t>(
            std::chrono::steady_clock::now().time_since_epoch().count());
    }
}

}  // namespace

extern "C" {

MINIMAL_CLIENT_PLUGIN_ABI_SYMBOLS("logo")

void minimal_client_plugin_register_start_views(
    plugins::StartViewRegistry& registry,
    const plugins::ClientPluginRegistrationContext& context) {
    auto config = minimal::logo::ParseConfig(context.config);
    // Still registered: the view draws a text it has no art for as its plain
    // title block (LogoStartView::Fallback), which beats no start view.
    if (config.text.empty()) {
        std::fprintf(stderr, "minimal: plugin 'logo': an empty text has no art -- "
                             "showing the plain title only\n");
    } else if (!minimal::logo::CanRender(config.text)) {
        std::fprintf(stderr, "minimal: plugin 'logo': no glyph for some character of '%s' -- "
                             "showing it as plain text\n",
                     config.text.c_str());
    }
    // The art fits the tab body, which a side view docked beside it narrows
    // (HostUi::MainColumns); unknown, the terminal's width.
    auto columns = [ui = context.ui] {
        const int main = ui != nullptr ? ui->MainColumns() : 0;
        return main > 0 ? main : ftxui::Terminal::Size().dimx;
    };
    registry.Register(std::make_unique<minimal::logo::LogoStartView>(std::move(config), Seed(),
                                                                     std::move(columns)));
}

}  // extern "C"
