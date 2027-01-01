#include "minimal/client/sdk/chat_model.hpp"

#include <chrono>
#include <cmath>
#include <cstddef>
#include <cstdio>
#include <ctime>
#include <limits>
#include <optional>
#include <unordered_map>
#include <unordered_set>
#include <string>
#include <string_view>
#include <utility>

#include "minimal/client/sdk/utf8.hpp"
#include "minimal/client/session_components.hpp"
#include "minimal/common/logger.hpp"
#include "minimal/common/clock.hpp"
#include "minimal/proto/struct_json.hpp"
#include "minimal/client/ui_policy.hpp"
#include "minimal/client/sdk/policy.hpp"
#include "minimal/common/count_format.hpp"
#include "minimal/common/notice_tags.hpp"
#include "minimal/common/signal_frame.hpp"
#include "minimal/v1/session_service.pb.h"

namespace minimal::client {

std::string FormatClockTime(int64_t unix_ms) {
    if (unix_ms <= 0) return "";
    const std::time_t seconds = common::UnixMillisToTimeT(unix_ms);
    std::tm local{};
    // Out of the platform's range: no time, not a made-up midnight.
#if defined(_WIN32)
    if (localtime_s(&local, &seconds) != 0) return "";
#else
    if (localtime_r(&seconds, &local) == nullptr) return "";
#endif
    char buf[sizeof("HH:MM:SS")];
    const int written = std::snprintf(buf, sizeof(buf), "%02d:%02d:%02d", local.tm_hour,
                                      local.tm_min, local.tm_sec);
    if (written <= 0) return "";
    return std::string(buf);
}

namespace {

// Appended to a truncated summary, inside its cap.
constexpr std::string_view kEllipsis = "…";

// The result's display payload, or null: absent, malformed and non-object
// payloads all degrade to the text row -- never to a lost row.
nlohmann::json DisplayOf(const v1::ToolResultBlock& block) {
    if (!block.has_display_json()) return nullptr;
    auto display = nlohmann::json::parse(block.display_json(), nullptr, /*allow_exceptions=*/false);
    if (display.is_object()) return display;
    // debug, not warn: the rows are rebuilt on every transcript change, so a
    // persisted bad payload would warn again each time.
    common::DefaultLogger().debug("tool result {}: ignoring malformed display_json",
                                  block.tool_use_id());
    return nullptr;
}

std::string JoinResultText(const v1::ToolResultBlock& block) {
    std::string joined;
    for (const auto& piece : block.content()) {
        if (piece.has_text()) {
            if (!joined.empty()) joined += "\n";
            joined += piece.text().text();
        }
    }
    return joined;
}


// A notice the server wrote into the user role (a background task's or a
// subagent's <task-result>, a <final-round> or <turn-end> notice): its body,
// without the tag lines that frame it for the model.
std::string ServerNoticeBody(std::string_view text) {
    const auto open_end = text.find('>');
    if (open_end == std::string_view::npos) return std::string(text);
    std::string_view body = text.substr(open_end + 1);
    if (const auto close = body.rfind("</"); close != std::string_view::npos) {
        body = body.substr(0, close);
    }
    while (!body.empty() && (body.front() == '\n' || body.front() == '\r')) body.remove_prefix(1);
    while (!body.empty() && (body.back() == '\n' || body.back() == '\r')) body.remove_suffix(1);
    return std::string(body);
}

}  // namespace

std::string SignalTitle(const common::SignalFrame& frame) {
    return frame.signal.empty() ? frame.source : frame.source + " · " + frame.signal;
}

std::string SignalDetails(const common::SignalFrame& frame) {
    std::string line;
    for (const auto& [key, value] : frame.attributes) {
        if (!line.empty()) line += " · ";
        line += key + " " + value;
    }
    return line;
}

std::string SignalHeadline(const common::SignalFrame& frame) {
    const std::string details = SignalDetails(frame);
    return details.empty() ? SignalTitle(frame) : SignalTitle(frame) + " · " + details;
}

// A bounded one-line summary of what the tool was asked to do, for the row
// header: the model's input IS the orientation ("which file", "which
// command"), and a bare "tool bash" line with nothing under it reads as
// noise. Compact JSON, truncated -- the authoritative record is persisted.
std::string InputSummary(const nlohmann::json& input) {
    if (input.is_null() || input.empty()) return "";
    try {
        std::string summary = input.dump();
        if (summary.size() > kToolInputSummaryBytes) {
            summary = common::TruncateUtf8Bytes(summary, kToolInputSummaryBytes - kEllipsis.size());
            summary += kEllipsis;
        }
        return summary;
    } catch (const std::exception&) {
        return "";   // a non-serializable input degrades to no summary
    }
}

std::string FirstLineSummary(std::string_view text) {
    // One pass, no per-line storage: a long script or log is summarized by
    // its first non-blank line and a count of the lines through its last.
    const auto blank = [](std::string_view line) {
        return line.find_first_not_of(" \t") == std::string_view::npos;
    };
    std::optional<std::string_view> first;
    std::size_t more = 0;      // lines after `first`, through the last non-blank one
    std::size_t pending = 0;   // lines after `first` since the last non-blank one
    for (std::size_t start = 0; start <= text.size();) {
        auto end = text.find('\n', start);
        if (end == std::string_view::npos) end = text.size();
        auto line = text.substr(start, end - start);
        if (!line.empty() && line.back() == '\r') line.remove_suffix(1);
        if (!first) {
            if (!blank(line)) first = line;
        } else {
            ++pending;
            if (!blank(line)) {
                more += pending;
                pending = 0;
            }
        }
        start = end + 1;
    }
    if (!first) return {};
    std::string summary(*first);
    if (more > 0) {
        summary += " … +" + std::to_string(more) + (more == 1 ? " line" : " lines");
    }
    return summary;
}

// The single-line form of the above, for a caller (the LIVE tool row) that
// has no room for the persisted view's per-kind styling and just wants the
// best available one-liner.
std::string OneLineSummary(std::string summary) {
    if (summary.find('\n') != std::string::npos) summary = FirstLineSummary(summary);
    if (summary.size() > kLiveToolSummaryBytes) {
        summary = common::TruncateUtf8Bytes(summary, kLiveToolSummaryBytes - kEllipsis.size());
        summary += kEllipsis;
    }
    return summary;
}

std::string SummarizeToolInput(const nlohmann::json& input) {
    return OneLineSummary(InputSummary(input));
}

std::string ToolRowSummary(const ChatRow& row) {
    return row.tool_summary.empty() ? SummarizeToolInput(row.tool_input)
                                    : OneLineSummary(row.tool_summary);
}

RowWindowSelection SelectRowWindow(const std::vector<RowSpan>& spans,
                                   int visible_top, int visible_bottom,
                                   int margin_lines,
                                   const std::vector<std::size_t>& force_include) {
    RowWindowSelection selection;
    const long n = static_cast<long>(spans.size());
    if (n == 0) return selection;

    // The intersection test is a linear scan: spans are ascending and the
    // common case is a handful of rows in the margin-widened range, but even
    // the degenerate full pass is O(rows) integer compares -- noise next to
    // the tree walk this seam exists to bound.
    long first = -1;
    long last = -1;
    const int top = std::min(visible_top, visible_bottom) - std::max(0, margin_lines);
    const int bottom = std::max(visible_top, visible_bottom) + std::max(0, margin_lines);
    for (long i = 0; i < n; ++i) {
        if (!spans[i].known()) continue;   // caller full-assembles instead
        if (spans[i].y_max < top || spans[i].y_min > bottom) continue;
        if (first < 0) first = i;
        last = i;
    }
    for (const std::size_t included : force_include) {
        if (static_cast<long>(included) >= n) continue;
        if (!spans[included].known()) continue;   // never laid out: no geometry to extend by
        if (first < 0 || static_cast<long>(included) < first) first = static_cast<long>(included);
        if (static_cast<long>(included) > last) last = static_cast<long>(included);
    }
    if (first < 0) {
        // Nothing intersects (a viewport entirely inside a spacer gap) and
        // nothing is force-included: render the newest row rather than an
        // empty viewport.
        first = n - 1;
        last = n - 1;
    }
    selection.first = static_cast<std::size_t>(first);
    selection.last = static_cast<std::size_t>(last);
    selection.rows_elided_above = first > 0;
    selection.rows_elided_below = last + 1 < n;
    // The elided fillers reproduce the full tree's geometry. Above: the
    // content top through the window's first row (the spans are anchored to
    // the content top, so spans[first].y_min IS that distance). Below: from
    // the window's last row's span end through the LAST row's span end PLUS
    // its trailing spacer -- when rows are elided below, the window's last
    // row skips its own trailing spacer (the filler covers it) and the
    // elided tail's spacer is part of the elided space. When nothing is
    // elided below, the last window row renders its spacer for real (the
    // full path's invariant) and the filler is zero. The live block and
    // pending echoes below that render for real and are not part of the
    // filler.
    selection.above_lines = std::max(0, spans[first].y_min);
    selection.below_lines = 0;
    if (selection.rows_elided_below) {
        selection.below_lines =
            std::max(0, spans.back().y_max + 1 - spans[last].y_max);
    }
    return selection;
}

std::string_view ToString(ChatRowKind kind) {
    switch (kind) {
        case ChatRowKind::UserText: return "user_text";
        case ChatRowKind::UserAttachment: return "user_attachment";
        case ChatRowKind::AgentMarkdown: return "agent_markdown";
        case ChatRowKind::Thinking: return "thinking";
        case ChatRowKind::ToolActivity: return "tool_activity";
        case ChatRowKind::System: return "system";
        case ChatRowKind::Switch: return "switch";
        case ChatRowKind::Compaction: return "compaction";
        case ChatRowKind::Signal: return "signal";
    }
    return "unknown";
}

std::string AssistantLabel(const std::string& agent, const std::string& model) {
    // "openrouter/anthropic/claude-opus-5" -> "claude-opus-5": the full ref is
    // the switch divider's job; a label only needs to be recognizable.
    const auto slash = model.find_last_of('/');
    const std::string short_model = slash == std::string::npos ? model : model.substr(slash + 1);
    if (!agent.empty() && !short_model.empty()) return agent + " (" + short_model + ")";
    if (!agent.empty()) return agent;
    if (!short_model.empty()) return short_model;
    return "assistant";
}

std::string CompactionTokenFigures(int64_t estimated_before, int64_t estimated_after,
                                   int64_t reported_before) {
    // 0 is a figure the server could not count (no token counter): a fold
    // with either side unknown gives no sizes rather than a "~0".
    if (estimated_before <= 0 || estimated_after <= 0) return {};
    const auto tokens = [](int64_t n) { return common::CompactCount(n); };
    // "~" alone was easy to read past: the bar beside it shows the backend's
    // count, and the two disagree by the estimate's error. Saying so, and
    // giving the before-figure in the bar's own basis, lets them line up.
    std::string out = "~" + tokens(estimated_before) + " -> ~" + tokens(estimated_after) +
                      " tokens (estimated";
    if (reported_before > 0) out += "; last reported " + tokens(reported_before);
    return out + ")";
}

std::string CompactionHeadline(const ChatRow& row) {
    std::string out = row.compaction_skipped ? "compaction skipped" : "context compacted";
    if (!row.compaction_trigger.empty()) out += " (" + row.compaction_trigger + ")";
    if (row.compaction_skipped) return out;
    if (row.compaction_folded_messages > 0) {
        out += ": " + std::to_string(row.compaction_folded_messages) +
               (row.compaction_folded_messages == 1 ? " message" : " messages") + " summarized";
    }
    if (const std::string figures =
            CompactionTokenFigures(row.compaction_tokens_before, row.compaction_tokens_after,
                                   row.compaction_reported_tokens_before);
        !figures.empty()) {
        out += row.compaction_folded_messages > 0 ? ", " : ": ";
        out += figures;
    }
    return out;
}

std::vector<ChatRow> ChatRowsFromMessages(const std::vector<v1::StoredMessage>& descending,
                                          const std::vector<v1::CompactionEvent>* compactions) {
    // Walk ascending (reverse of the input), remembering tool names and inputs
    // by id so a result row can carry the name of -- and the input JSON behind
    // -- the call that produced it. unordered_map, not a linear scan: a
    // scrollback window can hold thousands of messages (2000 by default), and
    // this runs on every transcript_version bump. Duplicate ids: LAST wins (insert_or_assign) --
    // OpenAI-shaped tool-call fragments are index/id-keyed and the LATER
    // chunks complete the arguments JSON, so the final state is the
    // authoritative one. (An older comment claimed first-wins here; that
    // contradicted the code below and misread the delta semantics.)
    std::vector<ChatRow> rows;
    struct ToolCall {
        std::string name;
        nlohmann::json input = nlohmann::json::object();
    };
    std::unordered_map<std::string, ToolCall> tool_calls;  // id -> call
    const auto tool_call_of = [&](const std::string& id) -> const ToolCall* {
        const auto it = tool_calls.find(id);
        return it != tool_calls.end() ? &it->second : nullptr;
    };

    // Pre-pass over the page for RESULT ids: an assistant tool_use block
    // whose result also sits in this page must not render its own row --
    // that was the "tool bash" with nothing under it, once per call, and
    // the visible reason a transcript read as noise. The result row is the
    // authoritative rendering (it has the output); the tool_use row only
    // matters when the result is NOT here yet (an in-flight call, or a
    // result evicted with an older page -- the window boundary can cut
    // between them), where a pending marker is exactly the right thing.
    std::unordered_set<std::string> result_ids;
    for (const auto& stored : descending) {
        for (const auto& block : stored.message().content()) {
            if (block.has_tool_result()) result_ids.insert(block.tool_result().tool_use_id());
        }
    }

    // The attribution of the last assistant message that HAD one. Unknown
    // (pre-attribution) messages neither set it nor draw a divider: "unknown
    // -> build" is not a switch, it is the history getting a label.
    std::optional<std::pair<std::string, std::string>> last_speaker;

    for (auto it = descending.rbegin(); it != descending.rend(); ++it) {
        const auto& message = it->message();
        const int64_t message_seq = it->seq();
        const std::size_t first_row_of_message = rows.size();

        // A divider BEFORE the first assistant message whose agent or model
        // differs from the previous one's -- /agent, /model and a per-turn
        // override all show up here, where the change actually took effect.
        // Pushed ahead of the message's own rows so the stamp below gives it
        // this message's seq (and the new attribution).
        if (message.role() == v1::ROLE_ASSISTANT &&
            (!it->agent_preset().empty() || !it->model().empty())) {
            std::pair<std::string, std::string> speaker{it->agent_preset(), it->model()};
            if (last_speaker.has_value() && *last_speaker != speaker) {
                ChatRow divider{.slot = kSwitchSlot, .kind = ChatRowKind::Switch};
                divider.switch_from_agent = last_speaker->first;
                divider.switch_from_model = last_speaker->second;
                rows.push_back(std::move(divider));
            }
            last_speaker = std::move(speaker);
        }

        // One message's worth of row-pushing, as an IIFE rather than inline
        // loop body: every early exit below used to be a `continue` that
        // skipped the seq-stamping loop that then sat at the bottom of the
        // outer loop, so only the plain-text-user branch (the one case with
        // no early exit) ever got its rows stamped -- every assistant,
        // tool-result and harness-injection row kept seq==-1, the "synthetic"
        // sentinel. ChatView's render cache is keyed on (seq, occurrence),
        // so those rows all collapsed into one bucket keyed by POSITION
        // instead: loading an older page shifts every position, and the
        // cache then serves a stale render under the wrong message. A `return`
        // here ends the lambda, not the outer loop, so the stamp below always
        // runs regardless of which branch produced the rows.
        [&] {
            if (message.role() == v1::ROLE_ASSISTANT) {
                for (int b = 0; b < message.content_size(); ++b) {
                    const auto& block = message.content(b);
                    if (block.has_text()) {
                        rows.push_back(ChatRow{.slot = b,
                                               .kind = ChatRowKind::AgentMarkdown,
                                               .text = block.text().text()});
                    } else if (block.has_thinking()) {
                        rows.push_back(ChatRow{.slot = b,
                                               .kind = ChatRowKind::Thinking,
                                               .text = block.thinking().text()});
                    } else if (block.has_tool_use()) {
                        // Computed ONCE, not once for the map entry and again
                        // for the row (the pre-unordered_map shape relied on
                        // vector::back() to share it; insert_or_assign here
                        // keeps that single computation without depending on
                        // "the last pushed entry" being expressible for a map).
                        nlohmann::json input = proto::StructToJson(block.tool_use().input());
                        tool_calls.insert_or_assign(
                            block.tool_use().id(),
                            ToolCall{block.tool_use().name(), input});
                        // No result row in this page for this id: skip the
                        // duplicate -- the result row renders the call WITH
                        // its output. What remains is a pending row only
                        // when the result is genuinely absent (in-flight, or
                        // the window boundary cut between the pair), and the
                        // renderer marks that with the input summary. A plain
                        // `continue` (not the IIFE's `return`): later blocks
                        // of the same message must still produce their rows.
                        if (result_ids.count(block.tool_use().id()) != 0) {
                            continue;
                        }
                        rows.push_back(ChatRow{.slot = b,
                                               .kind = ChatRowKind::ToolActivity,
                                               .tool_name = block.tool_use().name(),
                                               .tool_input = std::move(input),
                                               .tool_pending = true});
                    }
                }
                return;
            }

            // ROLE_USER. The harness invariant (openai_request.cpp): a User
            // message is ALL text blocks or ALL tool-result blocks, never
            // mixed.
            bool all_results = !message.content().empty();
            for (const auto& block : message.content()) {
                if (!block.has_tool_result()) all_results = false;
            }

            if (all_results) {
                for (int b = 0; b < message.content_size(); ++b) {
                    const auto& block = message.content(b);
                    const ToolCall* call = tool_call_of(block.tool_result().tool_use_id());
                    ChatRow row{.slot = b,
                                .kind = ChatRowKind::ToolActivity,
                                .text = JoinResultText(block.tool_result()),
                                .tool_name = call != nullptr ? call->name : std::string{},
                                .tool_input = call != nullptr ? call->input : nlohmann::json::object(),
                                .tool_display = DisplayOf(block.tool_result()),
                                .tool_summary = block.tool_result().summary(),
                                .tool_is_error = block.tool_result().is_error()};
                    rows.push_back(std::move(row));
                }
                return;
            }

            // Text the server wrote into the user role (a task's result, a
            // budget notice): a harness row, never shown as the person's.
            if (message.content_size() > 0 && message.content(0).has_text() &&
                common::IsServerNoticeText(message.content(0).text().text())) {
                rows.push_back(ChatRow{.kind = ChatRowKind::System,
                                       .text = ServerNoticeBody(message.content(0).text().text())});
                return;
            }

            // A delivered signal: one text block, the router's frame. A frame
            // that does not parse stays the text it was stored as.
            if (message.content_size() == 1 && message.content(0).has_text()) {
                if (auto frame = common::ParseSignalFrame(message.content(0).text().text())) {
                    std::string body = std::move(frame->body);
                    frame->body.clear();
                    rows.push_back(ChatRow{.kind = ChatRowKind::Signal,
                                           .text = std::move(body),
                                           .signal = std::move(*frame)});
                    return;
                }
            }

            // Text user message: block 0 is what the human typed (verbatim);
            // later text blocks are @-mention attachments (E3's expansion shape).
            for (int i = 0; i < message.content_size(); ++i) {
                const auto& block = message.content(i);
                if (!block.has_text()) continue;
                if (i == 0) {
                    rows.push_back(ChatRow{.slot = i,
                                           .kind = ChatRowKind::UserText,
                                           .text = block.text().text()});
                } else {
                    ChatRow row{.slot = i,
                                .kind = ChatRowKind::UserAttachment,
                                .text = block.text().text()};
                    // The E3 frame: <file path="..."> / <file-tree path="...">.
                    const std::string& framed = block.text().text();
                    const auto open = framed.find("<file");
                    constexpr std::string_view kPathKey = "path=\"";
                    const auto path_key = framed.find(kPathKey, open);
                    if (path_key != std::string::npos) {
                        const auto value = path_key + kPathKey.size();
                        const auto end = framed.find('"', value);
                        if (end != std::string::npos) {
                            row.attachment_path = framed.substr(value, end - value);
                        }
                    }
                    rows.push_back(std::move(row));
                }
            }
        }();

        // Stamp every row this message produced with its transcript seq --
        // the chat view's per-row render cache is keyed by it (track R3) --
        // and the message's wall-clock timestamp, for the chat view's
        // per-row clock display (never a MessageRenderer concern, see
        // ChatRow::created_at_unix_ms). Runs unconditionally now: every
        // branch above returns out of the IIFE rather than `continue`-ing
        // past this.
        for (auto r = rows.begin() + static_cast<std::ptrdiff_t>(first_row_of_message);
             r != rows.end(); ++r) {
            r->seq = message_seq;
            r->created_at_unix_ms = it->created_at_unix_ms();
            if (message.role() == v1::ROLE_ASSISTANT) {
                r->agent = it->agent_preset();
                r->model = it->model();
            }
            if (r->kind == ChatRowKind::UserText) r->sent_by = it->sent_by_session_id();
        }

        // The compactions that ran right after this message. Appended LAST
        // within the seq, so they take the highest occurrence indexes and a
        // live compaction arriving later never shifts the render-cache keys
        // of rows already drawn.
        if (compactions != nullptr) {
            int k = 0;   // compactions are ascending by at_seq, arrival-stable
            for (const auto& evt : *compactions) {
                if (evt.at_seq() != message_seq) continue;
                ChatRow row{.seq = message_seq,
                            .slot = kCompactionSlotBase + k++,
                            .kind = ChatRowKind::Compaction,
                            .text = evt.summary()};
                row.created_at_unix_ms = evt.created_at_unix_ms();
                row.compaction_folded_messages = evt.folded_messages();
                row.compaction_tokens_before = evt.tokens_before();
                row.compaction_tokens_after = evt.tokens_after();
                row.compaction_reported_tokens_before = evt.reported_tokens_before();
                row.compaction_trigger = evt.trigger();
                row.compaction_warning = evt.warning();
                row.compaction_skipped = evt.skipped();
                rows.push_back(std::move(row));
            }
        }
    }
    return rows;
}

std::vector<bool> LabelContinuations(const std::vector<ChatRow>& rows) {
    std::vector<bool> out(rows.size(), false);
    bool labeled_in_turn = false;
    for (std::size_t i = 0; i < rows.size(); ++i) {
        switch (rows[i].kind) {
            case ChatRowKind::UserText:
            case ChatRowKind::UserAttachment:
            case ChatRowKind::System:
            case ChatRowKind::Switch:
            case ChatRowKind::Compaction:
            case ChatRowKind::Signal:
                labeled_in_turn = false;
                break;
            case ChatRowKind::AgentMarkdown:
                out[i] = labeled_in_turn;
                labeled_in_turn = true;
                break;
            case ChatRowKind::Thinking:
            case ChatRowKind::ToolActivity:
                break;
        }
    }
    return out;
}

bool CollapsedByDefault(const ChatRow& row) {
    switch (row.kind) {
        case ChatRowKind::Thinking:
        case ChatRowKind::Compaction:
            return true;
        case ChatRowKind::ToolActivity:
            // A diff is the review surface for a change the model just made,
            // and its hunks are small by construction: it starts expanded.
            if (row.tool_display.is_object()) {
                const auto kind = row.tool_display.find("kind");
                if (kind != row.tool_display.end() && *kind == "diff") return false;
            }
            return true;
        case ChatRowKind::UserAttachment:
            return row.text.size() > kAttachmentCollapseThresholdBytes;
        case ChatRowKind::UserText:
        case ChatRowKind::AgentMarkdown:
        case ChatRowKind::System:
        case ChatRowKind::Switch:
        case ChatRowKind::Signal:   // its body is why it is there
            return false;
    }
    return false;
}

CommandNotice NoticeFromCommandResult(const v1::CommandResult& result) {
    CommandNotice notice;
    notice.message = result.message();
    notice.is_error = result.status() == v1::COMMAND_STATUS_ERROR;
    // A failed command stays readable until closed; a CANCELLED one (the
    // user's own decline or interrupt) is neither an error nor persistent.
    notice.persistent = notice.is_error;
    notice.display = result.display();
    notice.view_hint = result.view_hint();
    return notice;
}

std::optional<int64_t> NextScrollbackCursor(int64_t last_loaded_seq, bool has_earlier) {
    if (last_loaded_seq < 0) return std::nullopt;  // nothing loaded: newest page
    if (!has_earlier) return std::nullopt;         // history exhausted
    return last_loaded_seq;
}

}  // namespace minimal::client
