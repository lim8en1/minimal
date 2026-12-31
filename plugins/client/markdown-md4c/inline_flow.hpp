#pragma once

#include <array>
#include <cstddef>
#include <cstdint>
#include <memory>
#include <span>
#include <string_view>

#include <ftxui/dom/elements.hpp>
#include <ftxui/screen/color.hpp>

namespace minimal::client::markdown_md4c {

// What the decorators around one word set on every cell of its box.
struct CellStyle {
    // A fact, not a choice: the colour decorators a word can carry are an
    // annotation's mute, math's mute and code's colour.
    static constexpr std::size_t kMaxColors = 3;   // NOLINT(readability-magic-numbers)

    // Adds the next colour inward; past kMaxColors it is dropped.
    void AddColor(ftxui::Color color);
    // The foreground colours, the outermost decorator's first: each paints
    // the box before what it wraps draws, so the innermost one shows.
    std::span<const ftxui::Color> Colors() const { return {colors_.data(), color_count_}; }

    bool bold = false;
    bool italic = false;
    bool strikethrough = false;
    bool underlined = false;

    bool operator==(const CellStyle& other) const;

private:
    std::array<ftxui::Color, kMaxColors> colors_{};
    std::size_t color_count_ = 0;
};

class InlineFlowNode;

// One line of inline text, laid out as ftxui's flexbox of one element per
// word laid it out -- the same wrapping, cell for cell -- but holding the
// line's text once: a flexbox cost about 450 bytes a word, for every word of
// every message in a tab's scrollback.
//
// The line is a row of items, each what was one flexbox child: a word, or a
// word md4c delivered in pieces (`code`, then ","), which the flexbox held as
// hbox({piece, piece}) so it never wrapped between them.
class InlineFlow {
public:
    InlineFlow();
    // One builder per node: a copy would add to the node another holds.
    InlineFlow(const InlineFlow&) = delete;
    InlineFlow& operator=(const InlineFlow&) = delete;

    // Text drawn as ftxui::text(text) inside `style`'s decorators. `glued`:
    // it continues the previous item, as hbox({previous, it}); else, or
    // after an element item (which is whole), it starts an item. `text`
    // holds no newline (an element item carries one).
    void AddText(std::string_view text, const CellStyle& style, bool glued);

    // An item that is an Element of its own: a word that may break
    // mid-word, a text holding a newline.
    void AddElement(ftxui::Element item);

    ftxui::Element Build() &&;

private:
    std::shared_ptr<InlineFlowNode> node_;
};

}  // namespace minimal::client::markdown_md4c
