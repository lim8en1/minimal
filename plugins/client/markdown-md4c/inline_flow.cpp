#include "inline_flow.hpp"

#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <limits>
#include <memory>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include <ftxui/dom/node.hpp>
#include <ftxui/dom/requirement.hpp>
#include <ftxui/dom/selection.hpp>
#include <ftxui/screen/box.hpp>
#include <ftxui/screen/screen.hpp>
#include <ftxui/screen/string.hpp>

namespace minimal::client::markdown_md4c {

void CellStyle::AddColor(ftxui::Color color) {
    if (color_count_ < kMaxColors) colors_[color_count_++] = color;
}

bool CellStyle::operator==(const CellStyle& other) const {
    return bold == other.bold && italic == other.italic && strikethrough == other.strikethrough &&
           underlined == other.underlined &&
           std::equal(Colors().begin(), Colors().end(), other.Colors().begin(),
                      other.Colors().end());
}

namespace {

// The numbers ftxui's flexbox lays out with (src/ftxui/dom/flexbox.cpp and
// flexbox_helper.cpp, 7.0.3): the width it measures at on a frame's first
// pass, the unbounded height it measures with, and the height its lines are
// fitted into. Kept, or a line too tall for them would lay out differently.
constexpr int kFlexboxFirstWidth = 6000;          // NOLINT(readability-magic-numbers)
constexpr int kFlexboxMeasureHeight = 100000;     // NOLINT(readability-magic-numbers)
constexpr int kFlexboxLinesHeight = 10000;        // NOLINT(readability-magic-numbers)

// ftxui's box_helper::Compute (src/ftxui/dom/box_helper.cpp, 7.0.3), which
// its flexbox and hbox share: not part of ftxui's API, so ported as it is --
// a line must split exactly as theirs did, down to the rounding.
struct Span {
    int min_size = 0;
    int flex_grow = 0;
    int flex_shrink = 0;
    int size = 0;
};

int SafeRatio(int value, int numerator, int denominator) {
    return static_cast<int>(static_cast<std::int64_t>(value) *
                            static_cast<std::int64_t>(numerator) /
                            std::max(static_cast<std::int64_t>(denominator), std::int64_t{1}));
}

void Distribute(Span* spans, std::size_t count, int target_size) {
    int size = 0;
    int flex_grow_sum = 0;
    int flex_shrink_sum = 0;
    int flex_shrink_size = 0;
    for (std::size_t i = 0; i < count; ++i) {
        flex_grow_sum += spans[i].flex_grow;
        flex_shrink_sum += spans[i].min_size * spans[i].flex_shrink;
        if (spans[i].flex_shrink != 0) flex_shrink_size += spans[i].min_size;
        size += spans[i].min_size;
    }
    int extra_space = target_size - size;
    if (extra_space >= 0) {
        for (std::size_t i = 0; i < count; ++i) {
            Span& span = spans[i];
            const int added = SafeRatio(extra_space, span.flex_grow, flex_grow_sum);
            extra_space -= added;
            flex_grow_sum -= span.flex_grow;
            span.size = span.min_size + added;
        }
    } else if (flex_shrink_size + extra_space >= 0) {
        for (std::size_t i = 0; i < count; ++i) {
            Span& span = spans[i];
            const int added =
                SafeRatio(extra_space, span.min_size * span.flex_shrink, flex_shrink_sum);
            extra_space -= added;
            flex_shrink_sum -= span.flex_shrink * span.min_size;
            span.size = span.min_size + added;
        }
    } else {
        extra_space += flex_shrink_size;
        int rest = size - flex_shrink_size;
        for (std::size_t i = 0; i < count; ++i) {
            Span& span = spans[i];
            if (span.flex_shrink != 0) {
                span.size = 0;
                continue;
            }
            const int added = SafeRatio(extra_space, span.min_size, rest);
            extra_space -= added;
            rest -= span.min_size;
            span.size = span.min_size + added;
        }
    }
}

// A run of printable ASCII: one byte, one cell, as Utf8ToGlyphs splits it.
bool PlainAscii(std::string_view text) {
    constexpr unsigned char kFirstPrintable = 0x20;   // NOLINT(readability-magic-numbers): ASCII
    constexpr unsigned char kLastPrintable = 0x7E;    // NOLINT(readability-magic-numbers): ASCII
    return std::all_of(text.begin(), text.end(), [](char c) {
        const auto byte = static_cast<unsigned char>(c);
        return byte >= kFirstPrintable && byte <= kLastPrintable;
    });
}

}  // namespace

// The flexbox, its hbox per glued word, each word's decorators and its text
// node, folded into one node: the same requirement, the same boxes, the same
// cells, the same selection, from one string and twelve bytes a word.
// Element items stay real children and are driven exactly as the flexbox
// drove them.
class InlineFlowNode : public ftxui::Node {
public:
    void AddText(std::string_view text, const CellStyle& style, bool glued) {
        // A glyph's offset is 32 bits: past 4 GiB in one line the rest is
        // dropped (md4c's own sizes are 32 bits; no message gets here).
        if (text.size() > std::numeric_limits<std::uint32_t>::max() - text_.size()) return;
        Leaf leaf;
        leaf.begin = static_cast<std::uint32_t>(text_.size());
        leaf.style = StyleIndex(style);
        const bool continues =
            glued && !leaves_.empty() && (leaves_.back().flags & kElement) == 0;
        leaf.flags = continues ? 0 : kStartsItem;
        if (PlainAscii(text)) {
            leaf.flags |= kAscii;
            leaf.value = static_cast<std::uint32_t>(text.size());
        } else {
            leaf.value = static_cast<std::uint32_t>(ftxui::Utf8ToGlyphs(text).size());
        }
        text_ += text;
        leaves_.push_back(leaf);
    }

    void AddElement(ftxui::Element item) {
        Leaf leaf;
        leaf.begin = static_cast<std::uint32_t>(text_.size());
        leaf.value = static_cast<std::uint32_t>(children_.size());
        leaf.flags = kStartsItem | kElement;
        children_.push_back(std::move(item));
        leaves_.push_back(leaf);
    }

    void Seal() {
        text_.shrink_to_fit();
        leaves_.shrink_to_fit();
        styles_.shrink_to_fit();
        children_.shrink_to_fit();
    }

    // --- ftxui's Flexbox, with its default config --------------------------

    void ComputeRequirement() override {
        requirement_ = ftxui::Requirement{};
        for (auto& child : children_) child->ComputeRequirement();
        selected_.clear();   // ftxui::text clears its selection here
        measured_at_ = asked_;
        std::vector<Block> blocks;
        Layout(asked_, kFlexboxMeasureHeight, /*measure=*/true, blocks, nullptr);
        if (blocks.empty()) return;
        int x_min = blocks[0].x;
        int y_min = blocks[0].y;
        int x_max = blocks[0].x + blocks[0].dim_x;
        int y_max = blocks[0].y + blocks[0].dim_y;
        for (const Block& b : blocks) {
            x_min = std::min(x_min, b.x);
            y_min = std::min(y_min, b.y);
            x_max = std::max(x_max, b.x + b.dim_x);
            y_max = std::max(y_max, b.y + b.dim_y);
        }
        requirement_.min_x = x_max - x_min;
        requirement_.min_y = y_max - y_min;
    }

    void SetBox(ftxui::Box box) override {
        Node::SetBox(box);
        const int asked_previous = asked_;
        asked_ = std::min(asked_, box.x_max - box.x_min + 1);
        need_iteration_ = asked_ != asked_previous;
        std::vector<Block> blocks;
        Layout(box.x_max - box.x_min + 1, box.y_max - box.y_min + 1, /*measure=*/false, blocks,
               nullptr);
        ForEachItem([&](std::size_t item, std::size_t first, std::size_t) {
            const ftxui::Box child_box = ChildBox(blocks[item]);
            const ftxui::Box clipped = ftxui::Box::Intersection(child_box, box_);
            if ((leaves_[first].flags & kElement) != 0) {
                children_[leaves_[first].value]->SetBox(clipped);
            }
            need_iteration_ |= clipped != child_box;
        });
    }

    void Check(Status* status) override {
        for (auto& child : children_) child->Check(status);
        if (status->iteration == 0) {
            asked_ = kFlexboxFirstWidth;
            need_iteration_ = true;
        }
        status->need_iteration |= need_iteration_;
    }

    void Select(ftxui::Selection& selection) override {
        if (ftxui::Box::Intersection(selection.GetBox(), box_).IsEmpty()) return;
        ftxui::Selection lines_selection = selection.SaturateHorizontal(box_);
        // The lines as last measured (the flexbox kept that layout for
        // this), each item in its laid-out box.
        std::vector<Block> measured;
        std::vector<Line> lines;
        Layout(measured_at_, kFlexboxMeasureHeight, /*measure=*/true, measured, &lines);
        std::vector<Block> blocks;
        Layout(box_.x_max - box_.x_min + 1, box_.y_max - box_.y_min + 1, /*measure=*/false,
               blocks, nullptr);
        std::vector<std::pair<std::size_t, std::size_t>> items;   // each item's leaves
        ForEachItem([&](std::size_t, std::size_t first, std::size_t end) {
            items.emplace_back(first, end);
        });
        std::size_t item = 0;
        for (const Line& line : lines) {
            const ftxui::Box line_box{box_.x_min, box_.x_min + measured_at_ - 1,
                                      box_.y_min + line.y, box_.y_min + line.y + line.dim_y - 1};
            if (ftxui::Box::Intersection(selection.GetBox(), line_box).IsEmpty()) {
                item += line.count;
                continue;
            }
            ftxui::Selection line_selection = lines_selection.SaturateVertical(line_box);
            for (std::size_t i = 0; i < line.count; ++i, ++item) {
                const auto [first, end] = items[item];
                if ((leaves_[first].flags & kElement) != 0) {
                    children_[leaves_[first].value]->Select(line_selection);
                    continue;
                }
                std::vector<ftxui::Box> levels;
                std::vector<ftxui::Box> leaf_boxes;
                ChainBoxes(first, end, ftxui::Box::Intersection(ChildBox(blocks[item]), box_),
                           levels, leaf_boxes);
                SelectChain(first, end - first - 1, levels, leaf_boxes, line_selection);
            }
        }
    }

    void Render(ftxui::Screen& screen) override {
        std::vector<Block> blocks;
        Layout(box_.x_max - box_.x_min + 1, box_.y_max - box_.y_min + 1, /*measure=*/false,
               blocks, nullptr);
        std::vector<ftxui::Box> levels;
        std::vector<ftxui::Box> leaf_boxes;
        ForEachItem([&](std::size_t item, std::size_t first, std::size_t end) {
            if ((leaves_[first].flags & kElement) != 0) {
                children_[leaves_[first].value]->Render(screen);
                return;
            }
            ChainBoxes(first, end, ftxui::Box::Intersection(ChildBox(blocks[item]), box_),
                       levels, leaf_boxes);
            for (std::size_t i = first; i < end; ++i) DrawLeaf(screen, i, leaf_boxes[i - first]);
        });
    }

private:
    // A leaf's flags: bits, not counts.
    enum Flag : std::uint8_t {
        kStartsItem = 1U << 0U,   // the first leaf of an item
        kElement = 1U << 1U,      // an element item's one leaf
        kAscii = 1U << 2U,        // printable ASCII: a byte a cell
    };

    struct Leaf {
        // A text leaf's first byte in text_; it ends where the next leaf
        // begins. An element leaf's is text_'s size when it was added.
        std::uint32_t begin = 0;
        // A text leaf's width in cells (ftxui::text's min_x); an element
        // leaf's index in children_.
        std::uint32_t value = 0;
        std::uint16_t style = 0;
        std::uint8_t flags = 0;
    };

    // One flexbox child's requirement in, its place out.
    struct Block {
        int min_x = 0;
        int min_y = 0;
        int grow_x = 0;
        int grow_y = 0;
        int shrink_x = 0;
        int shrink_y = 0;
        int x = 0;
        int y = 0;
        int dim_x = 0;
        int dim_y = 0;
    };

    struct Line {
        std::size_t count = 0;   // its items
        int y = 0;
        int dim_y = 0;
    };

    // A selected text leaf's columns, as ftxui::text keeps them for its draw.
    struct Selected {
        std::size_t leaf = 0;
        int start = 0;
        int end = 0;
    };

    std::uint16_t StyleIndex(const CellStyle& style) {
        if (!styles_.empty() && styles_[last_style_] == style) return last_style_;
        for (std::size_t i = 0; i < styles_.size(); ++i) {
            if (styles_[i] == style) return last_style_ = static_cast<std::uint16_t>(i);
        }
        // There are far fewer distinct styles than this (seven flags).
        if (styles_.size() > std::numeric_limits<std::uint16_t>::max()) return 0;
        styles_.push_back(style);
        return last_style_ = static_cast<std::uint16_t>(styles_.size() - 1);
    }

    std::string_view LeafText(std::size_t leaf) const {
        const std::size_t end = leaf + 1 < leaves_.size() ? leaves_[leaf + 1].begin : text_.size();
        return std::string_view(text_).substr(leaves_[leaf].begin, end - leaves_[leaf].begin);
    }

    // `visit(item, first_leaf, end_leaf)` for every item, in order.
    template <typename Visit>
    void ForEachItem(Visit&& visit) const {
        std::size_t item = 0;
        std::size_t first = 0;
        for (std::size_t i = 1; i <= leaves_.size(); ++i) {
            if (i == leaves_.size() || (leaves_[i].flags & kStartsItem) != 0) {
                visit(item++, first, i);
                first = i;
            }
        }
    }

    ftxui::Box ChildBox(const Block& b) const {
        return {box_.x_min + b.x, box_.x_min + b.x + b.dim_x - 1, box_.y_min + b.y,
                box_.y_min + b.y + b.dim_y - 1};
    }

    // flexbox_helper::Compute for a row that wraps, starts at the start and
    // aligns nothing (FlexboxConfig's defaults). `measure`: as the
    // flexbox's requirement pass ran it, without the children's flex.
    void Layout(int size_x, int size_y, bool measure, std::vector<Block>& blocks,
                std::vector<Line>* lines_out) const {
        blocks.clear();
        ForEachItem([&](std::size_t, std::size_t first, std::size_t end) {
            Block block;
            if ((leaves_[first].flags & kElement) != 0) {
                const ftxui::Requirement& r = children_[leaves_[first].value]->requirement();
                block.min_x = r.min_x;
                block.min_y = r.min_y;
                if (!measure) {
                    block.grow_x = r.flex_grow_x;
                    block.grow_y = r.flex_grow_y;
                    block.shrink_x = r.flex_shrink_x;
                    block.shrink_y = r.flex_shrink_y;
                }
            } else {
                // hbox({hbox({text, text}), text}): the cells summed, a row.
                for (std::size_t i = first; i < end; ++i) {
                    block.min_x += static_cast<int>(leaves_[i].value);
                }
                block.min_y = 1;
            }
            blocks.push_back(block);
        });

        // Step 1: the items into lines, each starting where the last
        // stopped fitting.
        std::vector<Line> lines;
        int x = 0;
        for (const Block& block : blocks) {
            if (x + block.min_x > size_x) {
                x = 0;
                if (!lines.empty() && lines.back().count != 0) lines.emplace_back();
            }
            if (lines.empty()) lines.emplace_back();
            ++lines.back().count;
            x += block.min_x;
        }

        // Step 2: each line's items along it.
        std::vector<Span> spans;
        std::size_t first = 0;
        for (const Line& line : lines) {
            spans.assign(line.count, Span{});
            for (std::size_t i = 0; i < line.count; ++i) {
                const Block& block = blocks[first + i];
                spans[i] = {block.min_x, block.grow_x != 0 ? 1 : 0, block.shrink_x, 0};
            }
            Distribute(spans.data(), spans.size(), size_x);
            int at = 0;
            for (std::size_t i = 0; i < line.count; ++i) {
                blocks[first + i].x = at;
                blocks[first + i].dim_x = spans[i].size;
                at += spans[i].size;
            }
            first += line.count;
        }

        // Step 3: the lines down, each as tall as its tallest item.
        spans.assign(lines.size(), Span{});
        first = 0;
        for (std::size_t l = 0; l < lines.size(); ++l) {
            Span& span = spans[l];
            span.flex_shrink = blocks[first].shrink_y;
            span.flex_grow = blocks[first].grow_y;
            for (std::size_t i = first; i < first + lines[l].count; ++i) {
                span.min_size = std::max(span.min_size, blocks[i].min_y);
                span.flex_shrink = std::min(span.flex_shrink, blocks[i].shrink_y);
                span.flex_grow = std::min(span.flex_grow, blocks[i].grow_y);
            }
            first += lines[l].count;
        }
        Distribute(spans.data(), spans.size(), kFlexboxLinesHeight);
        int y = 0;
        first = 0;
        for (std::size_t l = 0; l < lines.size(); ++l) {
            for (std::size_t i = first; i < first + lines[l].count; ++i) {
                blocks[i].y = y;
                blocks[i].dim_y =
                    blocks[i].grow_y != 0 ? spans[l].size : std::min(spans[l].size, blocks[i].min_y);
            }
            lines[l].y = y;
            first += lines[l].count;
            y += spans[l].size;
        }
        for (std::size_t l = 0; l < lines.size(); ++l) {
            lines[l].dim_y = (l + 1 < lines.size() ? lines[l + 1].y : size_y) - lines[l].y;
        }
        if (lines_out != nullptr) *lines_out = std::move(lines);
    }

    // The boxes an item's left-nested hboxes give it and its leaves: each
    // hbox splits its box between the leaves before the last one and the
    // last. levels[j]: the box of the hbox holding leaves 0..j (levels[0]
    // is leaf 0's).
    void ChainBoxes(std::size_t first, std::size_t end, ftxui::Box box,
                    std::vector<ftxui::Box>& levels, std::vector<ftxui::Box>& leaf_boxes) const {
        const std::size_t count = end - first;
        levels.assign(count, box);
        leaf_boxes.assign(count, box);
        int before = 0;   // the cells of the leaves before the current last one
        for (std::size_t i = first; i + 1 < end; ++i) before += static_cast<int>(leaves_[i].value);
        for (std::size_t j = count - 1; j > 0; --j) {
            levels[j] = box;
            Span spans[2] = {{before, 0, 0, 0},
                             {static_cast<int>(leaves_[first + j].value), 0, 0, 0}};
            Distribute(spans, 2, box.x_max - box.x_min + 1);
            ftxui::Box inner = box;
            inner.x_max = box.x_min + spans[0].size - 1;
            ftxui::Box last = box;
            last.x_min = inner.x_max + 1;
            last.x_max = last.x_min + spans[1].size - 1;
            leaf_boxes[j] = last;
            box = inner;
            before -= static_cast<int>(leaves_[first + j - 1].value);
        }
        levels[0] = box;
        leaf_boxes[0] = box;
    }

    // HBox::Select down the chain: each level saturates the selection to
    // its box for what it holds.
    void SelectChain(std::size_t first, std::size_t j, const std::vector<ftxui::Box>& levels,
                     const std::vector<ftxui::Box>& leaf_boxes, ftxui::Selection& selection) {
        if (j == 0) {
            SelectLeaf(first, leaf_boxes[0], selection);
            return;
        }
        if (ftxui::Box::Intersection(selection.GetBox(), levels[j]).IsEmpty()) return;
        ftxui::Selection saturated = selection.SaturateHorizontal(levels[j]);
        SelectChain(first, j - 1, levels, leaf_boxes, saturated);
        SelectLeaf(first + j, leaf_boxes[j], saturated);
    }

    // ftxui::text's Select, for its one line.
    void SelectLeaf(std::size_t leaf, const ftxui::Box& box, ftxui::Selection& selection) {
        const ftxui::Box selected = ftxui::Box::Intersection(selection.GetBox(), box);
        if (selected.IsEmpty() || selected.y_min != box.y_min) return;
        const ftxui::Box row{box.x_min, box.x_max, box.y_min, box.y_min};
        const ftxui::Box range = selection.SaturateHorizontal(row).GetBox();
        std::string part;
        int x = box.x_min;
        ForEachGlyph(leaf, [&](std::string_view glyph) {
            if (range.x_min <= x && x <= range.x_max) part += glyph;
            ++x;
            return true;
        });
        selected_.push_back({leaf, range.x_min, range.x_max});
        selection.AddPart(part, box.y_min, range.x_min, range.x_max);
    }

    // `visit(glyph)` for each of a text leaf's cells, as Utf8ToGlyphs splits
    // them (a wide glyph's second cell is ""); false stops.
    template <typename Visit>
    void ForEachGlyph(std::size_t leaf, Visit&& visit) const {
        const std::string_view text = LeafText(leaf);
        if ((leaves_[leaf].flags & kAscii) != 0) {
            for (std::size_t i = 0; i < text.size(); ++i) {
                if (!visit(text.substr(i, 1))) return;
            }
            return;
        }
        for (const std::string& glyph : ftxui::Utf8ToGlyphs(text)) {
            if (!visit(std::string_view(glyph))) return;
        }
    }

    // The word's decorators around ftxui::text, drawn into its box.
    void DrawLeaf(ftxui::Screen& screen, std::size_t leaf, const ftxui::Box& box) const {
        const CellStyle& style = styles_[leaves_[leaf].style];
        const auto each_cell = [&](auto&& apply) {
            for (int y = box.y_min; y <= box.y_max; ++y) {
                for (int x = box.x_min; x <= box.x_max; ++x) apply(screen.CellAt(x, y));
            }
        };
        // Every cell of the box, through CellAt -- which, as for ftxui's
        // own decorators, writes nothing outside the screen's stencil.
        for (const ftxui::Color color : style.Colors()) {
            each_cell([&](ftxui::Cell& cell) {
                cell.foreground_color = color.IsOpaque()
                                            ? color
                                            : ftxui::Color::Blend(cell.foreground_color, color);
            });
        }
        if (style.bold || style.italic || style.strikethrough) {
            each_cell([&](ftxui::Cell& cell) {
                if (style.bold) cell.bold = true;
                if (style.italic) cell.italic = true;
                if (style.strikethrough) cell.strikethrough = true;
            });
        }
        const ftxui::Box visible = ftxui::Box::Intersection(screen.stencil, box);
        if (!visible.IsEmpty() && visible.y_min == box.y_min) {
            const Selected* selected = nullptr;
            for (const Selected& s : selected_) {
                if (s.leaf == leaf) selected = &s;
            }
            int x = box.x_min;
            ForEachGlyph(leaf, [&](std::string_view glyph) {
                if (x > box.x_max) return false;
                ftxui::Cell& cell = screen.CellAt(x, box.y_min);
                cell.character.assign(glyph);
                if (selected != nullptr && selected->start != -1 && x >= selected->start &&
                    x <= selected->end) {
                    screen.GetSelectionStyle()(cell);
                }
                ++x;
                return true;
            });
        }
        // After the text, as ftxui::underlined draws what it wraps first.
        if (style.underlined) each_cell([](ftxui::Cell& cell) { cell.underlined = true; });
    }

    std::string text_;
    std::vector<Leaf> leaves_;
    std::vector<CellStyle> styles_;
    std::uint16_t last_style_ = 0;
    int asked_ = kFlexboxFirstWidth;
    int measured_at_ = kFlexboxFirstWidth;   // asked_ at the last requirement pass
    bool need_iteration_ = true;
    std::vector<Selected> selected_;   // this frame's, while a selection is drawn
};

InlineFlow::InlineFlow() : node_(std::make_shared<InlineFlowNode>()) {}

void InlineFlow::AddText(std::string_view text, const CellStyle& style, bool glued) {
    node_->AddText(text, style, glued);
}

void InlineFlow::AddElement(ftxui::Element item) { node_->AddElement(std::move(item)); }

ftxui::Element InlineFlow::Build() && {
    node_->Seal();
    return std::move(node_);
}

}  // namespace minimal::client::markdown_md4c
