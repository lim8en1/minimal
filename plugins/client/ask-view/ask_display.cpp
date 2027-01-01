#include "ask_display.hpp"

#include <algorithm>
#include <string>
#include <vector>

#include "answer_field.hpp"
#include "minimal/client/sdk/tool_status.hpp"
#include "minimal/client/sdk/utf8.hpp"
#include "minimal/client/sdk/wrapped_line.hpp"
#include "policy.hpp"

namespace minimal::ask_view {

namespace plugins = minimal::client::plugins;
using minimal::client::Theme;

namespace {

// The answer as display lines (none: not answered). A typed answer keeps its
// own lines -- a pasted JSON block reads as one, not as one long row with the
// line breaks drawn raw.
std::vector<std::string> AnswerLines(const nlohmann::json& question) {
    const auto& other = question.at("other").get_ref<const std::string&>();
    if (!other.empty()) {
        std::vector<std::string> lines = AnswerDisplayLines(other);
        lines.front() = "your answer: " + lines.front();
        return lines;
    }
    std::string joined;
    for (const auto& label : question.at("selected")) {
        if (!joined.empty()) joined += ", ";
        joined += label.get<std::string>();
    }
    if (joined.empty()) return {};
    return {joined};
}

// One drawn answer line, cut at kDisplayLineMaxBytes: a long answer typed
// without line breaks is one line, and wrapped whole it took hundreds of rows.
std::string Capped(const std::string& line) {
    if (line.size() <= kDisplayLineMaxBytes) return line;
    return minimal::common::TruncateUtf8Bytes(line, kDisplayLineMaxBytes) + " …";
}

// Why nothing was answered, in the user's terms.
std::string OutcomeText(const std::string& outcome) {
    if (outcome == "dismissed") return "dismissed without answering";
    if (outcome == "timed_out") return "no answer before the unattended timeout";
    if (outcome == "cancelled") return "cancelled with the turn";
    if (outcome == "unavailable") return "no one could answer (no interactive client)";
    return "not answered";
}

}  // namespace

ftxui::Element AskDisplayRenderer::Render(const plugins::ToolResultView& result,
                                          const Theme& theme,
                                          const plugins::RowRenderContext& ctx) const {
    using namespace ftxui;
    using minimal::client::ToolStatus;
    const auto& display = result.display;
    const auto& questions = display.at("questions");
    const auto& outcome = display.at("outcome").get_ref<const std::string&>();
    const bool answered = outcome == "answered";

    const std::string name =
        result.tool_name.empty() ? std::string("ask_user") : std::string(result.tool_name);
    Elements line{minimal::client::Disclosure(ctx, theme),
                  minimal::client::ToolHeadline(
                      result.is_error ? ToolStatus::Failed : ToolStatus::Ok, name, theme)};

    if (ctx.collapsed) {
        // One line: the first question and its answer (or why there is none).
        std::string summary;
        if (!questions.empty()) {
            // The question cut first: a wide one left no room for the answer.
            std::string question = questions[0].at("question").get<std::string>();
            std::replace(question.begin(), question.end(), '\n', ' ');
            summary = minimal::client::TruncateUtf8Columns(question, kDisplaySummaryQuestionColumns);
            const auto answer = answered ? AnswerLines(questions[0]) : std::vector<std::string>{};
            // One line: the answer's first, marked when more follow.
            summary += "  -> " + (answer.empty() ? (answered ? std::string("(not answered)")
                                                             : OutcomeText(outcome))
                                                 : answer.front() + (answer.size() > 1 ? " …" : ""));
            if (questions.size() > 1) {
                summary += "  (+" + std::to_string(questions.size() - 1) + " more)";
            }
        }
        // The row is one line: a line break the model wrote into the question
        // would make it two, and a long summary clips itself, never the
        // disclosure glyph and tool name beside it.
        std::replace(summary.begin(), summary.end(), '\n', ' ');   // words stay apart
        summary = minimal::client::TruncateUtf8Columns(
            minimal::client::StripControlChars(summary), kDisplaySummaryColumns);
        line.push_back(text("  " + summary) | minimal::client::Muted(theme) | xflex_shrink);
        return hbox(std::move(line));
    }

    Elements rows{hbox(std::move(line))};
    for (const auto& question : questions) {
        const auto& header = question.at("header").get_ref<const std::string&>();
        const auto& text_q = question.at("question").get_ref<const std::string&>();
        rows.push_back(paragraph((header.empty() ? "" : header + ": ") + text_q) |
                       color(theme.ColorFor("system_message")));
        if (!answered) continue;
        const auto answer = AnswerLines(question);
        if (answer.empty()) {
            rows.push_back(paragraph("  (not answered)") | minimal::client::Muted(theme));
            continue;
        }
        const Color answer_color = theme.ColorFor("assistant_message");
        // Each line kept as typed -- paragraph() would fold a pasted block's
        // indentation away, and clip a word wider than the row (a URL, a
        // minified JSON answer) with its tail off-screen. The prefix is a
        // column of its own, so a continuation row's marker lines up under
        // the answer, not under the arrow. A long paste shows its first
        // lines and how many follow, not an element per line.
        const std::size_t shown = std::min(answer.size(), kDisplayAnswerMaxLines);
        for (std::size_t k = 0; k < shown; ++k) {
            rows.push_back(hbox({text(k == 0 ? "  -> " : "     ") | color(answer_color),
                                 minimal::client::WrappedLine({{Capped(answer[k]), answer_color}},
                                                              minimal::client::MutedColor(theme))}) |
                           bold);
        }
        if (answer.size() > shown) {
            rows.push_back(paragraph("     (+" + std::to_string(answer.size() - shown) +
                                     " more lines)") |
                           minimal::client::Muted(theme));
        }
    }
    if (!answered) {
        rows.push_back(paragraph("  " + OutcomeText(outcome)) | minimal::client::Muted(theme));
    }
    return vbox(std::move(rows));
}

}  // namespace minimal::ask_view
