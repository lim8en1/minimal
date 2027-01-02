#include "structured_compaction.hpp"

#include <algorithm>
#include <string>
#include <string_view>

#include "minimal/agent/compaction_boundary.hpp"
#include "minimal/agent/compaction_strategy.hpp"
#include "minimal/common/logger.hpp"
#include "minimal/llm/chat.hpp"

#include "policy.hpp"

namespace minimal::compaction_structured {

using agent::BuildSummarizerRequest;
using agent::IsBlank;
using agent::ProposeSummarizeCut;
using agent::compact_messages;
using agent::kSummaryFraming;

namespace {

std::string_view ToolUseName(const llm::ContentBlock& block) {
    const auto* use = std::get_if<llm::ToolUseBlock>(&block);
    return use == nullptr ? std::string_view{} : std::string_view{use->name};
}

// The shared tail of both branches: the whole-context figure the caller
// counted, as compact_messages reports it (0: unknown).
std::int64_t TokensBefore(const CompactionRequest& params) {
    return params.context_tokens.value_or(0);
}

// The free-text head: the framing line, then `text`.
CompactionResult Framed(const std::string& text, const CompactionRequest& params) {
    CompactionResult result;
    result.summary_message =
        llm::Message{llm::Role::User, {llm::TextBlock{std::string(kSummaryFraming) + text}}};
    result.context_tokens_before = TokensBefore(params);
    return result;
}

// A summary call the schema or the template could not take, kept as what it
// says: its input as indented JSON under the framing line. Invalid UTF-8 is
// replaced, not thrown over.
CompactionResult FramedInput(const nlohmann::json& summary, const CompactionRequest& params) {
    return Framed(summary.dump(2, ' ', false, nlohmann::json::error_handler_t::replace), params);
}

// One line for the log.
std::string OneLine(std::string text) {
    std::replace(text.begin(), text.end(), '\n', ' ');
    return text;
}

}  // namespace

nlohmann::json NormalizeSummary(const nlohmann::json& input) {
    if (input.is_string()) {
        return IsBlank(input.get_ref<const std::string&>()) ? nlohmann::json("") : input;
    }
    if (input.is_array()) {
        nlohmann::json out = nlohmann::json::array();
        for (const auto& item : input) {
            nlohmann::json normalized = NormalizeSummary(item);
            const bool textual =
                normalized.is_string() || normalized.is_array() || normalized.is_object();
            if (textual && IsEmptySummary(normalized)) continue;
            out.push_back(std::move(normalized));
        }
        return out;
    }
    if (input.is_object()) {
        nlohmann::json out = nlohmann::json::object();
        for (const auto& [key, value] : input.items()) out[key] = NormalizeSummary(value);
        return out;
    }
    return input;
}

bool IsEmptySummary(const nlohmann::json& summary) {
    if (summary.is_string()) return IsBlank(summary.get_ref<const std::string&>());
    if (summary.is_array() || summary.is_object()) {
        return std::all_of(summary.begin(), summary.end(),
                           [](const nlohmann::json& value) { return IsEmptySummary(value); });
    }
    return summary.is_null();
}

std::optional<CompactionResult> compact_messages_structured(
    std::span<const llm::Message> messages_to_compact, llm::LlmProvider& provider,
    const CompactionRequest& params, const StructuredPrompt& prompt) {
    // MIRRORS compact_messages line for line up to the parse: same logging
    // shape, same refusals, same request fields. The two compacters are kept
    // deliberately parallel -- a fix to one (a new refusal, a routing change)
    // that does not consider the other is a review finding, not an accident.
    const common::Logger& logger = params.logger ? *params.logger : common::DefaultLogger();
    const std::string where = params.session_label.empty()
                                  ? std::string{}
                                  : "session " + std::string(params.session_label) + ": ";

    // A non-blank custom prompt (preset frontmatter, /compact <name>)
    // describes its own output shape and is sent here in place of the
    // instruction, nothing added to its request. So is the free-text prompt
    // when the structured prompt's body is missing or blank (the load
    // warned). A blank prompt to send goes to core's free-text summarizer,
    // which refuses it.
    const std::string& instruction = prompt.instruction;
    const bool custom = params.custom_prompt || IsBlank(instruction);
    if (custom && IsBlank(params.compression_prompt)) {
        return compact_messages(messages_to_compact, provider, params);
    }
    // The session's tools still offer record_summary (the request stays the
    // loop's prefix, for the cache), so a free-text prompt's reply may be
    // that call: taken as the summary, not refused -- a refusal re-fires
    // every turn. Text is its expected reply.

    // THE structural difference from compact_messages: the output is a
    // record_summary call, not prose. Not FORCED -- a forced tool_choice
    // invalidates the messages cache and is a 400 on newer Claude models --
    // but strict when the schema allows it, so the arguments match it.
    // The tool is never EXECUTED: the loop never sees this response, the
    // harness consumes the call's input as the summary payload.
    std::vector<llm::Message> storage;
    llm::ChatRequest request = BuildSummarizerRequest(
        messages_to_compact, params,
        custom ? std::string(params.compression_prompt) : instruction, storage);
    // The loop's own tools already carry it; a direct caller's may not.
    const bool has_tool = std::any_of(request.tools.begin(), request.tools.end(),
                                      [](const llm::ToolDefinition& def) {
                                          return def.name == kRecordSummaryToolName;
                                      });
    if (!has_tool && !custom) {
        request.tools.push_back(prompt.tool);
        std::sort(request.tools.begin(), request.tools.end(),
                  [](const llm::ToolDefinition& a, const llm::ToolDefinition& b) {
                      return a.name < b.name;
                  });
    }

    llm::ChatResponse response;
    try {
        response = provider.StreamComplete(request, [&params](const llm::StreamEvent&) {
            return !params.is_cancelled || !params.is_cancelled();
        });
    } catch (const llm::LlmError& error) {
        logger.warn("{}compaction failed (will retry next turn): {}", where, error.what());
        return std::nullopt;
    }
    // Billed now, whatever the summary turns out to be (CompactionRequest::on_usage).
    if (params.on_usage) params.on_usage(response.usage);

    if (response.stop_reason == llm::StopReason::Cancelled) return std::nullopt;

    // Before parsing: a summary that hit the output cap is cut off mid-args,
    // and the truncated JSON's failure mode is exactly the unparseable case
    // below -- refusing HERE with the real cause beats a misleading "did not
    // parse" there.
    if (response.stop_reason == llm::StopReason::MaxTokens) {
        logger.error(
            "{}compaction produced a truncated summary (hit max_tokens); skipping -- raise "
            "max_tokens for this provider or shorten the compaction prompt",
            where);
        return std::nullopt;
    }
    // A filtered or refused reply is no summary either, whatever it carries
    // (a partial record_summary call, or the refusal's text, which the
    // free-text fallback below would take as the summary): folding it in
    // loses the compacted half for good. compact_messages' rule.
    if (response.stop_reason == llm::StopReason::ContentFilter ||
        response.stop_reason == llm::StopReason::Refusal) {
        logger.error("{}compaction stopped by {}; skipping", where,
                     response.stop_reason == llm::StopReason::ContentFilter ? "a content filter"
                                                                            : "a refusal");
        return std::nullopt;
    }

    const auto call = std::find_if(response.content.begin(), response.content.end(),
                                   [](const llm::ContentBlock& block) {
                                       return ToolUseName(block) == kRecordSummaryToolName;
                                   });

    // The model answered without calling the tool (tool_choice is auto, and
    // some backends do not do tools well). If it produced text, degrade to the
    // free-text head rather than refuse: every refusal here re-fires next turn
    // while occupancy climbs toward a hard 400, and a non-conforming backend
    // would otherwise turn EVERY compaction into a failure spiral. Logged so
    // the operator can see the schema is not being honored.
    if (call == response.content.end()) {
        // Text beside another tool call is the model carrying on with its
        // task (a preamble), not a summary of it.
        const bool other_call = std::any_of(
            response.content.begin(), response.content.end(),
            [](const llm::ContentBlock& block) {
                return std::holds_alternative<llm::ToolUseBlock>(block);
            });
        if (other_call) {
            logger.error("{}compaction: the model called another tool instead of summarizing; "
                         "skipping",
                         where);
            return std::nullopt;
        }
        const std::string text = llm::TextOf(response.content);
        if (IsBlank(text)) {
            logger.error("{}compaction produced no tool call and no usable text; skipping",
                         where);
            return std::nullopt;
        }
        if (!custom) {
            logger.warn(
                "{}compaction: the model did not call {}; using the free-text summary it "
                "returned",
                where, kRecordSummaryToolName);
        }
        return Framed(text, params);
    }

    const auto& use = std::get<llm::ToolUseBlock>(*call);
    // The provider could not parse the arguments (cut off, too deep): what
    // `input` holds is a placeholder, not the model's fields.
    if (use.malformed_input) {
        logger.error("{}compaction: the summary tool call's arguments are malformed ({}); "
                     "skipping",
                     where, *use.malformed_input);
        return std::nullopt;
    }
    const auto& input = use.input;
    if (!input.is_object()) {
        logger.error("{}compaction: the summary tool call's arguments are not a JSON object; "
                     "skipping",
                     where);
        return std::nullopt;
    }

    // The all-empty case: the call carried the tool name but nothing usable.
    // A content-less summary is not a summary -- refuse rather than fold a
    // header skeleton in place of half the conversation.
    const nlohmann::json summary = NormalizeSummary(input);
    if (IsEmptySummary(summary)) {
        logger.error("{}compaction: the summary tool call carried no usable fields; skipping",
                     where);
        return std::nullopt;
    }
    // Validated as sent: strict decoding is not everywhere, and a template
    // reading a field the call left out would fail. A call off its schema is
    // still the model's summary, kept as text.
    if (const auto violations = prompt.schema->Validate(input); !violations.empty()) {
        logger.warn("{}compaction: the summary tool call does not match its schema ({}); "
                    "keeping its input as the summary text",
                    where, OneLine(common::FormatViolations(violations, kMaxLoggedViolations)));
        return FramedInput(summary, params);
    }
    std::string text;
    try {
        text = prompt.render.Render(summary);
    } catch (const common::TemplateError& error) {
        logger.warn("{}compaction: the summary template failed ({}); keeping the call's input "
                    "as the summary text",
                    where, error.what());
        return FramedInput(summary, params);
    }
    if (IsBlank(text)) {
        logger.warn("{}compaction: the summary template rendered nothing; keeping the call's "
                    "input as the summary text",
                    where);
        return FramedInput(summary, params);
    }

    CompactionResult result;
    result.summary_message = llm::Message{llm::Role::User, {llm::TextBlock{std::move(text)}}};
    result.context_tokens_before = TokensBefore(params);
    return result;
}

CompactionStrategy MakeStructuredCompactionStrategy(std::shared_ptr<PromptStore> store) {
    CompactionStrategy strategy;
    // Identical to "summarize"'s cut selection: where to cut is orthogonal to
    // how to summarize, and duplicating the walk here would let the two drift.
    strategy.cut_selector = ProposeSummarizeCut;
    strategy.summarize = [store = std::move(store)](std::span<const llm::Message> messages,
                                                    llm::LlmProvider& provider,
                                                    const CompactionRequest& request) {
        // The prompt the session declared record_summary from: frozen with
        // its preset, so a reload elsewhere cannot change the schema under a
        // session that did not reload.
        if (const StructuredPrompt* prompt = StructuredPromptOf(request.preset_state)) {
            return compact_messages_structured(messages, provider, request, *prompt);
        }
        const auto prompt = store->Get({});
        return compact_messages_structured(messages, provider, request, *prompt);
    };
    // Declared whatever the instruction holds: a blank one compacts as free
    // text (compact_messages_structured), and an instruction added or blanked
    // at /reload must not move the tools array. The off switch is selecting
    // another strategy. A preset's definition builder replaces it with the
    // preset's prompt's.
    strategy.request_tools = {MakeDefaultPrompt("")->tool};
    strategy.stray_call_reply =
        "record_summary is only used when the harness asks for a context summary; nothing was "
        "recorded. Continue the task.";
    return strategy;
}

}  // namespace minimal::compaction_structured
