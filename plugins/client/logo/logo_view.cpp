#include "logo_view.hpp"

#include <ftxui/screen/terminal.hpp>

#include <algorithm>
#include <cstdio>
#include <stdexcept>
#include <utility>

#include "logo_generator.hpp"
#include "minimal/common/abi_tag.hpp"
#include "minimal/common/config_reader.hpp"
#include "minimal/common/plugin_config_label.hpp"
#include "minimal/common/utf8.hpp"
#include "minimal/client/sdk/utf8.hpp"
#include "policy.hpp"

namespace minimal::logo {
namespace {

using client::Theme;

// A charset is a pool of PRINTABLE, one-column glyphs emitted one-per-cell into terminal
// output. Control bytes and invalid UTF-8 fragments would otherwise land in
// the frame verbatim (config-authored, so a mistake here is the operator's
// own, but it still garbles the render). Invalid entries are dropped with a
// warning rather than refusing the whole config.
// One code point that draws nothing: the Unicode White_Space characters a
// charset could hold (one column wide, unlike the ideographic space) and the
// blank braille pattern.
bool IsBlankGlyph(std::string_view glyph) {
    std::size_t at = 0;
    const char32_t cp = common::Utf8Decode(glyph, at);
    return cp == U' ' || cp == U'\u00A0' || cp == U'\u1680' ||
           (cp >= U'\u2000' && cp <= U'\u200A') || cp == U'\u2028' || cp == U'\u2029' ||
           cp == U'\u202F' || cp == U'\u205F' || cp == U'\u2800';
}

bool IsPrintableUtf8Glyph(const std::string& glyph) {
    if (glyph.empty()) return false;
    // Decode one UTF-8 sequence, leniently: any byte < 0x20 or 0x7F is a
    // control character; any continuation structure that does not parse is a
    // fragment. Multi-byte sequences are accepted wholesale (the generator
    // slices per cell the same way it slices its own pools).
    for (const char c : glyph) {
        if (static_cast<unsigned char>(c) < ' ' || c == '\x7F') return false;  // C0, DEL
    }
    // Well-formed only: an overlong form or an encoded surrogate decodes
    // leniently to one column, then reaches the frame as invalid UTF-8.
    if (common::ScrubUtf8(glyph) != glyph) return false;
    // A blank fills a glyph cell with nothing: the cell, or a marked style's
    // whole word, disappears.
    if (IsBlankGlyph(glyph)) return false;
    const std::size_t length = common::Utf8LeadLength(glyph.front());
    if (length == 0) return false;  // stray continuation byte as a lead
    if (glyph.size() != length) return false;
    if (!std::all_of(glyph.begin() + 1, glyph.end(), common::IsUtf8Continuation)) {
        return false;
    }
    // One cell is one column: a wide (CJK, most emoji) or zero-width
    // character would make the block's rows ragged.
    return client::Utf8ColumnWidth(glyph) == 1;
}

// Every style name the config may list: the wordmark and the block styles.
bool IsKnownStyle(const std::string& name) {
    if (name == kWordmarkStyle) return true;
    const auto& builtins = BuiltinStyles();
    return std::any_of(builtins.begin(), builtins.end(),
                       [&](const LogoStyle& style) { return style.name == name; });
}

// The byte offset of cell `cells` in a wordmark row (one code point per
// cell: spaces and braille, all one column wide).
std::size_t CellOffset(std::string_view row, std::size_t cells) {
    std::size_t offset = 0;
    for (; cells > 0 && offset < row.size(); --cells) {
        offset += std::max<std::size_t>(common::Utf8LeadLength(row[offset]), 1);
    }
    return std::min(offset, row.size());
}

// Width degradation, for both kinds of banner: art wider than the terminal
// less the margin would wrap into noise. `columns` must clear the margin
// ARITHMETICALLY, not just be positive: at 1 column an unsigned
// `columns - margin` would wrap and let full-width art through.
bool Fits(std::size_t width, int columns) {
    return columns > kArtMargin && width <= static_cast<std::size_t>(columns - kArtMargin);
}

}  // namespace

LogoConfig ParseConfig(const nlohmann::json& config) {
    LogoConfig out;
    config::Reader reader(
        config, common::PluginConfigLabel(common::kClientPluginConfigDirName, "logo"));
    out.text = reader.String("text", out.text);
    if (auto charset_value = reader.MaybeString("charset")) {
        std::string charset = std::move(*charset_value);
        // The charset is sliced PER GLYPH downstream, so it must be a
        // sequence of single valid printable UTF-8 characters. Filter
        // character by character: control bytes and fragments are dropped,
        // and a charset left empty by the filter means the style's own pool
        // is used (the empty-charset default).
        std::string cleaned;
        for (std::size_t i = 0; i < charset.size();) {
            const std::size_t length =
                std::max<std::size_t>(common::Utf8LeadLength(charset[i]), 1);
            const std::string glyph = charset.substr(i, length);
            if (IsPrintableUtf8Glyph(glyph)) cleaned += glyph;
            else std::fprintf(stderr,
                              "minimal: logo plugin: dropping a non-printable or not "
                              "one-column character from charset config\n");
            i += length;
        }
        out.charset = std::move(cleaned);
    }
    out.regenerate_per_session =
        reader.Bool("regenerate_per_session", out.regenerate_per_session);
    if (auto styles = reader.MaybeStringList("styles")) {
        // Names that match nothing are dropped with a startup warning; an
        // empty RESULT means the default (the wordmark), not an empty pool
        // that could render nothing.
        for (auto& name : *styles) {
            if (IsKnownStyle(name)) {
                out.styles.push_back(std::move(name));
            } else {
                std::fprintf(stderr, "minimal: plugin 'logo': unknown style '%s'\n",
                             name.c_str());
            }
        }
    }
    reader.Finish();
    return out;
}

const WordmarkArt* FitWordmark(int terminal_columns) {
    for (const auto& art : kWordmarkSizes) {
        if (Fits(art.width, terminal_columns)) return &art;
    }
    return nullptr;
}

LogoStartView::LogoStartView(LogoConfig config, std::uint32_t rng_seed,
                             std::function<int()> terminal_columns)
    : config_(std::move(config)),
      terminal_columns_(terminal_columns ? std::move(terminal_columns)
                                         : [] { return ftxui::Terminal::Size().dimx; }),
      rng_(rng_seed) {}

ftxui::Element LogoStartView::Render(const std::string& session_id, const Theme& theme) const {
    const auto banner = BannerFor(session_id);
    const int columns = terminal_columns_();

    ftxui::Elements lines;
    lines.push_back(Title(theme));
    if (banner.wordmark) {
        // The size is chosen per frame (a resize changes it); the art is static.
        const WordmarkArt* art = FitWordmark(columns);
        if (art == nullptr) return Fallback(theme, true);
        for (const std::string_view row : art->rows) {
            const std::size_t split = CellOffset(row, art->hash_end);
            lines.push_back(
                ftxui::hbox({ftxui::text(std::string(row.substr(0, split))) |
                                 ftxui::color(theme.ColorFor("error")),
                             ftxui::text(std::string(row.substr(split))) |
                                 ftxui::color(theme.ColorFor("banner_art"))}) |
                ftxui::hcenter);
        }
    } else {
        // No art generated (an empty title, a font with no glyph for it):
        // the plain title block, not an empty start screen.
        if (banner.art.empty() || !Fits(ArtWidth(banner.art), columns)) {
            return Fallback(theme, false);
        }
        for (const auto& line : banner.art) {
            // hcenter: the vbox's own width is set by its WIDEST row (an art
            // line, almost always) -- without this every SHORTER row (the
            // title, the hint) sat flush left inside that box instead of
            // centered against it, reading as lopsided once the enclosing
            // frame_renderer.cpp centers the whole block.
            lines.push_back(ftxui::text(line) | ftxui::color(theme.ColorFor("banner_art")) |
                            ftxui::hcenter);
        }
    }
    lines.push_back(Hint(theme));
    return ftxui::vbox(std::move(lines));
}

// BY VALUE, not reference: a reference into the mutex-protected cache_ could
// dangle once the FIFO eviction erased the entry while a caller was still
// rendering it. The art is a handful of short lines; the copy is nothing.
LogoStartView::Banner LogoStartView::BannerFor(const std::string& session_id) const {
    std::lock_guard<std::mutex> lock(mtx_);
    // A random seed per key: process start for the app-level banner (the
    // empty session id), and one per session when regenerating. With
    // regenerate_per_session=false every key resolves to the shared key, so
    // one banner serves every key regardless of query order.
    static const std::string kSharedKey;
    const std::string& cache_key = config_.regenerate_per_session ? session_id : kSharedKey;
    if (auto cached = cache_.find(cache_key); cached != cache_.end()) return cached->second;

    if (cache_.size() >= kCacheCap && !cache_order_.empty()) {
        cache_.erase(cache_order_.front());
        cache_order_.pop_front();
    }
    const auto seed = rng_();
    // Into the map first: a throw from Generate leaves the FIFO naming only
    // keys the map holds, or an eviction would erase nothing and let it grow.
    const Banner& banner = cache_.emplace(cache_key, Generate(seed)).first->second;
    cache_order_.push_back(cache_key);
    return banner;
}

LogoStartView::Banner LogoStartView::Generate(std::uint32_t seed) const {
    // The style pool: the config's allowed set, or the wordmark. The wordmark
    // spells only the default text, so a custom text drops it -- and a pool
    // left empty by that means every block style.
    std::vector<std::string> pool = config_.styles;
    if (pool.empty()) pool.emplace_back(kWordmarkStyle);
    if (config_.text != kDefaultText) {
        std::erase(pool, std::string(kWordmarkStyle));
        if (pool.empty()) {
            for (const auto& style : BuiltinStyles()) pool.push_back(style.name);
        }
    }

    std::uniform_int_distribution<std::size_t> pick(0, pool.size() - 1);
    const std::string& style = pool[pick(rng_)];
    if (style == kWordmarkStyle) return {.wordmark = true, .art = {}};

    // The pool already holds only known block styles: no allowed-set
    // restriction to pass on (the config's list may name the wordmark,
    // which the generator does not know).
    GenerateOptions options;
    options.text = config_.text;
    options.charset = config_.charset;
    try {
        return {.wordmark = false, .art = GenerateLogo(options, style, seed)};
    } catch (const std::exception&) {
        // Unrenderable text or a broken charset is a config problem, not a
        // render-time surprise: no banner, not a crash. The host's
        // containment would log per frame; this logs nothing per frame.
        return {};
    }
}

// The plain title block a too-narrow terminal gets. For the wordmark it
// reads `# minimal_`, the `#` in the same colour as the art's.
ftxui::Element LogoStartView::Fallback(const Theme& theme, bool wordmark) const {
    const auto art_color = ftxui::color(theme.ColorFor("banner_art"));
    ftxui::Element word =
        wordmark ? ftxui::hbox({ftxui::text("#") | ftxui::color(theme.ColorFor("error")),
                                ftxui::text(" " + config_.text + "_") | art_color})
                 // paragraph(): text() on a terminal narrower than it is
                 // cropped from both edges (see Hint).
                 : ftxui::paragraph(config_.text) | art_color;
    return ftxui::vbox({Title(theme), std::move(word) | ftxui::bold | ftxui::hcenter, Hint(theme)});
}

// The title block above the art -- the word in caps plus the version the
// RUNNING binary reports, never one hardcoded into the plugin. The byline is
// fixed: like the version, it is NOT configurable. hcenter on each line
// independently -- see the art-line comment in Render().
ftxui::Element LogoStartView::Title(const Theme& theme) const {
    static constexpr const char* kAuthor = "lim8en1";
    // paragraph(), not text(): the same symmetric-crop bug Hint's comment
    // documents -- text() fixed-width on a narrow terminal cropped from BOTH
    // edges, losing the title's own FRONT ("NIMAL v…").
    return ftxui::vbox(
        {ftxui::paragraph("MINIMAL v" + std::string(common::Version())) | ftxui::bold |
             ftxui::color(theme.ColorFor("banner_art")) | ftxui::hcenter,
         ftxui::paragraph(std::string("   by ") + kAuthor) |
             ftxui::color(theme.ColorFor("banner_hint")) | ftxui::hcenter});
}

// paragraph(), not text(): text() reports its full length as a fixed width
// requirement, so on a narrow terminal the enclosing `| center`
// (frame_renderer.cpp) crops it SYMMETRICALLY from both edges -- which is why
// this line used to lose its own FRONT ("ype here" instead of "type here"),
// not just its tail. paragraph() wraps to whatever width the block actually
// gets instead of being cropped.
ftxui::Element LogoStartView::Hint(const Theme& theme) const {
    return ftxui::paragraph(
               "typing starts a session; ctrl+o opens the session picker;\n"
               "/model and /agent choose what a session starts with") |
           ftxui::color(theme.ColorFor("banner_hint")) | ftxui::hcenter;
}

}  // namespace minimal::logo
