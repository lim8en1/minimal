#include "markdown_renderer.hpp"

#include <algorithm>
#include <charconv>
#include <cstdint>
#include <limits>
#include <stack>
#include <string>
#include <utility>
#include <vector>

#include <ftxui/dom/node.hpp>
#include <md4c.h>

#include "minimal/client/sdk/highlighter.hpp"
#include "minimal/client/sdk/utf8.hpp"
#include "minimal/client/sdk/wrapped_line.hpp"
#include "inline_flow.hpp"
#include "policy.hpp"

namespace minimal::client::markdown_md4c {

namespace {

using ftxui::Element;
using ftxui::Elements;

// Inline decorations carried down the span stack. Applied in a fixed order so
// nesting order never changes the outcome.
struct InlineStyle {
    bool bold = false;
    bool italic = false;
    bool strikethrough = false;
    bool underline = false;
    bool code = false;
    bool muted = false;
};

// One piece of inline text as md4c delivered it: a word with the space after
// it, or the part of a word one callback held.
struct InlinePiece {
    std::size_t begin = 0;   // into InlineLine::text
    std::size_t end = 0;
    InlineStyle style;
    bool annotation = false;  // PushMuted's: muted around its style
    bool breakable = false;   // may break mid-word (Breakable)
    bool glued = false;       // continues the previous piece's word
};

// A line of inline content until it is laid out: its text once, and its
// pieces. Each piece not glued to the one before starts a word -- one item
// of the line's wrapping layout (LineElement).
struct InlineLine {
    std::string text;
    std::vector<InlinePiece> pieces;

    bool empty() const { return pieces.empty(); }
};

// One GFM table cell, kept as its lines: the table is laid out at its leave,
// as a grid while it fits the width and as stacked rows while it does not
// (FitOrNode), and each layout builds its own cell Elements from these.
struct TableCell {
    std::vector<InlineLine> lines;
    std::string text;   // its plain text: the stacked layout's row labels
    bool header = false;
    MD_ALIGN align = MD_ALIGN_DEFAULT;
};

// A block being accumulated. Inline-bearing blocks (paragraph, heading, table
// cell) collect styled runs into lines; container blocks collect finished
// child elements.
struct Block {
    MD_BLOCKTYPE type;
    // Inline state.
    std::vector<InlineStyle> style_stack;
    InlineLine current_line;       // the styled pieces of the current line
    // The last piece in current_line ended mid-word (no trailing space): the
    // next text, if it starts without a space, continues that word.
    bool last_run_open = false;
    std::vector<InlineLine> lines; // completed lines (hard breaks)
    // Container state.
    Elements children;
    // Block parameters.
    unsigned heading_level = 0;
    std::string code_language;  // fence info string, already canonicalized
    std::size_t code_block_id = 0;  // this document's Nth code fence (1-based)
    std::string code_text;      // raw; highlighted at leave
    unsigned ordered_index = 0; // item number on an OL (0 is a legal start=)
    bool is_ordered = false;    // parent list is MD_BLOCK_OL -- the marker test
    unsigned li_counter = 0;    // next ordered item number (on a parent OL)
    bool is_task = false;
    char task_mark = ' ';
    std::string link_href;      // set while inside MD_SPAN_A
    std::string link_text;      // concatenated text inside it (autolink detect)
    std::string cell_text;      // a table cell's plain text (TableCell::text)
    std::string img_src;        // set while inside MD_SPAN_IMG
    // Table state: the cells of a row (on a TR), the finished rows (on the
    // TABLE).
    std::vector<TableCell> cells;
    std::vector<std::vector<TableCell>> table_rows;
};


// md4c reports entities VERBATIM ("&amp;", "&#38;", "&#x26;" arrive as their
// literal source bytes) and leaves decoding to the consumer (md4c.h). Decode
// the named set models actually emit plus decimal/hex numeric references;
// anything unknown or malformed comes back unchanged -- the old behavior --
// rather than guessed at.
std::string DecodeEntity(std::string_view entity) {
    struct Named {
        std::string_view source;
        const char* utf8;
    };
    // The markup five, plus the typography models write as entities: left
    // literal, "&mdash;" in a reply read as source text.
    static constexpr Named kNamed[] = {
        {"&amp;", "&"},           {"&lt;", "<"},          {"&gt;", ">"},
        {"&quot;", "\""},         {"&apos;", "'"},        {"&nbsp;", "\u00A0"},
        {"&mdash;", "\u2014"},    {"&ndash;", "\u2013"},  {"&hellip;", "\u2026"},
        {"&lsquo;", "\u2018"},    {"&rsquo;", "\u2019"},  {"&ldquo;", "\u201C"},
        {"&rdquo;", "\u201D"},    {"&laquo;", "\u00AB"},  {"&raquo;", "\u00BB"},
        {"&middot;", "\u00B7"},   {"&bull;", "\u2022"},   {"&times;", "\u00D7"},
        {"&copy;", "\u00A9"},     {"&reg;", "\u00AE"},    {"&trade;", "\u2122"},
        {"&deg;", "\u00B0"},      {"&rarr;", "\u2192"},   {"&larr;", "\u2190"},
    };
    for (const Named& named : kNamed) {
        if (entity == named.source) return std::string(named.utf8);
    }
    if (entity.size() < 4 || entity.front() != '&' || entity[1] != '#' ||
        entity.back() != ';') {
        return std::string(entity);
    }
    std::string_view digits = entity.substr(2, entity.size() - 3);
    const bool hex = !digits.empty() && (digits.front() == 'x' || digits.front() == 'X');
    if (hex) digits.remove_prefix(1);
    // from_chars rejects anything but digits of the base and reports
    // overflow, so a malformed or absurd entity stays literal text.
    constexpr int kHex = 16;      // NOLINT(readability-magic-numbers): &#x...; is hexadecimal
    constexpr int kDecimal = 10;  // NOLINT(readability-magic-numbers): &#...; is decimal
    std::uint32_t cp = 0;
    const char* const last = digits.data() + digits.size();
    const auto [end, error] = std::from_chars(digits.data(), last, cp, hex ? kHex : kDecimal);
    if (digits.empty() || error != std::errc{} || end != last) return std::string(entity);
    // Surrogates and out-of-range values have no UTF-8 encoding, and a
    // control character no glyph: render them verbatim instead of corrupting
    // the output. ftxui drops most controls, but not a newline, which in a
    // cell (&#10;) breaks the row it is drawn on.
    std::string out;
    if (IsControlCodePoint(static_cast<char32_t>(cp)) || !common::AppendUtf8(out, cp)) {
        return std::string(entity);
    }
    return out;
}

// A link target or image source as printed: md4c leaves its entities as
// source text too ("a?x=1&amp;y=2"), marked in the attribute's substrings.
std::string AttributeText(const MD_ATTRIBUTE& attribute) {
    std::string out;
    if (attribute.substr_offsets == nullptr) return std::string(attribute.text, attribute.size);
    for (int i = 0; attribute.substr_offsets[i] < attribute.size; ++i) {
        const MD_OFFSET begin = attribute.substr_offsets[i];
        const std::string_view piece(attribute.text + begin, attribute.substr_offsets[i + 1] - begin);
        out += attribute.substr_types[i] == MD_TEXT_ENTITY ? DecodeEntity(piece) : std::string(piece);
    }
    return out;
}

// The decorators `style` stands for, around one word: each colour wraps
// the ones after it, so the last is innermost and shows (CellStyle).
Element Decorate(Element element, const CellStyle& style) {
    const auto colors = style.Colors();
    for (auto color = colors.rbegin(); color != colors.rend(); ++color) {
        element = element | ftxui::color(*color);
    }
    if (style.bold) element = element | ftxui::bold;
    if (style.italic) element = element | ftxui::italic;
    if (style.strikethrough) element = element | ftxui::strikethrough;
    if (style.underlined) element = element | ftxui::underlined;
    return element;
}

// The wide layout while it fits the width the parent gives, the narrow one
// while it does not -- a choice only the layout pass can make, since only it
// knows the width. A GFM table as a grid fixed at its widest cells lost its
// right-hand columns past the edge of an 80-column terminal.
class FitOrNode : public ftxui::Node {
public:
    FitOrNode(Element wide, Element narrow) : ftxui::Node({std::move(wide), std::move(narrow)}) {}

    void ComputeRequirement() override {
        children_[0]->ComputeRequirement();
        wide_ = children_[0]->requirement().min_x <= asked_;
        if (!wide_) children_[1]->ComputeRequirement();
        requirement_ = Chosen().requirement();
    }

    void SetBox(ftxui::Box box) override {
        ftxui::Node::SetBox(box);
        const int width = box.x_max - box.x_min + 1;
        // The choice depends on this width: lay out again with it known.
        need_iteration_ = width != asked_;
        asked_ = width;
        Chosen().SetBox(box);
    }

    void Check(Status* status) override {
        Chosen().Check(status);
        status->need_iteration |= need_iteration_;
    }

    void Select(ftxui::Selection& selection) override { Chosen().Select(selection); }
    std::string GetSelectedContent(ftxui::Selection& selection) override {
        return Chosen().GetSelectedContent(selection);
    }
    void Render(ftxui::Screen& screen) override { Chosen().Render(screen); }

private:
    ftxui::Node& Chosen() const { return *children_[wide_ ? 0 : 1]; }

    int asked_ = std::numeric_limits<int>::max();
    bool wide_ = true;
    bool need_iteration_ = false;
};

class Renderer {
public:
    // `indent_source`: the document being parsed, when a paragraph line's
    // leading spaces are to be kept (MarkdownOptions::keep_indent); empty
    // otherwise.
    Renderer(const Theme* theme, const CodeHighlighter* highlighter,
             std::string_view indent_source = {})
        : theme_(theme),
          highlighter_(highlighter),
          indent_source_(indent_source),
          code_color_(theme != nullptr ? theme->ColorFor("syntax_string") : ftxui::Color::Default),
          muted_color_(theme != nullptr ? MutedColor(*theme) : ftxui::Color::Default) {
        Block doc{};
        doc.type = MD_BLOCK_DOC;
        stack_.push(std::move(doc));
    }

    Element Finish() { return std::move(finished_doc_); }

    int EnterBlock(MD_BLOCKTYPE type, void* detail) {
        if (type == MD_BLOCK_LI || type == MD_BLOCK_QUOTE) ++in_container_;
        Block block{};
        block.type = type;
        switch (type) {
            case MD_BLOCK_H:
                block.heading_level = static_cast<const MD_BLOCK_H_DETAIL*>(detail)->level;
                break;
            case MD_BLOCK_CODE: {
                const auto* d = static_cast<const MD_BLOCK_CODE_DETAIL*>(detail);
                const std::string_view lang(d->lang.text, d->lang.size);
                // CanonicalLanguageFor consults the highlighter's own injected
                // language table (vendored + every plugin grammar), unlike the
                // table-less free function, which only ever matches the
                // vendored aliases -- a plugin-only grammar's fence label used
                // to resolve to "" here and never reach the highlighter at all.
                block.code_language =
                    highlighter_ != nullptr ? highlighter_->CanonicalLanguageFor(lang) : "";
                block.code_block_id = ++next_code_block_id_;
                break;
            }
            case MD_BLOCK_OL:
                block.li_counter = static_cast<const MD_BLOCK_OL_DETAIL*>(detail)->start;
                break;
            case MD_BLOCK_LI: {
                const auto* d = static_cast<const MD_BLOCK_LI_DETAIL*>(detail);
                block.is_task = d->is_task != 0;
                block.task_mark = d->task_mark;
                Block& list = stack_.top();
                if (list.type == MD_BLOCK_OL) {
                    // is_ordered is the marker test, NOT index!=0: an OL with
                    // start="0" (legal CommonMark) numbered its first item 0,
                    // which the old ordered_index!=0 test rendered as an
                    // unordered bullet.
                    block.is_ordered = true;
                    block.ordered_index = list.li_counter++;
                }
                break;
            }
            default:
                break;
        }
        stack_.push(std::move(block));
        return 0;
    }

    int LeaveBlock(MD_BLOCKTYPE type, void* detail) {
        if (type == MD_BLOCK_LI || type == MD_BLOCK_QUOTE) --in_container_;
        Block block = std::move(stack_.top());
        stack_.pop();

        // Table structure is composed here rather than through generic child
        // append: cells land in their row, rows in their section, sections in
        // the table, which lays them out at its own leave (RenderTable).
        if (type == MD_BLOCK_TR) {
            stack_.top().table_rows.push_back(std::move(block.cells));
            return 0;
        }
        if (type == MD_BLOCK_THEAD || type == MD_BLOCK_TBODY) {
            Block& table = stack_.top();
            for (auto& row : block.table_rows) table.table_rows.push_back(std::move(row));
            return 0;
        }

        Element rendered;
        switch (type) {
            case MD_BLOCK_DOC:
                finished_doc_ = ComposeDocument(std::move(block.children));
                return 0;  // nothing above the document to append into
            case MD_BLOCK_P:
                rendered = RenderInlineBlock(block);
                break;
            case MD_BLOCK_H:
                rendered = RenderInlineBlock(block) | ftxui::bold;
                if (block.heading_level <= 2) rendered = rendered | ftxui::underlined;
                // The "heading" role, else the theme's accent: bold alone
                // read as emphasized body text, not as structure.
                if (theme_ != nullptr) {
                    const ftxui::Color heading = theme_->ColorForOr("heading", "border_focused");
                    if (heading != ftxui::Color::Default) rendered = rendered | ftxui::color(heading);
                }
                break;
            case MD_BLOCK_CODE:
                rendered = RenderCode(block);
                break;
            case MD_BLOCK_QUOTE:
                rendered = RenderQuote(std::move(block.children));
                break;
            case MD_BLOCK_UL:
            case MD_BLOCK_OL:
                rendered = ftxui::vbox(std::move(block.children));
                break;
            case MD_BLOCK_LI:
                rendered = RenderListItem(block);
                break;
            case MD_BLOCK_HR:
                rendered = ftxui::separator();
                if (theme_ != nullptr) {
                    rendered = rendered | ftxui::color(theme_->ColorFor("border_unfocused"));
                }
                break;
            case MD_BLOCK_TABLE:
                rendered = RenderTable(std::move(block.table_rows));
                break;
            case MD_BLOCK_TH:
            case MD_BLOCK_TD: {
                // md4c emits the DISTINCT enum MD_BLOCK_TH for a GFM header
                // cell (md4c.h), not MD_BLOCK_TD -- the header cells used to
                // fall to the default arm below and render as empty text.
                // GFM cell alignment (':' colons in the delimiter row): md4c
                // reports it per cell; the first draft ignored it, so every
                // numeric column LLMs love to right-align rendered left.
                const auto* d = static_cast<const MD_BLOCK_TD_DETAIL*>(detail);
                block.lines.push_back(std::move(block.current_line));
                stack_.top().cells.push_back(TableCell{std::move(block.lines),
                                                       std::move(block.cell_text),
                                                       type == MD_BLOCK_TH, d->align});
                return 0;
            }
            case MD_BLOCK_HTML:
                // Raw HTML passes through dimmed; interpreting it is a browser's
                // job, not a terminal's.
                rendered = RenderInlineBlock(block) | Mute();
                break;
            default:
                // TR/THEAD/TBODY returned above; this only guards future md4c
                // additions.
                rendered = ftxui::text("");
                break;
        }
        stack_.top().children.push_back(std::move(rendered));
        return 0;
    }

    int EnterSpan(MD_SPANTYPE type, void* detail) {
        Block& block = stack_.top();
        InlineStyle style =
            block.style_stack.empty() ? InlineStyle{} : block.style_stack.back();
        switch (type) {
            case MD_SPAN_STRONG:
                style.bold = true;
                break;
            case MD_SPAN_EM:
                style.italic = true;
                break;
            case MD_SPAN_DEL:
                style.strikethrough = true;
                break;
            case MD_SPAN_U:
                style.underline = true;
                break;
            case MD_SPAN_CODE:
                style.code = true;
                break;
            case MD_SPAN_A: {
                const auto* d = static_cast<const MD_SPAN_A_DETAIL*>(detail);
                block.link_href = AttributeText(d->href);
                block.link_text.clear();
                style.underline = true;
                break;
            }
            case MD_SPAN_IMG: {
                const auto* d = static_cast<const MD_SPAN_IMG_DETAIL*>(detail);
                block.img_src = AttributeText(d->src);
                break;
            }
            case MD_SPAN_LATEXMATH:
            case MD_SPAN_LATEXMATH_DISPLAY:
                // Math-heavy models emit $...$ constantly; a terminal cannot
                // typeset it, but muting separates live math from the prose
                // around it instead of letting it read as ordinary text.
                style.muted = true;
                break;
            case MD_SPAN_WIKILINK:
                break;
        }
        block.style_stack.push_back(style);
        return 0;
    }

    int LeaveSpan(MD_SPANTYPE type, void*) {
        Block& block = stack_.top();
        if (!block.style_stack.empty()) block.style_stack.pop_back();
        if (type == MD_SPAN_A) {
            // The target is appended only when it adds information: an autolink
            // renders its URL as the text already, and models emit bare URLs
            // constantly. An e-mail autolink's target is its text behind
            // "mailto:"; an empty one names nothing.
            if (!block.link_href.empty() && block.link_text != block.link_href &&
                block.link_href != "mailto:" + block.link_text) {
                PushMuted(block, " <" + block.link_href + ">");
            }
            block.link_href.clear();
        } else if (type == MD_SPAN_IMG && !block.img_src.empty()) {
            PushMuted(block, "[image: " + block.img_src + "]");
            block.img_src.clear();
        }
        return 0;
    }

    int Text(MD_TEXTTYPE type, const MD_CHAR* data, MD_SIZE size) {
        const std::string_view value(data, size);
        Block& top = stack_.top();
        if (top.current_line.empty()) KeepIndent(top, data);
        switch (type) {
            case MD_TEXT_SOFTBR:
                // A soft break is the source's own line wrapping, which reads
                // as a space: the line reflows to the terminal's width
                // (LineElement). Hard-wrapped source used to keep
                // its source width, ragged on a narrow terminal. A typed
                // message (keep_indent) keeps the lines the user typed.
                if (!indent_source_.empty()) {
                    top.lines.push_back(std::move(top.current_line));
                    top.current_line = {};
                } else if (top.last_run_open && !top.current_line.empty()) {
                    AddPiece(top.current_line, " ", InlineStyle{}, /*glued=*/true, false);
                    top.last_run_open = false;
                }
                break;
            case MD_TEXT_BR:
                top.lines.push_back(std::move(top.current_line));
                top.current_line = {};
                break;
            case MD_TEXT_CODE:
                // md4c reports code-BLOCK content as MD_TEXT_CODE too ("includes
                // spaces for indentation" -- md4c.h). Only outside a code block
                // is this an inline `code` span's text.
                if (top.type == MD_BLOCK_CODE) {
                    top.code_text.append(value);
                } else {
                    InlineStyle style = CurrentStyle();
                    style.code = true;
                    PushStyledText(top, std::string(value), style);
                }
                break;
            case MD_TEXT_HTML:
                PushHtml(top, value);
                break;
            case MD_TEXT_ENTITY:
                // md4c hands the entity's SOURCE text through and expects the
                // consumer to decode it (see DecodeEntity). Code blocks are
                // verbatim content -- md4c never reports entities inside one,
                // so the append below is a just-in-case passthrough.
                if (top.type == MD_BLOCK_CODE) {
                    top.code_text.append(value);
                } else if (top.type == MD_BLOCK_HTML) {
                    PushHtml(top, value);
                } else {
                    PushStyledText(top, DecodeEntity(value), CurrentStyle());
                }
                break;
            case MD_TEXT_NULLCHAR: {
                // md4c does NOT do the replacement itself: MD_TEXT_NULLCHAR
                // exists precisely so the CONSUMER can emit U+FFFD (vendored
                // md4c.h: "CommonMark requires replacing NULL character with
                // the replacement char U+FFFD ... this allows caller to do
                // that easily"). The old fall-through with the wrong comment
                // let ftxui's text() drop the byte, so NULs silently vanished.
                static const std::string kReplacementChar = "\xEF\xBF\xBD";  // U+FFFD
                if (top.type == MD_BLOCK_CODE) {
                    top.code_text.append(kReplacementChar);
                } else {
                    PushStyledText(top, kReplacementChar, CurrentStyle());
                }
                break;
            }
            case MD_TEXT_NORMAL:
            case MD_TEXT_LATEXMATH:
                if (top.type == MD_BLOCK_CODE) {
                    top.code_text.append(value);
                } else if (top.type == MD_BLOCK_HTML) {
                    // Raw HTML renders dimmed (see MD_BLOCK_HTML) -- accumulating
                    // into code_text here was a dead write: HTML blocks render
                    // via RenderInlineBlock, which never reads code_text.
                    PushHtml(top, value);
                } else {
                    PushStyledText(top, std::string(value), CurrentStyle());
                }
                break;
        }
        return 0;
    }

private:
    InlineStyle CurrentStyle() const {
        const Block& block = stack_.top();
        return block.style_stack.empty() ? InlineStyle{} : block.style_stack.back();
    }

    // `glue` false: the text is an annotation the caller mutes (PushMuted)
    // -- an HTML tag, a link target -- never part of a word.
    void PushStyledText(Block& block, std::string text, InlineStyle style, bool glue = true) {
        // A tab or a newline inside a run (a tab in prose, a newline inside
        // inline HTML) is a word break: FTXUI draws neither, so the words on
        // either side fused ("<span\nclass" read "<spanclass").
        std::replace_if(text.begin(), text.end(), [](char c) { return c == '\t' || c == '\n'; }, ' ');
        if (!block.link_href.empty()) block.link_text += text;
        if (block.type == MD_BLOCK_TH || block.type == MD_BLOCK_TD) block.cell_text += text;
        if (text.empty()) {
            AddPiece(block.current_line, "", style, /*glued=*/false, false);
            return;
        }
        // One piece per word (space kept attached to the PRECEDING word, not
        // pushed as its own piece, so the layout's items do not double it
        // up): the line wraps only between words, so a whole phrase pushed
        // as a single piece -- the old behavior -- could never break
        // mid-phrase and just clipped at the terminal edge.
        //
        // A word split across md4c callbacks (`code`, -- **bold**. --
        // (`x`)) is still ONE word: its first piece of this text is glued
        // onto the previous one, or the line was free to wrap the "," or
        // "." onto a line of its own.
        const bool continues = glue && block.last_run_open && !block.current_line.empty() &&
                               text.front() != ' ';
        std::size_t start = 0;
        while (start < text.size()) {
            const std::size_t space = text.find(' ', start);
            const std::size_t end = (space == std::string::npos) ? text.size() : space + 1;
            const std::string_view word = std::string_view(text).substr(start, end - start);
            AddPiece(block.current_line, word, style, start == 0 && continues,
                     Breakable(block, word));
            start = end;
        }
        // Even an annotation can be followed by its sentence's "." -- which
        // then glues onto it (after PushMuted styled it; the "." stays plain).
        block.last_run_open = text.back() != ' ';
    }

    static void AddPiece(InlineLine& line, std::string_view text, InlineStyle style, bool glued,
                         bool breakable) {
        InlinePiece piece;
        piece.begin = line.text.size();
        line.text += text;
        piece.end = line.text.size();
        piece.style = style;
        piece.breakable = breakable;
        piece.glued = glued;
        line.pieces.push_back(piece);
    }

    // Whether a word may break mid-word. One too wide for any line (a URL,
    // a path, base64) used to clip at the edge as one item: a long one may
    // break instead, behind the SDK's continuation marker. Not in a table
    // cell, which lays itself out by its cells' natural widths (FitOrNode).
    static bool Breakable(const Block& block, std::string_view word) {
        const bool cell = block.type == MD_BLOCK_TH || block.type == MD_BLOCK_TD;
        // Measured without the trailing space PushStyledText keeps on it.
        const std::size_t columns =
            Utf8ColumnWidth(word) - (!word.empty() && word.back() == ' ' ? 1 : 0);
        return !cell && columns >= kBreakableWordColumns;
    }

    // What the decorators around a piece set on its cells: an
    // annotation's mute outermost, then math's, then code's colour.
    CellStyle StyleOf(const InlinePiece& piece) const {
        CellStyle style;
        const auto add = [&](ftxui::Color color) {
            if (color != ftxui::Color::Default) style.AddColor(color);
        };
        if (piece.annotation) add(muted_color_);
        if (piece.style.muted) add(muted_color_);
        if (piece.style.code) add(code_color_);
        style.bold = piece.style.bold;
        style.italic = piece.style.italic;
        style.strikethrough = piece.style.strikethrough;
        style.underlined = piece.style.underline;
        return style;
    }

    // One piece as the Element it stands for: ftxui::text, or a line that
    // breaks behind the continuation marker, inside its decorators.
    Element PieceElement(const InlineLine& line, const InlinePiece& piece) const {
        std::string text = line.text.substr(piece.begin, piece.end - piece.begin);
        Element element = piece.breakable ? WrappedLine({TextRun{std::move(text)}}, MarkerColor())
                                          : ftxui::text(std::move(text));
        return Decorate(std::move(element), StyleOf(piece));
    }

    // Pieces [first, end), one word, as hbox({hbox({a, b}), c}): what the
    // wrapping layout drew it as.
    Element ItemElement(const InlineLine& line, std::size_t first, std::size_t end) const {
        Element item = PieceElement(line, line.pieces[first]);
        for (std::size_t i = first + 1; i < end; ++i) {
            item = ftxui::hbox({std::move(item), PieceElement(line, line.pieces[i])});
        }
        return item;
    }

    // `visit(first, end)` for each word's pieces, in order.
    template <typename Visit>
    static void ForEachItem(const InlineLine& line, Visit&& visit) {
        std::size_t first = 0;
        for (std::size_t i = 1; i <= line.pieces.size(); ++i) {
            if (i == line.pieces.size() || !line.pieces[i].glued) {
                visit(first, i);
                first = i;
            }
        }
    }

    Elements ItemElements(const InlineLine& line) const {
        Elements items;
        ForEachItem(line, [&](std::size_t first, std::size_t end) {
            items.push_back(ItemElement(line, first, end));
        });
        return items;
    }

    // One line, wrapped to the width it is given at its words. A source
    // line with no explicit break reflows instead of clipping at the
    // terminal edge; each word keeps its own style.
    Element LineElement(const InlineLine& line) const {
        std::size_t items = 0;
        ForEachItem(line, [&](std::size_t, std::size_t) { ++items; });
        if (items == 0) return ftxui::text("");
        if (items == 1) return ItemElement(line, 0, line.pieces.size());
        InlineFlow flow;
        ForEachItem(line, [&](std::size_t first, std::size_t end) {
            // A word that may break, or a text holding a newline (an HTML
            // block's), keeps its Elements: neither is the one-row text the
            // flow draws itself.
            const bool own_element =
                std::any_of(line.pieces.begin() + static_cast<std::ptrdiff_t>(first),
                            line.pieces.begin() + static_cast<std::ptrdiff_t>(end),
                            [&](const InlinePiece& piece) {
                                return piece.breakable ||
                                       std::string_view(line.text)
                                               .substr(piece.begin, piece.end - piece.begin)
                                               .find('\n') != std::string_view::npos;
                            });
            if (own_element) {
                flow.AddElement(ItemElement(line, first, end));
                return;
            }
            for (std::size_t i = first; i < end; ++i) {
                const InlinePiece& piece = line.pieces[i];
                flow.AddText(std::string_view(line.text).substr(piece.begin, piece.end - piece.begin),
                             StyleOf(piece), /*glued=*/i != first);
            }
        });
        return std::move(flow).Build();
    }

    // The inline content of a block: lines stacked vertically.
    Element LinesToElement(const std::vector<InlineLine>& lines) const {
        if (lines.empty()) return ftxui::text("");
        Elements as_elements;
        as_elements.reserve(lines.size());
        for (const InlineLine& line : lines) as_elements.push_back(LineElement(line));
        if (as_elements.size() == 1) return as_elements.front();
        return ftxui::vbox(std::move(as_elements));
    }

    ftxui::Color MarkerColor() const {
        return theme_ != nullptr ? MutedColor(*theme_) : ftxui::Color::Default;
    }

    // A top-level paragraph line's leading spaces, which CommonMark strips,
    // as a run of their own -- recovered from the source: md4c's text
    // pointers point into it. Not inside a list item or a quote: there the
    // leading spaces are the container's own syntax, drawn by its marker.
    void KeepIndent(Block& top, const MD_CHAR* data) {
        if (indent_source_.empty() || top.type != MD_BLOCK_P || in_container_ > 0) return;
        const MD_CHAR* begin = indent_source_.data();
        if (data < begin || data > begin + indent_source_.size()) return;
        // The text can open behind the markup of a span the line starts
        // with (**, `, [, ![, <): the indent is in front of that.
        const MD_CHAR* p = data;
        while (p > begin && std::string_view("*_`~[!<").find(p[-1]) != std::string_view::npos) --p;
        std::size_t width = 0;
        for (; p > begin && p[-1] != '\n'; --p) {
            if (p[-1] != ' ') return;   // something else opens the line: not an indent
            ++width;
        }
        if (width > 0) {
            AddPiece(top.current_line, std::string(width, ' '), InlineStyle{}, /*glued=*/false,
                     false);
            top.last_run_open = false;
        }
    }

    // Secondary text in the theme's muted role -- never SGR dim, which
    // terminals render unreadably.
    ftxui::Decorator Mute() const {
        if (theme_ != nullptr) return Muted(*theme_);
        return [](Element e) { return e; };
    }

    // Unstyled text in the muted role -- EVERY piece of it: PushStyledText
    // splits text into one piece per word, and muting only the last left
    // "[image: " and all but the last word of raw HTML in body colour.
    void PushMuted(Block& block, std::string text) {
        const std::size_t first = block.current_line.pieces.size();
        PushStyledText(block, std::move(text), InlineStyle{}, /*glue=*/false);
        for (std::size_t i = first; i < block.current_line.pieces.size(); ++i) {
            block.current_line.pieces[i].annotation = true;
        }
    }

    // Raw HTML, muted. In an HTML block a newline ends the line, as the
    // block was written: as a piece of its own it was a word two rows tall,
    // which left a blank row under the line it wrapped into and ran the
    // block's lines together (a delivered <signal>, tag and body).
    void PushHtml(Block& block, std::string_view text) {
        if (block.type != MD_BLOCK_HTML) {
            PushMuted(block, std::string(text));
            return;
        }
        while (true) {
            const std::size_t newline = text.find('\n');
            if (newline != 0) PushMuted(block, std::string(text.substr(0, newline)));
            if (newline == std::string_view::npos) return;
            block.lines.push_back(std::move(block.current_line));
            block.current_line = {};
            text.remove_prefix(newline + 1);
            if (text.empty()) return;
        }
    }

    Element RenderInlineBlock(Block& block) {
        // An HTML block's last line ends in a newline too: no empty line
        // after it.
        if (block.type == MD_BLOCK_HTML && block.current_line.empty() && !block.lines.empty()) {
            return LinesToElement(block.lines);
        }
        block.lines.push_back(std::move(block.current_line));
        block.current_line = {};
        return LinesToElement(block.lines);
    }

    Element RenderCode(Block& block) {
        // The newline that ends the last line is presentation, not content;
        // a blank line before the closing fence is content.
        if (!block.code_text.empty() && block.code_text.back() == '\n') {
            block.code_text.pop_back();
        }
        // Tabs are expanded BEFORE any path that builds Elements: ftxui's
        // text() drops them, which silently deleted Makefile/YAML-style tab
        // indentation (ExpandCodeTabs, above, for why 4-column stops).
        block.code_text = ExpandTabs(block.code_text, /*strip_cr=*/false);
        // Every line wraps behind the SDK's continuation marker instead of
        // losing its tail at the edge: the highlighter's lines already do
        // (WrappedLine), and an unhighlighted fence's lines are built the
        // same way here.
        Elements lines;
        if (highlighter_ != nullptr && !block.code_language.empty()) {
            lines = highlighter_->Highlight(block.code_text, block.code_language,
                                            block.code_block_id);
        } else {
            size_t cursor = 0;
            while (cursor <= block.code_text.size()) {
                size_t next = block.code_text.find('\n', cursor);
                if (next == std::string::npos) next = block.code_text.size();
                lines.push_back(WrappedLine({TextRun{block.code_text.substr(cursor, next - cursor)}},
                                            MarkerColor()));
                cursor = next + 1;
            }
        }
        // A rule down the block's left edge: a fence with no or an unknown
        // language renders in syntax_plain, which a theme may well make the
        // body color, and two spaces of indent alone did not tell it from
        // prose. separatorCharacter: the rule runs down a wrapped line's rows
        // too.
        Elements indented;
        indented.reserve(lines.size());
        for (Element& line : lines) {
            indented.push_back(ftxui::hbox({ftxui::separatorCharacter("\u258F") | Mute(),
                                            ftxui::text(" "), std::move(line)}));
        }
        // syntax_plain as the block's base color: untagged blocks and the
        // highlighter's plain gaps read as code, not as the surrounding prose
        // (token colors applied inside still win).
        if (theme_ != nullptr) {
            return ftxui::vbox(std::move(indented)) |
                   ftxui::color(theme_->ColorFor("syntax_plain"));
        }
        return ftxui::vbox(std::move(indented));
    }

    // A cell's runs as Elements: `wrap` lets its lines reflow (the stacked
    // layout); a grid cell keeps each line whole, so the grid's width is its
    // cells' natural width.
    Element CellElement(const TableCell& cell, bool wrap) const {
        Elements lines;
        for (const InlineLine& line : cell.lines) {
            if (wrap) {
                lines.push_back(LineElement(line));
            } else {
                lines.push_back(line.empty() ? ftxui::text("") : ftxui::hbox(ItemElements(line)));
            }
        }
        Element element = lines.size() == 1 ? lines.front() : ftxui::vbox(std::move(lines));
        return cell.header ? element | ftxui::bold : element;
    }

    // A GFM table: a grid while it fits, else each body row stacked as
    // "header  value" lines, rows apart by a rule -- every cell stays
    // readable, however narrow the terminal. A label over
    // kStackedLabelMaxColumns gets a line of its own, its value indented
    // below it, and leaves the shared label column to the shorter ones.
    Element RenderTable(std::vector<std::vector<TableCell>> rows) {
        if (rows.empty()) return ftxui::text("");
        std::vector<Elements> grid;
        for (const std::vector<TableCell>& row : rows) {
            Elements cells;
            for (std::size_t c = 0; c < row.size(); ++c) {
                const TableCell& cell = row[c];
                Element element = CellElement(cell, /*wrap=*/false);
                switch (cell.align) {
                    case MD_ALIGN_CENTER: element = element | ftxui::hcenter; break;
                    case MD_ALIGN_RIGHT: element = element | ftxui::align_right; break;
                    case MD_ALIGN_LEFT:
                    case MD_ALIGN_DEFAULT:
                        break;
                }
                // Padded, so the grid's columns do not abut -- not after the
                // last, or the fit test measured two columns nothing draws.
                cells.push_back(c + 1 < row.size()
                                    ? ftxui::hbox({std::move(element), ftxui::text("  ")})
                                    : std::move(element));
            }
            grid.push_back(std::move(cells));
        }
        // GFM: the first row is the header row, the rest are the body. Each
        // body row repeats the header labels, each repeat a fresh text() of
        // the header's plain text: one Element laid out in several places
        // draws only in the last.
        const std::vector<TableCell>& header = rows.front();
        Elements stacked;
        if (rows.size() == 1) {
            for (const TableCell& cell : header) stacked.push_back(CellElement(cell, true));
        }
        const auto long_label = [](const TableCell& cell) {
            return Utf8ColumnWidth(cell.text) > kStackedLabelMaxColumns;
        };
        int label_width = 0;
        for (const TableCell& cell : header) {
            if (long_label(cell)) continue;
            label_width = std::max(label_width, static_cast<int>(Utf8ColumnWidth(cell.text)));
        }
        for (std::size_t r = 1; r < rows.size(); ++r) {
            if (r > 1) stacked.push_back(ftxui::separatorLight() | Mute());
            for (std::size_t c = 0; c < rows[r].size(); ++c) {
                if (c < header.size() && long_label(header[c])) {
                    // Wrapped at its spaces, so a label wider than the
                    // terminal still shows (a single word wider than it is
                    // clipped), and its value gets nearly the full width.
                    stacked.push_back(ftxui::paragraph(header[c].text) | ftxui::bold);
                    stacked.push_back(ftxui::hbox(
                        {ftxui::text("  "),
                         CellElement(rows[r][c], /*wrap=*/true) | ftxui::flex_shrink}));
                    continue;
                }
                Elements line;
                if (c < header.size()) {
                    line.push_back(ftxui::text(header[c].text) | ftxui::bold |
                                   ftxui::size(ftxui::WIDTH, ftxui::EQUAL, label_width));
                    line.push_back(ftxui::text("  "));
                }
                line.push_back(CellElement(rows[r][c], /*wrap=*/true) | ftxui::flex_shrink);
                stacked.push_back(ftxui::hbox(std::move(line)));
            }
        }
        return std::make_shared<FitOrNode>(ftxui::gridbox(std::move(grid)),
                                           ftxui::vbox(std::move(stacked)));
    }

    Element RenderQuote(Elements children) {
        Elements quoted;
        quoted.reserve(children.size());
        for (Element& child : children) {
            // A bar that fills the child's full height: a one-row "> "
            // text beside a wrapped paragraph marked only its first line.
            quoted.push_back(ftxui::hbox(
                {ftxui::separatorCharacter("│") | Mute(), ftxui::text(" "), std::move(child)}));
        }
        return ftxui::vbox(std::move(quoted));
    }

    Element RenderListItem(Block& block) {
        std::string marker;
        if (block.is_task) {
            marker = std::string("[") + (block.task_mark == ' ' ? " " : "x") + "] ";
        } else if (block.is_ordered) {
            marker = std::to_string(block.ordered_index) + ". ";
        } else {
            marker = "- ";
        }
        // Tight lists stream their text DIRECTLY into the LI with no MD_BLOCK_P
        // wrapper (md4c, CommonMark tight-list rule), so the item's own inline
        // content comes first; nested blocks (a loose paragraph, a sublist)
        // follow. The marker prefixes the first; the rest indent under it.
        Elements body;
        if (!block.current_line.empty() || !block.lines.empty()) {
            body.push_back(RenderInlineBlock(block));
        }
        for (Element& child : block.children) body.push_back(std::move(child));
        if (body.empty()) body.push_back(ftxui::text(""));
        body.front() = ftxui::hbox({ftxui::text(marker), body.front()});
        const std::string indent(marker.size(), ' ');
        for (size_t i = 1; i < body.size(); ++i) {
            body[i] = ftxui::hbox({ftxui::text(indent), body[i]});
        }
        return ftxui::vbox(std::move(body));
    }

    Element ComposeDocument(Elements blocks) {
        // A blank line between blocks: without it paragraphs fuse into one
        // visual mass.
        Elements with_spacing;
        with_spacing.reserve(blocks.size() * 2);
        bool first = true;
        for (Element& block : blocks) {
            if (!first) with_spacing.push_back(ftxui::text(""));
            with_spacing.push_back(std::move(block));
            first = false;
        }
        return ftxui::vbox(std::move(with_spacing));
    }

    const Theme* theme_;
    const CodeHighlighter* highlighter_;
    std::string_view indent_source_;
    // The theme's colours a word's style draws in, looked up once.
    ftxui::Color code_color_;
    ftxui::Color muted_color_;
    int in_container_ = 0;   // open list items and quotes (KeepIndent)
    std::stack<Block> stack_;
    Element finished_doc_ = ftxui::text("");
    // Ordinal position of each code fence within this Render() call, so the
    // highlighter's incremental parse cache can key on the BLOCK, not just
    // the language -- two same-language fences in one message used to share
    // one cache slot and evict each other's incremental base every tick.
    std::size_t next_code_block_id_ = 0;
};

int EnterBlockCb(MD_BLOCKTYPE type, void* detail, void* userdata) {
    return static_cast<Renderer*>(userdata)->EnterBlock(type, detail);
}
int LeaveBlockCb(MD_BLOCKTYPE type, void* detail, void* userdata) {
    return static_cast<Renderer*>(userdata)->LeaveBlock(type, detail);
}
int EnterSpanCb(MD_SPANTYPE type, void* detail, void* userdata) {
    return static_cast<Renderer*>(userdata)->EnterSpan(type, detail);
}
int LeaveSpanCb(MD_SPANTYPE type, void* detail, void* userdata) {
    return static_cast<Renderer*>(userdata)->LeaveSpan(type, detail);
}
int TextCb(MD_TEXTTYPE type, const MD_CHAR* data, MD_SIZE size, void* userdata) {
    return static_cast<Renderer*>(userdata)->Text(type, data, size);
}

}  // namespace

MarkdownRenderer::MarkdownRenderer(const Theme* theme, const CodeHighlighter* highlighter)
    : theme_(theme), highlighter_(highlighter) {}

ftxui::Element MarkdownRenderer::Render(std::string_view markdown_text,
                                       const plugins::MarkdownOptions& options) const {
    Renderer renderer(theme_, highlighter_,
                      options.keep_indent ? markdown_text : std::string_view{});
    const MD_PARSER parser = {
        0,  // abi_version
        // GITHUB plus LATEXMATHSPANS: $...$ from math-heavy models gets a dim
        // style rather than reading as ordinary text. Divergence from the
        // dialect presets is recorded in ARCHITECTURE.md ("TUI rendering").
        // Off on request: a user's typed shell line is not math.
        MD_DIALECT_GITHUB | (options.math_spans ? MD_FLAG_LATEXMATHSPANS : 0u),
        EnterBlockCb,
        LeaveBlockCb,
        EnterSpanCb,
        LeaveSpanCb,
        TextCb,
        nullptr,  // debug
        nullptr,  // syntax
    };
    // md_parse reports allocation failure only; malformed markdown still parses
    // (it is plain text at worst).
    if (markdown_text.size() > static_cast<std::size_t>(std::numeric_limits<MD_SIZE>::max())) {
        // MD_SIZE is 32-bit: a message beyond 4 GiB cannot reach md_parse in
        // one piece (theoretical for a TUI, but the truncation would be silent).
        return ftxui::text("message too large to render");
    }
    // A failed parse (out of memory) drew nothing of the message: its text,
    // unformatted, is the honest fallback.
    if (md_parse(markdown_text.data(), static_cast<MD_SIZE>(markdown_text.size()), &parser,
                 &renderer) != 0) {
        return ftxui::paragraph(std::string(markdown_text));
    }
    return renderer.Finish();
}

}  // namespace minimal::client::markdown_md4c
