#include "structured_compaction.hpp"

#include <algorithm>
#include <array>
#include <string>
#include <string_view>

#include "minimal/agent/compaction_boundary.hpp"
#include "minimal/agent/compaction_strategy.hpp"
#include "minimal/common/logger.hpp"
#include "minimal/common/read_file.hpp"
#include "minimal/config/frontmatter.hpp"
#include "minimal/llm/chat.hpp"

namespace minimal::compaction_structured {

using agent::BuildSummarizerRequest;
using agent::IsBlank;
using agent::ProposeSummarizeCut;
using agent::compact_messages;
using agent::estimate_tokens;
using agent::kSummaryFraming;
namespace {

// The tool call whose input carries the structured summary. Declared on EVERY
// main-loop request (see MakeRecordSummaryToolDefinition) so the summarizer
// request -- the session's own prefix plus one instruction -- keeps the tools
// array byte-identical and reads the history from the prompt cache. Because it
// rides every request, the definition is kept to names and types: the
// guidance for each field lives in prompts/compression-structured.md, which
// is only sent in the compaction-time instruction.
constexpr std::string_view kRecordSummaryDescription =
    "Record the context summary. Only call this when the harness asks for one.";

// One source of truth for the wire property order and the render order; the
// parser walks the declared fields of StructuredSummary directly, so this is
// documentation, not a lookup table.
constexpr std::array<std::string_view, 8> kFields = {
    "current_task", "user_instructions", "done",    "next_steps",
    "topics",       "important",         "lessons", "future_tasks"};

nlohmann::json StringField() { return nlohmann::json{{"type", "string"}}; }

nlohmann::json StringArray() {
    return nlohmann::json{{"type", "array"}, {"items", StringField()}};
}

// Built once. Strict-mode shape (the definition is sent with strict: true):
// every property required, additionalProperties false at every level, no
// minItems. "Nothing to say" is an empty array or string, which the parse
// treats as "section absent". Backends that do not enforce strict still get
// the schema as a hint, and the parse degrades rather than refusing.
const nlohmann::json& RecordSummarySchema() {
    static const nlohmann::json schema{
        {"type", "object"},
        {"required",
         nlohmann::json::array({"current_task", "user_instructions", "done", "next_steps",
                                "topics", "important", "lessons", "future_tasks"})},
        {"additionalProperties", false},
        {"properties",
         nlohmann::json{
             {"current_task", StringField()},
             {"user_instructions", StringArray()},
             {"done", StringArray()},
             {"next_steps", StringArray()},
             {"topics", StringArray()},
             {"important",
              nlohmann::json{
                  {"type", "array"},
                  {"items",
                   nlohmann::json{
                       {"type", "object"},
                       {"required", nlohmann::json::array({"name", "why", "how"})},
                       {"additionalProperties", false},
                       {"properties", nlohmann::json{{"name", StringField()},
                                                     {"why", StringField()},
                                                     {"how", StringField()}}}}}}},
             {"lessons", StringArray()},
             {"future_tasks", StringArray()}}}};
    return schema;
}

std::string SectionHeader(std::string_view title) {
    return "## " + std::string(title) + "\n";
}

void RenderStringList(std::string& out, std::string_view title,
                      const std::vector<std::string>& items) {
    if (items.empty()) return;
    out += SectionHeader(title);
    for (const auto& item : items) out += "- " + item + "\n";
}

std::string OrMarker(const std::string& value) {
    // The degrade path: six good fields must not die because the one required
    // field was omitted, but "nothing" must not render as silence either --
    // the continuing model needs to see that the keystone is missing.
    return value.empty() ? "(current task: not reported)" : value;
}

}  // namespace

std::string RenderStructuredSummary(const StructuredSummary& summary) {
    // Same framing the free-text head uses: one fixed line, then the content.
    // A summary with EVERY field empty still renders the framing and the
    // current-task marker -- the parse layer refuses all-empty before this is
    // called (see compact_messages_structured), so this is defense, not the
    // contract.
    std::string out(kSummaryFraming);
    out += SectionHeader("Current task");
    out += OrMarker(summary.current_task) + "\n";
    RenderStringList(out, "User instructions", summary.user_instructions);
    RenderStringList(out, "Done", summary.done);
    RenderStringList(out, "Next steps", summary.next_steps);
    RenderStringList(out, "Topics", summary.topics);
    if (!summary.important.empty()) {
        out += SectionHeader("Important");
        for (const auto& item : summary.important) {
            out += "- " + item.name + " -- " + item.why;
            if (!item.how.empty()) out += " (how: " + item.how + ")";
            out += "\n";
        }
    }
    RenderStringList(out, "Lessons", summary.lessons);
    RenderStringList(out, "Future tasks", summary.future_tasks);
    return out;
}

namespace {

// Parse one string field (the required keystone). Absent or non-string
// degrades to empty -- the renderer substitutes the not-reported marker; this
// is the one field whose absence must not nuke the other six.
std::string ParseStringField(const nlohmann::json& input, std::string_view field,
                             const common::Logger& logger, std::string_view where) {
    const auto it = input.find(field);
    if (it == input.end() || it->is_null()) {
        // Degraded, not fatal -- but said, as the policy says.
        logger.warn("{}summary field '{}' is missing; rendered as not reported", where, field);
        return {};
    }
    if (!it->is_string()) {
        logger.warn("{}summary field '{}' is not a string; ignored", where, field);
        return {};
    }
    // Blank is empty: whitespace alone would defeat the all-empty refusal and
    // render as a task.
    if (IsBlank(it->get_ref<const std::string&>())) {
        logger.warn("{}summary field '{}' is empty; rendered as not reported", where, field);
        return {};
    }
    return it->get<std::string>();
}

// Parse one string-array field. Non-string items are SKIPPED with a warn, not
// fatal: the summarizer model produced this, not a client, and one bad item
// must not discard the good ones. The logger is the session's (see
// CompactionRequest::logger), so the warn lands beside the compaction's own
// diagnostics.
std::vector<std::string> ParseStringArray(const nlohmann::json& input, std::string_view field,
                                          const common::Logger& logger, std::string_view where) {
    std::vector<std::string> out;
    const auto it = input.find(field);
    if (it == input.end() || it->is_null()) return out;
    if (!it->is_array()) {
        logger.warn("{}summary field '{}' is not an array; ignored", where, field);
        return out;
    }
    out.reserve(it->size());
    for (const auto& item : *it) {
        if (item.is_string()) {
            // A blank item is no entry: kept, it would render as an empty
            // bullet and count against the all-empty refusal.
            if (!IsBlank(item.get_ref<const std::string&>())) out.push_back(item.get<std::string>());
        } else {
            logger.warn("{}summary field '{}' has a non-string item; skipped", where, field);
        }
    }
    return out;
}

std::vector<ImportantItem> ParseImportant(const nlohmann::json& input,
                                          const common::Logger& logger,
                                          std::string_view where) {    std::vector<ImportantItem> out;
    const auto it = input.find("important");
    if (it == input.end() || it->is_null()) return out;
    if (!it->is_array()) {
        logger.warn("{}summary field 'important' is not an array; ignored", where);
        return out;
    }
    out.reserve(it->size());
    for (const auto& item : *it) {
        if (!item.is_object()) {
            logger.warn("{}summary field 'important' has a non-object item; skipped", where);
            continue;
        }
        const auto name = item.find("name");
        const auto why = item.find("why");
        // `name` is the field's whole point: an entry without one is unusable,
        // and warning+skip beats rendering "- (no name) -- why".
        if (name == item.end() || !name->is_string() || IsBlank(name->get<std::string>()) ||
            why == item.end() || !why->is_string() || IsBlank(why->get<std::string>())) {
            logger.warn("{}summary field 'important' has an entry without a string name or "
                        "why; skipped",
                        where);
            continue;
        }
        ImportantItem parsed;
        parsed.name = name->get<std::string>();
        parsed.why = why->get<std::string>();
        const auto how = item.find("how");
        if (how != item.end() && how->is_string()) {
            // Blank is absent: no empty "(how: )" suffix.
            if (!IsBlank(how->get_ref<const std::string&>())) {
                parsed.how = how->get<std::string>();
            }
        } else if (how != item.end() && !how->is_null()) {
            logger.warn("{}summary field 'important' has a non-string how; ignored", where);
        }
        out.push_back(std::move(parsed));
    }
    return out;
}

// Duplicate names kept, not dropped -- the list shape makes them visible (a
// dynamic-key JSON object would have silently collapsed them at parse), and
// two entries sharing a name may still carry different whys worth keeping.
void WarnOnDuplicateNames(const StructuredSummary& summary, const common::Logger& logger,
                          std::string_view where) {
    auto check = [&logger, where](const std::vector<std::string>& items, std::string_view field) {
        auto copy = items;
        std::sort(copy.begin(), copy.end());
        const bool dupes = std::adjacent_find(copy.begin(), copy.end()) != copy.end();
        if (dupes) {
            logger.warn("{}summary field '{}' contains duplicate entries; kept verbatim", where,
                        field);
        }
    };
    check(summary.topics, "topics");
    if (summary.important.size() > 1) {
        std::vector<std::string> names;
        names.reserve(summary.important.size());
        for (const auto& item : summary.important) names.push_back(item.name);
        check(names, "important");
    }
}

std::string_view ToolUseName(const llm::ContentBlock& block) {
    const auto* use = std::get_if<llm::ToolUseBlock>(&block);
    return use == nullptr ? std::string_view{} : std::string_view{use->name};
}

// The shared tail of both branches: the whole-context measurement rule
// compact_messages documents (ground truth when the backend reported one, else
// the bytes/4 estimate over the SAME span -- estimate_tokens is exposed on
// context_compactor.hpp for exactly this reuse).
std::int64_t TokensBefore(const CompactionRequest& params,
                          std::span<const llm::Message> messages_to_compact) {
    return params.last_reported_input_tokens > 0 ? params.last_reported_input_tokens
           : params.full_history                 ? estimate_tokens(*params.full_history)
                                                 : estimate_tokens(messages_to_compact);
}

}  // namespace

llm::ToolDefinition MakeRecordSummaryToolDefinition() {
    llm::ToolDefinition definition{std::string(kRecordSummaryToolName),
                                   std::string(kRecordSummaryDescription), RecordSummarySchema()};
    definition.strict = true;
    return definition;
}

std::optional<CompactionResult> compact_messages_structured(
    std::span<const llm::Message> messages_to_compact, llm::LlmProvider& provider,
    const CompactionRequest& params, const std::string& instruction) {
    // MIRRORS compact_messages line for line up to the parse: same logging
    // shape, same refusals, same request fields. The two compacters are kept
    // deliberately parallel -- a fix to one (a new refusal, a routing change)
    // that does not consider the other is a review finding, not an accident.
    const common::Logger& logger = params.logger ? *params.logger : common::DefaultLogger();
    const std::string where = params.session_label.empty()
                                  ? std::string{}
                                  : "session " + std::string(params.session_label) + ": ";

    // A missing prompts/compression-structured.md (the sanity check says so)
    // runs core's free-text summarizer; so does a blank custom prompt, which
    // it refuses. A non-blank custom prompt (preset frontmatter, /compact
    // <name>) describes its own output shape and is sent here in place of
    // the instruction, nothing added to its request.
    if (IsBlank(instruction) || (params.custom_prompt && IsBlank(params.compression_prompt))) {
        return compact_messages(messages_to_compact, provider, params);
    }
    // With the strategy on, the session's tools still offer record_summary
    // (the request stays the loop's prefix, for the cache), so a custom
    // prompt's reply may be that call: taken as the summary, not refused --
    // a refusal re-fires every turn. Text is its expected reply.
    const bool custom = params.custom_prompt;

    // THE structural difference from compact_messages: the output is a
    // record_summary call, not prose. Not FORCED -- a forced tool_choice
    // invalidates the messages cache and is a 400 on newer Claude models --
    // but strict, so when the model calls it the arguments match the schema.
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
        request.tools.push_back(MakeRecordSummaryToolDefinition());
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
        CompactionResult degraded;
        degraded.summary_message =
            llm::Message{llm::Role::User, {llm::TextBlock{std::string(kSummaryFraming) + text}}};
        degraded.context_tokens_before = TokensBefore(params, messages_to_compact);
        return degraded;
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

    StructuredSummary summary;
    summary.current_task = ParseStringField(input, "current_task", logger, where);
    summary.user_instructions = ParseStringArray(input, "user_instructions", logger, where);
    summary.done = ParseStringArray(input, "done", logger, where);
    summary.next_steps = ParseStringArray(input, "next_steps", logger, where);
    summary.topics = ParseStringArray(input, "topics", logger, where);
    summary.important = ParseImportant(input, logger, where);
    summary.lessons = ParseStringArray(input, "lessons", logger, where);
    summary.future_tasks = ParseStringArray(input, "future_tasks", logger, where);
    WarnOnDuplicateNames(summary, logger, where);

    // The all-empty case: the call carried the tool name but nothing usable.
    // A keystone-less, content-less summary is not a summary -- refuse rather
    // than fold a header skeleton in place of half the conversation.
    const bool all_empty = summary.current_task.empty() && summary.user_instructions.empty() &&
                           summary.done.empty() &&
                           summary.next_steps.empty() && summary.topics.empty() &&
                           summary.important.empty() && summary.lessons.empty() &&
                           summary.future_tasks.empty();
    // NOLINTNEXTLINE(readability-magic-numbers): StructuredSummary's field count
    static_assert(std::size(kFields) == 8,
                  "kFields must list every StructuredSummary field");
    if (all_empty) {
        logger.error("{}compaction: the summary tool call carried no usable fields; skipping",
                     where);
        return std::nullopt;
    }

    CompactionResult result;
    result.summary_message = llm::Message{llm::Role::User,
                                          {llm::TextBlock{RenderStructuredSummary(summary)}}};
    result.context_tokens_before = TokensBefore(params, messages_to_compact);
    return result;
}

CompactionStrategy MakeStructuredCompactionStrategy(
    std::shared_ptr<const common::LiveValue<std::string>> instruction) {
    CompactionStrategy strategy;
    // Without its instruction the strategy runs as free text, and never asks
    // for record_summary: advertising it on every request would only invite
    // stray calls.
    const bool structured = !IsBlank(*instruction->Get());
    // Identical to "summarize"'s cut selection: where to cut is orthogonal to
    // how to summarize, and duplicating the walk here would let the two drift.
    strategy.cut_selector = ProposeSummarizeCut;
    strategy.summarize = [instruction = std::move(instruction)](
                             std::span<const llm::Message> messages, llm::LlmProvider& provider,
                             const CompactionRequest& request) {
        // One snapshot for the whole summarization: a reload mid-way swaps
        // the next one's.
        const auto text = instruction->Get();
        return compact_messages_structured(messages, provider, request, *text);
    };
    if (!structured) return strategy;
    strategy.request_tools = {MakeRecordSummaryToolDefinition()};
    strategy.stray_call_reply =
        "record_summary is only used when the harness asks for a context summary; nothing was "
        "recorded. Continue the task.";
    return strategy;
}

agent::ReloadReport ReloadStructuredInstruction(common::LiveValue<std::string>& instruction,
                                                const std::filesystem::path& path) {
    agent::ReloadReport report;
    const auto current = instruction.Get();
    std::string next;
    try {
        next = config::parse_frontmatter_markdown(common::ReadFileOrEmpty(path)).body;
    } catch (const std::exception& e) {
        // Said either way: a file unparseable since load stays silent otherwise.
        report.problems.push_back(std::string("the structured compaction prompt could not be "
                                              "read (") +
                                  e.what() +
                                  (IsBlank(*current) ? ")" : "); the previous one stays"));
        return report;
    }
    if (next == *current || (IsBlank(next) && IsBlank(*current))) return report;
    if (IsBlank(*current)) {
        report.problems.emplace_back(
            "the structured compaction prompt was added; it is used after a restart");
        return report;
    }
    if (IsBlank(next)) {
        report.problems.emplace_back(
            "the structured compaction prompt is missing or empty; the previous one stays until "
            "a restart");
        return report;
    }
    instruction.Set(std::move(next));
    report.changed.emplace_back("structured compaction prompt re-read");
    return report;
}

std::string LoadStructuredInstruction(const std::filesystem::path& path) {
    std::string instruction;
    try {
        instruction = config::parse_frontmatter_markdown(common::ReadFileOrEmpty(path)).body;
    } catch (const std::exception& e) {
        common::DefaultLogger().warn(
            "compaction-structured: {} could not be parsed ({}) -- the structured strategy runs "
            "as free text",
            path.string(), e.what());
        return {};
    }
    if (IsBlank(instruction)) {
        common::DefaultLogger().warn(
            "compaction-structured: {} not found or empty -- the structured strategy runs as "
            "free text",
            path.string());
    }
    return instruction;
}

}  // namespace minimal::compaction_structured
