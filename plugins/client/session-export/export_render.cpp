#include "export_render.hpp"

#include <algorithm>
#include <cctype>
#include <ctime>
#include <iomanip>
#include <limits>
#include <optional>
#include <sstream>
#include <unordered_map>
#include <unordered_set>
#include <utility>

#include <nlohmann/json.hpp>

#include "minimal/client/sdk/chat_model.hpp"
#include "minimal/client/sdk/tool_status.hpp"
#include "minimal/client/sdk/utf8.hpp"
#include "minimal/common/clock.hpp"
#include "minimal/common/notice_tags.hpp"
#include "minimal/common/signal_frame.hpp"
#include "minimal/proto/struct_json.hpp"
#include "policy.hpp"
#include "minimal/v1/session_service.pb.h"

namespace minimal::session_export {

namespace {

std::string FormatLocal(std::int64_t unix_ms, const char* format) {
    const std::time_t stamp = common::UnixMillisToTimeT(unix_ms);
    std::tm local{};
    localtime_r(&stamp, &local);
    std::ostringstream out;
    out << std::put_time(&local, format);
    return out.str();
}

std::string Stamp(std::int64_t unix_ms) {
    return unix_ms > 0 ? FormatLocal(unix_ms, "%Y-%m-%d %H:%M") : std::string{};
}

// A line without the markdown that opens it -- a quote's ">", a heading's
// "#"s, a list item's "- " or "* " -- and only that: "-5" and "**bold**"
// keep their first characters.
std::string_view WithoutLineMarkup(std::string_view line) {
    while (true) {
        const auto first = line.find_first_not_of(" \t\r");
        if (first == std::string_view::npos) return {};
        line.remove_prefix(first);
        if (line.front() == '>') {
            line.remove_prefix(1);
            continue;
        }
        const auto hashes = line.find_first_not_of('#');
        if (hashes > 0 && hashes != std::string_view::npos && line[hashes] == ' ') {
            line.remove_prefix(hashes);
            continue;
        }
        if (line.size() > 1 && (line[0] == '-' || line[0] == '*') && line[1] == ' ') {
            line.remove_prefix(1);
            continue;
        }
        return line;
    }
}

// The first non-blank line, cut to the preview width.
std::string Preview(const std::string& text) {
    std::istringstream lines(text);
    std::string source;
    while (std::getline(lines, source)) {
        std::string line(WithoutLineMarkup(source));
        if (line.empty()) continue;
        while (!line.empty() && (line.back() == ' ' || line.back() == '\r')) line.pop_back();
        return client::TruncateUtf8Columns(line, kPreviewColumns);
    }
    return {};
}

// A signal's is its body, not its frame.
std::string FirstUserText(const Transcript& transcript) {
    for (const auto& stored : transcript.messages) {
        if (stored.message().role() != v1::ROLE_USER) continue;
        for (const auto& block : stored.message().content()) {
            if (!block.has_text()) continue;
            const auto frame = common::ParseSignalFrame(block.text().text());
            if (const std::string line = Preview(frame ? frame->body : block.text().text());
                !line.empty()) {
                return line;
            }
        }
    }
    return {};
}

// A fence longer than any backtick run inside `body`, so the body cannot
// close it early.
std::string FenceFor(const std::string& body) {
    std::size_t longest = 0;
    std::size_t run = 0;
    for (const char c : body) {
        run = c == '`' ? run + 1 : 0;
        longest = std::max(longest, run);
    }
    return std::string(std::max<std::size_t>(3, longest + 1), '`');
}

std::string Indent(const std::string& body, const std::string& prefix) {
    std::string out;
    std::istringstream lines(body);
    std::string line;
    while (std::getline(lines, line)) {
        out += line.empty() ? prefix.substr(0, prefix.find_last_not_of(' ') + 1) : prefix + line;
        out += '\n';
    }
    return out;
}

std::string TrimTrailingNewlines(std::string text) {
    while (!text.empty() && (text.back() == '\n' || text.back() == '\r')) text.pop_back();
    return text;
}

// A tool result's own content: its text blocks, joined.
std::string ToolResultText(const v1::ToolResultBlock& result) {
    std::string text;
    for (const auto& inner : result.content()) {
        if (!inner.has_text()) continue;
        if (!text.empty()) text += '\n';
        text += inner.text().text();
    }
    return TrimTrailingNewlines(std::move(text));
}

// One labeled, verbatim body: a fenced block in markdown, an indented one in
// plain text.
std::string Verbatim(const std::string& label, const std::string& body, const std::string& lang,
                     bool plain) {
    if (plain) return "[" + label + "]\n" + Indent(body, "    ");
    const std::string fence = FenceFor(body);
    return "**" + label + "**\n\n" + fence + lang + "\n" + body + "\n" + fence + "\n";
}

// Every call and result in the transcript by tool_use_id, so a call's brief
// line can say how it ended, and a result whose call is not in the document
// (a bounded read or a compaction start cut between them) can still name it.
struct ToolIndex {
    std::unordered_map<std::string, const v1::ToolUseBlock*> uses;
    std::unordered_set<std::string> shown;   // calls at or after the document's first seq
    std::unordered_map<std::string, const v1::ToolResultBlock*> results;
};

// A subagent's report arrives as a result of the spawn call (the chat's
// ChatRowsFromMessages shows it as a system row, by the same name): words to
// read, not tool activity, so brief mode keeps it whole. The name is core's
// tool; the wire carries no other mark.
constexpr const char* kSpawnSubagentToolName = "spawn_subagent";

ToolIndex IndexTools(const Transcript& transcript, std::int64_t first_seq) {
    ToolIndex index;
    for (const auto& stored : transcript.messages) {
        for (const auto& block : stored.message().content()) {
            if (block.has_tool_use()) {
                // A repeated id: the later block wins, as in the chat (its
                // ChatRowsFromMessages: the later fragments complete a call).
                index.uses.insert_or_assign(block.tool_use().id(), &block.tool_use());
                if (stored.seq() >= first_seq) index.shown.insert(block.tool_use().id());
            } else if (block.has_tool_result()) {
                // The first result is the call's own answer; a later one under
                // the same id is a subagent's report, which stands on its own.
                index.results.emplace(block.tool_result().tool_use_id(), &block.tool_result());
            }
        }
    }
    return index;
}

// What the chat's collapsed row shows after the tool's name, for the display
// kinds it draws (chat-renderers' display_renderers.cpp), without the styling.
// Empty for any other kind, or a payload not shaped as expected: the caller
// falls back to the call's summary.
std::string DisplayDetail(const nlohmann::json& display) {
    if (!display.is_object()) return {};
    // Typed reads only: json::value() throws on a key of another type, and a
    // malformed payload must fall back, not fail the export.
    const auto bool_at = [&](const char* key) {
        const auto it = display.find(key);
        return it != display.end() && it->is_boolean() && it->get<bool>();
    };
    const auto string_at = [&](const char* key) {
        const auto it = display.find(key);
        return it != display.end() && it->is_string() ? it->get<std::string>() : std::string();
    };
    const auto int_at = [&](const char* key) -> std::optional<std::int64_t> {
        const auto it = display.find(key);
        if (it == display.end() || !it->is_number_integer()) return std::nullopt;
        return it->get<std::int64_t>();
    };
    const std::string kind = string_at("kind");
    if (kind == "diff") {
        const auto hunks = display.find("hunks");
        if (string_at("path").empty() || hunks == display.end() || !hunks->is_array()) return {};
        int added = 0;
        int removed = 0;
        for (const auto& hunk : *hunks) {
            if (!hunk.is_object()) continue;
            const auto lines = hunk.find("lines");
            if (lines == hunk.end() || !lines->is_array()) continue;
            for (const auto& line : *lines) {
                const auto op = line.is_object() ? line.find("op") : line.end();
                if (op == line.end() || !op->is_string()) continue;
                added += *op == "+" ? 1 : 0;
                removed += *op == "-" ? 1 : 0;
            }
        }
        return " " + string_at("path") + (bool_at("created") ? " (new file)" : "") +
               "  +" + std::to_string(added) + " -" + std::to_string(removed);
    }
    if (kind == "file") {
        const auto start = int_at("start_line");
        const auto end = int_at("end_line");
        const auto total = int_at("total_lines");
        if (string_at("path").empty() || !start || !end || !total) return {};
        return " " + string_at("path") + "  lines " + std::to_string(*start) + "–" +
               std::to_string(*end) + " of " + std::to_string(*total);
    }
    if (kind == "process") {
        if (string_at("command").empty()) return {};
        std::string detail = " $ " + client::OneLineSummary(string_at("command"));
        if (bool_at("cancelled")) {
            detail += "  cancelled";
        } else if (bool_at("timed_out")) {
            detail += "  timed out";
        } else if (const auto signal = int_at("signal")) {
            detail += "  signal " + std::to_string(*signal);
        } else if (const auto code = int_at("exit_code")) {
            if (*code != 0) detail += "  exit " + std::to_string(*code);
        } else if (const std::string task = string_at("background_task"); !task.empty()) {
            detail += "  background task " + task;   // no exit status yet, not a failure
        } else {
            detail += "  exit ?";
        }
        if (const auto ms = int_at("duration_ms"); ms && *ms >= 0) {
            detail += "  " + client::FormatDuration(*ms);
        }
        return detail;
    }
    return {};
}

// "✓ bash $ ls  12ms": one call as one line. `result` null = no result in the
// transcript (still running, or the session stopped before it answered).
std::string BriefLine(const std::string& name, const v1::ToolUseBlock* use,
                      const v1::ToolResultBlock* result) {
    const client::ToolStatus status = result == nullptr  ? client::ToolStatus::Pending
                                      : result->is_error() ? client::ToolStatus::Failed
                                                           : client::ToolStatus::Ok;
    std::string line = client::ToolStatusGlyph(status) + " " + (name.empty() ? "tool" : name);
    std::string detail;
    if (result != nullptr && result->has_display_json()) {
        detail = DisplayDetail(nlohmann::json::parse(result->display_json(), nullptr,
                                                     /*allow_exceptions=*/false));
    }
    if (detail.empty() && result != nullptr && !result->summary().empty()) {
        detail = " " + client::OneLineSummary(result->summary());
    }
    if (detail.empty() && use != nullptr) {
        const std::string input = client::SummarizeToolInput(proto::StructToJson(use->input()));
        if (!input.empty()) detail = " " + input;
    }
    return line + detail;
}

// What a result whose call is not in the read calls its tool: the name its
// display payload carries, else that the call is outside -- never a bare
// "tool", which reads as a tool of that name.
std::string OrphanResultName(const v1::ToolResultBlock& result) {
    if (result.has_display_json()) {
        const auto display = nlohmann::json::parse(result.display_json(), nullptr,
                                                   /*allow_exceptions=*/false);
        if (display.is_object()) {
            for (const char* key : {"tool_name", "tool"}) {
                const auto it = display.find(key);
                if (it == display.end() || !it->is_string()) continue;
                // Stripped first: a name of control characters alone is none.
                if (std::string name = client::StripControlChars(it->get<std::string>());
                    !name.empty()) {
                    return name;
                }
            }
        }
    }
    return "(call outside the export)";
}

// A delivered signal's frame (a schedule firing, another session's
// message): a user-role row of one text block nobody typed. nullopt for
// anything else, a frame that does not parse included -- that one stays the
// text it was stored as, as in the chat.
std::optional<common::SignalFrame> SignalOf(const v1::Message& message) {
    if (message.role() != v1::ROLE_USER || message.content_size() != 1 ||
        !message.content(0).has_text()) {
        return std::nullopt;
    }
    return common::ParseSignalFrame(message.content(0).text().text());
}

// A signal as the chat labels it: what arrived, then its attributes, with
// the body -- what the producer sent, unescaped -- under it.
std::string SignalPart(const common::SignalFrame& frame, bool plain) {
    std::string label = "↯ " + client::SignalTitle(frame);
    if (!plain) label = "**" + label + "**";
    if (const std::string details = client::SignalDetails(frame); !details.empty()) {
        label += " · " + details;
    }
    const std::string body = TrimTrailingNewlines(frame.body);
    if (body.empty()) return label + "\n";
    return label + (plain ? "\n" : "\n\n") + body + "\n";
}

// The rendered blocks of one message under `options`; empty = nothing left
// to show, and the message is dropped.
// A notice the server wrote into the user role: its body, without the tag
// lines that frame it for the model -- as the chat shows it (core's
// ServerNoticeBody, chat_model.cpp).
std::string NoticeBody(std::string_view text) {
    const auto open_end = text.find('>');
    if (open_end == std::string_view::npos) return std::string(text);
    std::string_view body = text.substr(open_end + 1);
    while (!body.empty() && (body.back() == '\n' || body.back() == '\r')) body.remove_suffix(1);
    // The closing tag, when the text ends with one: an unclosed notice keeps
    // a "</" of its own body (a path, a snippet of markup).
    if (const auto close = body.rfind("</"); close != std::string_view::npos &&
                                             !body.empty() && body.back() == '>' &&
                                             body.find('\n', close) == std::string_view::npos) {
        body = body.substr(0, close);
    }
    while (!body.empty() && (body.front() == '\n' || body.front() == '\r')) body.remove_prefix(1);
    while (!body.empty() && (body.back() == '\n' || body.back() == '\r')) body.remove_suffix(1);
    return std::string(body);
}

// A task without the budget line the harness appended to it: the model
// reads that line, a reader of the session is told the task (the chat
// view's BudgetLineAt: its opening, a round count and one closing
// parenthesis ending the text, on one line).
std::string WithoutBudgetLine(std::string text) {
    const std::size_t at = text.rfind(common::kTaskBudgetOpening);
    if (at == std::string::npos || text.empty() || text.back() != ')') return text;
    const std::string_view tail = std::string_view(text).substr(at + common::kTaskBudgetOpening.size());
    std::size_t digits = 0;
    while (digits < tail.size() && tail[digits] >= '0' && tail[digits] <= '9') ++digits;
    if (digits == 0 || tail.substr(digits).rfind(" round", 0) != 0) return text;
    if (tail.find('\n') != std::string_view::npos || tail.find(')') != tail.size() - 1) return text;
    text.resize(at);
    return text;
}

// How a user-role message's text reads in the document.
enum class UserText { kAsWritten, kNotice, kTask };

UserText UserTextOf(const v1::StoredMessage& stored) {
    const auto& message = stored.message();
    if (message.role() == v1::ROLE_ASSISTANT) return UserText::kAsWritten;
    if (message.content_size() > 0 && message.content(0).has_text() &&
        common::IsServerNoticeText(message.content(0).text().text())) {
        return UserText::kNotice;
    }
    return stored.sent_by_session_id().empty() ? UserText::kAsWritten : UserText::kTask;
}

std::vector<std::string> RenderBlocks(const v1::Message& message, const ExportOptions& options,
                                      const ToolIndex& tools,
                                      UserText shape) {
    const bool plain = options.plain_text;
    std::vector<std::string> parts;
    // Brief lines in a row are one part: one fenced block in markdown, so a
    // command's `*` or `_` is not read as emphasis.
    std::vector<std::string> brief;
    const auto flush_brief = [&] {
        if (brief.empty()) return;
        std::string body;
        for (const auto& line : brief) body += (body.empty() ? "" : "\n") + line;
        brief.clear();
        if (plain) {
            parts.push_back(body + "\n");
        } else {
            const std::string fence = FenceFor(body);
            parts.push_back(fence + "\n" + body + "\n" + fence + "\n");
        }
    };
    for (const auto& block : message.content()) {
        if (block.has_tool_use() || block.has_tool_result()) {
            if (options.tools == ToolCalls::kNone) continue;
            if (options.tools == ToolCalls::kBrief) {
                if (block.has_tool_use()) {
                    const auto& use = block.tool_use();
                    const auto result = tools.results.find(use.id());
                    brief.push_back(BriefLine(
                        use.name(), &use,
                        result == tools.results.end() ? nullptr : result->second));
                    continue;
                }
                const auto& id = block.tool_result().tool_use_id();
                const auto use = tools.uses.find(id);
                const bool subagent_report =
                    use != tools.uses.end() && use->second->name() == kSpawnSubagentToolName;
                if (!subagent_report) {
                    if (!tools.shown.contains(id)) {
                        // Its call is not in the document: the line stands here.
                        brief.push_back(
                            use == tools.uses.end()
                                ? BriefLine(OrphanResultName(block.tool_result()), nullptr,
                                            &block.tool_result())
                                : BriefLine(use->second->name(), use->second,
                                            &block.tool_result()));
                    }
                    continue;
                }
                // A subagent's report: falls through, rendered whole below.
            }
        }
        std::string part;
        if (block.has_text()) {
            const std::string& source = block.text().text();
            const std::string text = TrimTrailingNewlines(
                shape == UserText::kNotice ? NoticeBody(source)
                : shape == UserText::kTask ? WithoutBudgetLine(source)
                                           : source);
            if (!text.empty()) part = text + "\n";
        } else if (block.has_thinking()) {
            if (!options.thinking) continue;
            const auto& thinking = block.thinking();
            const std::string text = thinking.text().empty() && thinking.redacted()
                                         ? std::string("(redacted)")
                                         : TrimTrailingNewlines(thinking.text());
            if (text.empty()) continue;
            part = plain ? "[thinking]\n" + Indent(text, "    ")
                         : "> **Thinking**\n>\n" + Indent(text, "> ");
        } else if (block.has_tool_use()) {
            const auto& use = block.tool_use();
            const std::string input = proto::StructToJson(use.input()).dump(2);
            part = Verbatim("Tool call: " + use.name(), input, "json", plain);
        } else if (block.has_tool_result()) {
            const auto& result = block.tool_result();
            const std::string label = result.is_error() ? "Tool result (error)" : "Tool result";
            part = Verbatim(label, ToolResultText(result), "", plain);
        }
        if (part.empty()) continue;
        // Only what is shown ends a run of brief lines: a filtered-out
        // thinking block between two calls does not split their block.
        flush_brief();
        parts.push_back(std::move(part));
    }
    flush_brief();
    return parts;
}

// A user-role row that only carries tool results is the tools speaking, not
// the user.
bool OnlyToolResults(const v1::Message& message) {
    if (message.content().empty()) return false;
    return std::all_of(message.content().begin(), message.content().end(),
                       [](const v1::ContentBlock& block) { return block.has_tool_result(); });
}

std::string Heading(const v1::StoredMessage& stored, bool signal, bool plain) {
    const auto& message = stored.message();
    // Text the server wrote into the user role (a task's result, a budget
    // notice) is the harness's, as the chat shows it -- not the person's;
    // and another session's model sent a task, named by its session.
    const UserText shape = UserTextOf(stored);
    std::string heading =
        message.role() == v1::ROLE_ASSISTANT ? "Assistant"
        : OnlyToolResults(message)          ? "Tool"
        : shape == UserText::kNotice        ? "System"
        : signal                            ? "Signal"
        : shape == UserText::kTask
            ? "Task from " + client::StripControlChars(
                                 stored.sent_by_session_id().substr(0, kSenderIdChars))
            : "User";
    if (const std::string when = Stamp(stored.created_at_unix_ms()); !when.empty()) {
        heading += " · " + when;
    }
    if (!stored.agent_preset().empty()) heading += " · " + stored.agent_preset();
    if (!stored.model().empty()) heading += " · " + stored.model();
    return plain ? "=== " + heading + " ===\n" : "## " + heading + "\n";
}

// The chat row's wording (client::CompactionTokenFigures): the same figures,
// marked as estimates the same way, wherever a compaction is shown.
std::string CompactionFigures(const v1::CompactionEvent& compaction) {
    return client::CompactionTokenFigures(compaction.tokens_before(), compaction.tokens_after(),
                                          compaction.reported_tokens_before());
}

// The first seq the export includes: everything after the compaction's
// boundary, or every message.
std::int64_t FirstSeq(const Transcript& transcript, const ExportOptions& options) {
    if (!options.compaction || *options.compaction >= transcript.compactions.size()) {
        return std::numeric_limits<std::int64_t>::min();
    }
    return transcript.compactions[*options.compaction].boundary_seq() + 1;
}

}  // namespace

std::vector<StartPoint> BuildStartPoints(const Transcript& transcript) {
    std::vector<StartPoint> points;
    std::string start = "from start";
    if (const std::string first = FirstUserText(transcript); !first.empty()) {
        start += "  ·  " + first;
    }
    points.push_back({std::nullopt, std::move(start)});
    for (std::size_t i = 0; i < transcript.compactions.size(); ++i) {
        const auto& compaction = transcript.compactions[i];
        if (compaction.skipped()) continue;
        std::string label = "compaction";
        if (const std::string when = Stamp(compaction.created_at_unix_ms()); !when.empty()) {
            label += " " + when;
        }
        label += "  ·  " + (compaction.trigger().empty() ? std::string("auto") : compaction.trigger());
        label += "  ·  " + std::to_string(compaction.folded_messages()) + " folded";
        if (const std::string figures = CompactionFigures(compaction); !figures.empty()) {
            label += "  ·  " + figures;
        }
        if (const std::string preview = Preview(compaction.summary()); !preview.empty()) {
            label += "  ·  " + preview;
        }
        points.push_back({i, std::move(label)});
    }
    return points;
}

Rendered Render(const Transcript& transcript, const ExportOptions& options) {
    const bool plain = options.plain_text;
    std::size_t messages = 0;
    std::string out = plain ? "Session " + options.session_id
                            : "# Session " + options.session_id;
    if (transcript.earlier_omitted) {
        out += " (the last " + std::to_string(transcript.messages.size()) +
               " messages; earlier ones not read)";
    }
    out += "\n";

    const std::int64_t first_seq = FirstSeq(transcript, options);
    const ToolIndex tools =
        options.tools == ToolCalls::kBrief ? IndexTools(transcript, first_seq) : ToolIndex{};
    if (options.compaction && *options.compaction < transcript.compactions.size()) {
        const auto& compaction = transcript.compactions[*options.compaction];
        std::string heading = "Summary (compacted";
        if (const std::string when = Stamp(compaction.created_at_unix_ms()); !when.empty()) {
            heading += " " + when;
        }
        heading += ", " + std::to_string(compaction.folded_messages()) + " messages";
        if (const std::string figures = CompactionFigures(compaction); !figures.empty()) {
            heading += ", " + figures;
        }
        heading += ")";
        out += "\n" + (plain ? "=== " + heading + " ===\n" : "## " + heading + "\n");
        out += "\n" + TrimTrailingNewlines(compaction.summary()) + "\n";
    }

    for (const auto& stored : transcript.messages) {
        if (stored.seq() < first_seq) continue;
        const auto signal = SignalOf(stored.message());
        const auto parts = signal ? std::vector<std::string>{SignalPart(*signal, plain)}
                                  : RenderBlocks(stored.message(), options, tools,
                                                 UserTextOf(stored));
        if (parts.empty()) continue;
        out += "\n" + Heading(stored, signal.has_value(), plain);
        for (const auto& part : parts) out += "\n" + part;
        ++messages;
    }
    return {std::move(out), messages};
}

std::filesystem::path DefaultPath(const std::filesystem::path& dir, const std::string& session_id,
                                  std::int64_t now_unix_ms) {
    return dir / (std::string(kFileNamePrefix) + session_id + "-" +
                  FormatLocal(now_unix_ms, "%Y%m%d-%H%M%S") + ".md");
}

bool IsPlainText(const std::filesystem::path& path) {
    std::string extension = path.extension().string();
    std::transform(extension.begin(), extension.end(), extension.begin(),
                   [](unsigned char c) { return static_cast<char>(std::tolower(c)); });
    return extension == ".txt";
}

}  // namespace minimal::session_export
