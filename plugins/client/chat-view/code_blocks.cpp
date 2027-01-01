#include "code_blocks.hpp"

#include <cstddef>
#include <optional>

namespace minimal::client::chat_view {
namespace {

// CommonMark's fence (spec 4.5): an external fact, not a policy.
constexpr std::size_t kMinFenceLength = 3;  // NOLINT(readability-magic-numbers)
// CommonMark's tab stop (spec 2.2): indentation is measured in columns.
constexpr std::size_t kTabStop = 4;  // NOLINT(readability-magic-numbers)
// CommonMark's fence indentation (spec 4.5): up to three spaces.
constexpr std::size_t kMaxFenceIndent = 3;  // NOLINT(readability-magic-numbers)

struct Fence {
    std::size_t indent = 0;           // bytes before the marker
    std::size_t indent_columns = 0;   // the same, in columns
    char marker = '`';
    std::size_t length = 0;
    std::string_view info;   // what follows the run, trimmed
};

std::string_view Trim(std::string_view s) {
    while (!s.empty() && (s.front() == ' ' || s.front() == '\t')) s.remove_prefix(1);
    while (!s.empty() && (s.back() == ' ' || s.back() == '\t' || s.back() == '\r')) {
        s.remove_suffix(1);
    }
    return s;
}

bool IsIndent(char c) { return c == ' ' || c == '\t'; }

// The column after `c` at column `column`.
std::size_t ColumnAfter(char c, std::size_t column) {
    return c == '\t' ? (column / kTabStop + 1) * kTabStop : column + 1;
}

std::optional<Fence> FenceOf(std::string_view line) {
    Fence fence;
    while (fence.indent < line.size() && IsIndent(line[fence.indent])) {
        fence.indent_columns = ColumnAfter(line[fence.indent], fence.indent_columns);
        ++fence.indent;
    }
    if (fence.indent >= line.size()) return std::nullopt;
    fence.marker = line[fence.indent];
    if (fence.marker != '`' && fence.marker != '~') return std::nullopt;
    std::size_t end = fence.indent;
    while (end < line.size() && line[end] == fence.marker) ++end;
    fence.length = end - fence.indent;
    if (fence.length < kMinFenceLength) return std::nullopt;
    fence.info = Trim(line.substr(end));
    // A backtick fence's info string may not hold a backtick (it would be
    // inline code instead).
    if (fence.marker == '`' && fence.info.find('`') != std::string_view::npos) return std::nullopt;
    return fence;
}

// The last line's newline comes off: pasted into a shell, it would run the
// last command before the reader could look at it. All of them: a block that
// ends in a blank line -- or one of only spaces -- would still run it.
CodeBlock Finished(CodeBlock block) {
    std::string& code = block.code;
    while (!code.empty()) {
        while (!code.empty() && code.back() == '\n') code.pop_back();
        const std::size_t newline = code.find_last_of('\n');
        const std::size_t last_line = newline == std::string::npos ? 0 : newline + 1;
        if (code.find_first_not_of(" \t", last_line) != std::string::npos) break;
        code.erase(newline == std::string::npos ? 0 : newline);   // a blank last line
    }
    return block;
}

}  // namespace

std::vector<CodeBlock> FencedCodeBlocks(std::string_view markdown) {
    std::vector<CodeBlock> blocks;
    std::optional<Fence> open;
    CodeBlock current;
    std::size_t pos = 0;
    while (pos < markdown.size()) {
        const std::size_t newline = markdown.find('\n', pos);
        const std::string_view line = markdown.substr(
            pos, newline == std::string_view::npos ? std::string_view::npos : newline - pos);
        pos = newline == std::string_view::npos ? markdown.size() : newline + 1;

        const std::optional<Fence> fence = FenceOf(line);
        if (!open) {
            if (!fence) continue;
            open = fence;
            const std::string_view info = fence->info;
            current = {std::string(info.substr(0, info.find_first_of(" \t"))), ""};
            continue;
        }
        // A closing fence sits at most kMaxFenceIndent columns deeper than
        // the opening one: deeper, it is the code's own text.
        if (fence && fence->marker == open->marker && fence->length >= open->length &&
            fence->info.empty() && fence->indent_columns <= open->indent_columns + kMaxFenceIndent) {
            blocks.push_back(Finished(std::move(current)));
            current = {};
            open.reset();
            continue;
        }
        // The opening fence's indentation comes off each content line, as
        // far as the line has it -- by columns: a tab wider than what is left
        // of it stays, as the content's own (a Makefile recipe under a
        // space-indented fence).
        std::size_t strip = 0;
        std::size_t column = 0;
        while (strip < line.size() && IsIndent(line[strip])) {
            const std::size_t next = ColumnAfter(line[strip], column);
            if (next > open->indent_columns) break;
            column = next;
            ++strip;
        }
        std::string_view content = line.substr(strip);
        if (!content.empty() && content.back() == '\r') content.remove_suffix(1);
        current.code.append(content);
        current.code += '\n';
    }
    // An unclosed fence runs to the end of the text (CommonMark), as a reply
    // cut off mid-block -- or still streaming -- does.
    if (open) blocks.push_back(Finished(std::move(current)));
    return blocks;
}

}  // namespace minimal::client::chat_view
