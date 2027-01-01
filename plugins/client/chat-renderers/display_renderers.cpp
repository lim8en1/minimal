// Core renderers for the core display-payload kinds (docs/EXTENSIBILITY.md,
// "Tool-result display payloads"). Each throws on a payload it cannot draw --
// nlohmann's at()/get() do that for a missing or mistyped field -- and
// ChatView contains it and falls back to the text row.

#include <algorithm>
#include <cstdint>
#include <memory>
#include <string>
#include <string_view>

#include "chat_renderers.hpp"
#include "minimal/client/sdk/utf8.hpp"
#include "minimal/client/sdk/tool_status.hpp"
#include "minimal/client/sdk/policy.hpp"
#include "policy.hpp"

namespace minimal::client::chat_renderers {

using namespace minimal::client::plugins;
namespace {

using ftxui::Element;
using ftxui::Elements;



// The path's extension when a grammar supports it. The highlighter's alias
// table already maps the common extensions ("py", "rs", "h") to languages.
std::string LanguageOf(std::string_view path, const CodeHighlighter& highlighter) {
    const auto slash = path.find_last_of('/');
    const auto name = slash == std::string_view::npos ? path : path.substr(slash + 1);
    const auto dot = name.find_last_of('.');
    if (dot == std::string_view::npos || dot + 1 >= name.size()) return {};
    std::string extension(name.substr(dot + 1));
    return highlighter.CanonicalLanguageFor(extension).empty() ? std::string{} : extension;
}

std::string PadLeft(const std::string& text, std::size_t width) {
    return text.size() >= width ? text : std::string(width - text.size(), ' ') + text;
}

// Highlighted lines for `lines` (already Printable), one Element each; plain
// text when the language is unknown or the highlighter disagrees on the count.
Elements CodeLines(const std::vector<std::string>& lines, const std::string& language,
                   const CodeHighlighter& highlighter, const Theme& theme) {
    using namespace ftxui;
    if (!language.empty() && !lines.empty()) {
        std::string code;
        for (std::size_t i = 0; i < lines.size(); ++i) {
            if (i > 0) code += '\n';
            code += lines[i];
        }
        Elements highlighted = highlighter.Highlight(code, language);
        if (highlighted.size() == lines.size()) return highlighted;
    }
    // Wrapping like the highlighter's own lines (Folded): a line wider than
    // the row used to lose its tail at the edge.
    Elements plain;
    for (const auto& line : lines) {
        plain.push_back(Folded(line, theme.ColorFor("assistant_message"), theme));
    }
    return plain;
}

// "▸ ✓ <name>" -- the default row's own headline (tool_status.hpp), so rows
// read alike whoever draws them -- then per-kind detail. One line collapsed.
// Exactly one detail element (the variable-width subject: a command, a path)
// carries flex_shrink: with none, an overflowing row is cut proportionally
// across every cell -- "bash" read "bas" and "12ms" read "12m".
Element Header(const ToolResultView& result, Elements detail, const Theme& theme,
               const RowRenderContext& ctx) {
    using namespace ftxui;
    const std::string name =
        result.tool_name.empty() ? std::string("tool") : std::string(result.tool_name);
    Elements line{Disclosure(ctx, theme),
                  ToolHeadline(result.is_error ? ToolStatus::Failed : ToolStatus::Ok, name, theme)};
    for (auto& element : detail) line.push_back(std::move(element));
    return hbox(std::move(line));
}

// --- diff --------------------------------------------------------------------

class DiffRenderer final : public DisplayRenderer {
public:
    explicit DiffRenderer(const CodeHighlighter& highlighter) : highlighter_(highlighter) {}

    std::string_view kind() const override { return "diff"; }

    Element Render(const ToolResultView& result, const Theme& theme,
                   const RowRenderContext& ctx) const override {
        using namespace ftxui;
        const auto& path = result.display.at("path").get_ref<const std::string&>();
        const auto& hunks = result.display.at("hunks");

        int added = 0;
        int removed = 0;
        int widest = 1;
        for (const auto& hunk : hunks) {
            for (const auto& line : hunk.at("lines")) {
                const auto& op = line.at("op").get_ref<const std::string&>();
                if (op == "+") ++added;
                if (op == "-") ++removed;
            }
            // The last line a hunk numbers is start + count - 1.
            widest = std::max({widest,
                               hunk.at("old_start").get<int>() + hunk.at("old_count").get<int>() - 1,
                               hunk.at("new_start").get<int>() + hunk.at("new_count").get<int>() - 1});
        }

        // The path is the one part allowed to shrink (see Header).
        Elements detail{text(" " + path) | color(theme.ColorFor("assistant_message")) |
                        flex_shrink};
        if (result.display.value("created", false)) {
            detail.push_back(text(" (new file)") | color(theme.ColorFor("diff_added")));
        }
        detail.push_back(text("  +" + std::to_string(added)) | color(theme.ColorFor("diff_added")));
        detail.push_back(text(" -" + std::to_string(removed)) |
                         color(theme.ColorFor("diff_removed")));
        Elements parts{Header(result, std::move(detail), theme, ctx)};
        if (ctx.collapsed) return vbox(std::move(parts));
        if (hunks.empty()) {
            parts.push_back(text("  (no changes)") | Muted(theme));
            return vbox(std::move(parts));
        }

        const std::size_t gutter = std::to_string(widest).size();
        const std::string language = LanguageOf(path, highlighter_);
        bool first = true;
        for (const auto& hunk : hunks) {
            if (!first) {
                parts.push_back(text(std::string(gutter * 2 + 2, ' ') + "⋯") |
                                color(theme.ColorFor("diff_hunk")));
            }
            first = false;
            AppendHunk(hunk, gutter, language, theme, parts);
        }
        return vbox(std::move(parts));
    }

private:
    void AppendHunk(const nlohmann::json& hunk, std::size_t gutter, const std::string& language,
                    const Theme& theme, Elements& parts) const {
        using namespace ftxui;
        // Context lines are highlighted as one block of the NEW side (context
        // plus added lines), so multi-line constructs keep their colors;
        // added/removed lines take the flat diff colors -- the marker that
        // matters most in a review.
        std::vector<std::string> texts;
        std::vector<std::string> new_side;
        for (const auto& line : hunk.at("lines")) {
            texts.push_back(ExpandTabs(line.at("text").get_ref<const std::string&>()));
            if (line.at("op").get_ref<const std::string&>() != "-") new_side.push_back(texts.back());
        }
        const Elements highlighted = CodeLines(new_side, language, highlighter_, theme);

        const int old_count = hunk.at("old_count").get<int>();
        const int new_count = hunk.at("new_count").get<int>();
        // An empty side's start is the line BEFORE the hunk (unified-diff rule).
        int old_no = hunk.at("old_start").get<int>() + (old_count > 0 ? 0 : 1);
        int new_no = hunk.at("new_start").get<int>() + (new_count > 0 ? 0 : 1);
        std::size_t new_index = 0;
        const auto& lines = hunk.at("lines");
        for (std::size_t i = 0; i < lines.size(); ++i) {
            const auto& op = lines[i].at("op").get_ref<const std::string&>();
            const std::string old_col =
                op == "+" ? std::string(gutter, ' ') : PadLeft(std::to_string(old_no++), gutter);
            const std::string new_col =
                op == "-" ? std::string(gutter, ' ') : PadLeft(std::to_string(new_no++), gutter);
            Element numbers = text(old_col + " " + new_col + " ") | Muted(theme);
            // A line wider than the row wraps (Folded) rather than losing
            // its tail at the edge -- in a review, the tail is often the change.
            if (op == "+") {
                ++new_index;
                const ftxui::Color added = theme.ColorFor("diff_added");
                parts.push_back(
                    hbox({numbers, text("+ ") | color(added), Folded(texts[i], added, theme)}));
            } else if (op == "-") {
                const ftxui::Color removed = theme.ColorFor("diff_removed");
                parts.push_back(hbox(
                    {numbers, text("- ") | color(removed), Folded(texts[i], removed, theme)}));
            } else {
                parts.push_back(hbox({numbers, text("  "), highlighted[new_index++]}));
            }
        }
    }

    const CodeHighlighter& highlighter_;
};

// --- file --------------------------------------------------------------------

class FileRenderer final : public DisplayRenderer {
public:
    explicit FileRenderer(const CodeHighlighter& highlighter) : highlighter_(highlighter) {}

    std::string_view kind() const override { return "file"; }

    Element Render(const ToolResultView& result, const Theme& theme,
                   const RowRenderContext& ctx) const override {
        using namespace ftxui;
        const auto& display = result.display;
        const auto& path = display.at("path").get_ref<const std::string&>();
        const int start = display.at("start_line").get<int>();
        const int end = display.at("end_line").get<int>();
        const auto total = display.at("total_lines").get<std::int64_t>();

        Elements detail{text(" " + path) | color(theme.ColorFor("assistant_message")) | flex_shrink,
                        text("  lines " + std::to_string(start) + "–" + std::to_string(end) +
                             " of " + std::to_string(total)) |
                            Muted(theme)};
        Elements parts{Header(result, std::move(detail), theme, ctx)};
        if (ctx.collapsed) return vbox(std::move(parts));

        std::vector<std::string> lines;
        for (const auto& line : display.at("lines")) {
            lines.push_back(ExpandTabs(line.get_ref<const std::string&>()));
        }
        const Elements code = CodeLines(lines, LanguageOf(path, highlighter_), highlighter_, theme);
        const std::size_t gutter = std::to_string(end).size();
        for (std::size_t i = 0; i < code.size(); ++i) {
            parts.push_back(hbox({text(PadLeft(std::to_string(start + static_cast<int>(i)), gutter) +
                                       "  ") |
                                      Muted(theme),
                                  code[i]}));
        }
        if (display.value("truncated", false) && total > end) {
            parts.push_back(text("  ··· " + std::to_string(total - end) + " more lines") | Muted(theme));
        }
        return vbox(std::move(parts));
    }

private:
    const CodeHighlighter& highlighter_;
};

// --- process -----------------------------------------------------------------

class ProcessRenderer final : public DisplayRenderer {
public:
    std::string_view kind() const override { return "process"; }

    Element Render(const ToolResultView& result, const Theme& theme,
                   const RowRenderContext& ctx) const override {
        using namespace ftxui;
        const auto& display = result.display;
        const auto& full_command = display.at("command").get_ref<const std::string&>();
        const bool multiline = full_command.find('\n') != std::string::npos;
        // Collapsed: the first line and how many follow. Expanded, a
        // multi-line command is shown whole below the header instead -- it
        // was never visible anywhere, the header kept only its first line.
        Elements detail;
        if (ctx.collapsed || !multiline) {
            std::string command = FirstLineSummary(full_command);
            if (command.size() > kToolInputSummaryBytes) {
                command = common::TruncateUtf8Bytes(command, kToolInputSummaryBytes) + "…";
            }
            detail.push_back(text(" $ " + command) | color(theme.ColorFor("assistant_message")) |
                             flex_shrink);
        }
        detail.push_back(Badge(display, theme));
        // FormatDuration reads a negative one as no time: nothing drawn.
        if (display.contains("duration_ms")) {
            const std::string took = FormatDuration(display.at("duration_ms").get<std::int64_t>());
            if (!took.empty()) detail.push_back(text("  " + took) | Muted(theme));
        }
        Elements parts{Header(result, std::move(detail), theme, ctx)};
        if (ctx.collapsed) return vbox(std::move(parts));
        // Capped like the default row's input summary: the command says what
        // ran, the output under it is what the row is for.
        if (multiline) parts.push_back(CommandBlock(CapExpandedSummary(ExpandTabs(full_command)), theme));

        bool cut = display.value("output_truncated", false);
        const auto output_field = display.find("output");
        const std::string_view output =
            output_field != display.end()
                ? ResultTail(output_field->get_ref<const std::string&>(), cut)
                : std::string_view{};
        if (!output.empty()) {
            parts.push_back(Preformatted((cut ? "... " : "") + ExpandTabs(output), theme) |
                            color(theme.ColorFor("system_message")));
        }
        return vbox(std::move(parts));
    }

private:
    // "$ " before the first line, its width of indent before the rest, so the
    // command reads as one block apart from the output under it.
    static Element CommandBlock(const std::string& command, const Theme& theme) {
        using namespace ftxui;
        Elements lines;
        std::size_t start = 0;
        while (start <= command.size()) {
            auto end = command.find('\n', start);
            if (end == std::string::npos) end = command.size();
            std::string line = ExpandTabs(command.substr(start, end - start));
            if (!line.empty() && line.back() == '\r') line.pop_back();
            if (end == command.size() && line.empty() && !lines.empty()) break;   // trailing '\n'
            // Folded, not paragraph(): its spacing (a loop body's indent,
            // a quoted run of spaces) is meaning.
            lines.push_back(hbox({text(lines.empty() ? "$ " : "  "),
                                  Folded(line, ftxui::Color::Default, theme)}) |
                            color(theme.ColorFor("assistant_message")));
            start = end + 1;
        }
        return vbox(std::move(lines));
    }

    static Element Badge(const nlohmann::json& display, const Theme& theme) {
        using namespace ftxui;
        if (display.value("cancelled", false)) {
            return text("  cancelled") | color(theme.ColorFor("attention"));
        }
        if (display.value("timed_out", false)) {
            return text("  timed out") | color(theme.ColorFor("attention"));
        }
        if (display.contains("signal")) {
            return text("  signal " + std::to_string(display.at("signal").get<int>())) |
                   color(theme.ColorFor("error"));
        }
        // Handed to the background: it has no exit status yet, and the run
        // did not fail -- its result arrives with the task.
        if (const auto task = display.find("background_task");
            task != display.end() && task->is_string()) {
            return text("  background task " + task->get<std::string>()) | Muted(theme);
        }
        if (!display.contains("exit_code")) return text("  exit ?") | color(theme.ColorFor("error"));
        const int code = display.at("exit_code").get<int>();
        if (code == 0) return emptyElement();   // the headline's ✓ already says it
        return text("  exit " + std::to_string(code)) | color(theme.ColorFor("error"));
    }
};

// --- markdown ----------------------------------------------------------------

class MarkdownDisplayRenderer final : public DisplayRenderer {
public:
    explicit MarkdownDisplayRenderer(const MarkdownEngine& engine) : engine_(engine) {}

    std::string_view kind() const override { return "markdown"; }

    Element Render(const ToolResultView& result, const Theme& theme,
                   const RowRenderContext& ctx) const override {
        using namespace ftxui;
        // What the call was about (which skill, which list), as the default
        // row says it: the headline alone named only the tool.
        Elements detail;
        if (const std::string subject = SummarizeToolInput(result.tool_input); !subject.empty()) {
            detail.push_back(text("  " + subject) | Muted(theme) | flex_shrink);
        }
        Elements parts{Header(result, std::move(detail), theme, ctx)};
        if (ctx.collapsed) return vbox(std::move(parts));
        // `text` is optional: absent means "render the result text itself"
        // (the one sanctioned exception to self-containment -- identical
        // content, so duplicating it would buy nothing).
        const auto it = result.display.find("text");
        const std::string_view body = it != result.display.end()
                                          ? std::string_view(it->get_ref<const std::string&>())
                                          : result.result_text;
        parts.push_back(engine_.Render(body, theme));
        return vbox(std::move(parts));
    }

private:
    const MarkdownEngine& engine_;
};

}  // namespace

void RegisterDisplayRenderers(DisplayRendererRegistry& registry, const MarkdownEngine& engine,
                              const CodeHighlighter& highlighter) {
    // Fallbacks, like the message kinds: a plugin's claim of one kind wins.
    registry.RegisterFallback(std::make_unique<DiffRenderer>(highlighter));
    registry.RegisterFallback(std::make_unique<FileRenderer>(highlighter));
    registry.RegisterFallback(std::make_unique<ProcessRenderer>());
    registry.RegisterFallback(std::make_unique<MarkdownDisplayRenderer>(engine));
}

}  // namespace minimal::client::chat_renderers
