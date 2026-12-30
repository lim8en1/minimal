#include "openai_request.hpp"

#include <charconv>
#include <set>
#include <stdexcept>
#include <limits>
#include <string_view>
#include <variant>

#include "minimal/llm/provider.hpp"

namespace minimal::provider_openai {

namespace {

// Structural field names: these are (re)written from ChatRequest's own members
// below, and any `parameters` key of the same name is DROPPED rather than
// emitted after them. That preserves the merge-order guarantee exactly without
// emitting duplicate JSON keys: the previous implementation built a nlohmann
// object (last write wins); a string builder that merely appended both would
// leave precedence to the receiving parser, which is not a guarantee.
// Keys a dialect consumes (Dialect::ConsumesParameter) or writes itself
// (Dialect::ExtraBodyFields) are dropped by the same rule.
const std::set<std::string_view>& StructuralKeys() {
    static const std::set<std::string_view> keys = {"model",    "messages",   "stream",
                                                    "tools",    "tool_choice", "max_tokens",
                                                    "stream_options"};
    return keys;
}

// The members an assistant message is built from: a dialect's replayed
// reasoning never names one, or the message would carry it twice.
const std::set<std::string_view>& AssistantMessageKeys() {
    static const std::set<std::string_view> keys = {"role", "content", "tool_calls", "name",
                                                    "function_call", "refusal"};
    return keys;
}

void AppendKey(std::string& out, std::string_view key) {
    out += '"';
    out += key;
    out += "\":";
}

// The replace error handler is load-bearing: dump()'s default handler throws
// type_error.316 on invalid UTF-8 -- one binary tool result bricked every
// subsequent turn (and the compaction call). Invalid sequences become U+FFFD
// instead. Every dump in this builder goes through here: parameter values,
// replayed tool arguments and tool schemas are strings from configs, plugins
// and MCP servers, and one bad byte in any of them is the same wedge.
std::string Dump(const nlohmann::json& value) {
    return value.dump(-1, ' ', false, nlohmann::json::error_handler_t::replace);
}

void AppendStringValue(std::string& out, std::string_view value) {
    // nlohmann for the escaping, not the structure: a string's serialized form
    // is O(its own length), never O(the history). Tool output reaches message
    // text unsanitized -- see Dump.
    out += Dump(nlohmann::json(value));
}

// One wire message under construction. Content is split out of the shell so
// the tail-breakpoint decision (below) can upgrade a plain string content into
// a marked content-part array WITHOUT string surgery on already-serialized
// JSON -- the wire message is only assembled at flush time.
struct WireMessage {
    std::string head;   // '{"role":...,"content":' (tool messages: + tool_call_id)
    std::string content;  // quoted-escaped string, "null", or a pre-built part array
    bool content_is_string = false;  // upgradeable to a marked part array
    std::string tail;   // tool_calls / closing brace
};

}  // namespace

// Whitespace-only text is treated as absent on the wire. The APIs trim it to
// empty and then reject the request -- Anthropic's "text content blocks must
// contain non-whitespace text", strict OpenAI-compatible backends' "Each
// message must include content or tool calls" -- and a PERSISTED row of it
// (a model turn that was just "\n", a command whose output was a bare
// newline) wedges the session: it is resent on every later request.
bool IsBlank(std::string_view text) {
    return text.find_first_not_of(" \t\r\n\f\v") == std::string_view::npos;
}

std::string JoinResultContent(const std::vector<llm::ToolResultContentBlock>& content) {
    std::string joined;
    for (const auto& block : content) {
        // ToolResultContentBlock is variant<TextBlock> only -- see message.hpp.
        joined += std::get<llm::TextBlock>(block).text;
    }
    // A tool result cannot be dropped (its tool call needs it), so a blank one
    // becomes a visible marker. The executor already does this for new
    // results; this covers rows persisted before it did.
    if (IsBlank(joined)) return "(no output)";
    return joined;
}

nlohmann::json ToOpenAiTools(const std::vector<llm::ToolDefinition>& tools) {
    nlohmann::json out = nlohmann::json::array();
    for (const auto& tool : tools) {
        out.push_back({{"type", "function"},
                        {"function",
                         {{"name", tool.name}, {"description", tool.description}, {"parameters", tool.input_schema}}}});
        if (tool.strict) out.back()["function"]["strict"] = true;
    }
    return out;
}

nlohmann::json ToOpenAiToolChoice(const llm::ToolChoiceSpec& choice) {
    switch (choice.kind) {
        case llm::ToolChoiceKind::Auto:
            return "auto";
        case llm::ToolChoiceKind::None:
            return "none";
        case llm::ToolChoiceKind::Required:
            return "required";
        case llm::ToolChoiceKind::Specific:
            // "set iff kind == Specific" is the struct's contract; an unchecked
            // dereference here was UB on the one violation path, from public,
            // individually-tested plugin API.
            if (!choice.tool_name) {
                throw std::invalid_argument(
                    "ToolChoiceKind::Specific requires tool_name to be set");
            }
            return {{"type", "function"}, {"function", {{"name", *choice.tool_name}}}};
    }
    return "auto";
}

std::string BuildRequestBody(const llm::ChatRequest& request, bool stream,
                             const std::string& max_tokens_field, const Dialect& dialect,
                             bool replay_reasoning) {
    // The active output-cap key: empty/absent config means the historical
    // "max_tokens", which llama.cpp/vLLM and older OpenAI models accept.
    // "max_completion_tokens" is the spelling newer OpenAI models demand.
    const std::string cap_field =
        max_tokens_field.empty() ? std::string("max_tokens") : max_tokens_field;
    // THE WHOLE BODY IS SERIALIZED INCREMENTALLY. The previous version built a
    // nlohmann DOM of the entire history and then dump()ed it -- two
    // materializations of every message per provider call, against a stated
    // 512k-1M token goal. Message text is escaped one string at a time (a
    // transient copy of that one string), never as a DOM of the history.
    std::string out;

    // `n` (parallel sampling) would pass through to the wire verbatim, but the
    // response parser reads only choices[0] -- choices[1..n-1] would be
    // generated AND BILLED, then silently dropped. That silent data loss is
    // worse than a hard failure, so n > 1 is rejected up front; n absent or
    // n == 1 behaves exactly as before (it passes through unstripped). The
    // dialect's own fields are held to it too: a dialect is a plugin.
    const auto refuse_parallel = [](const nlohmann::json& fields) {
        if (!fields.is_object()) return;
        const auto n = fields.find("n");
        if (n == fields.end()) return;
        // A string count too: a lenient backend coerces "2".
        double count = 0;
        if (n->is_number()) {
            count = n->get<double>();
        } else if (n->is_string()) {
            // Spaces and a '+' are what a coercing backend skips; a count
            // too large to parse is above one all the same.
            std::string_view text = n->get_ref<const std::string&>();
            while (!text.empty() && text.front() == ' ') text.remove_prefix(1);
            while (!text.empty() && text.back() == ' ') text.remove_suffix(1);
            if (!text.empty() && text.front() == '+') text.remove_prefix(1);
            long long parsed = 0;
            const auto [end, error] =
                std::from_chars(text.data(), text.data() + text.size(), parsed);
            if (end == text.data() + text.size() && !text.empty()) {
                if (error == std::errc()) count = static_cast<double>(parsed);
                if (error == std::errc::result_out_of_range && text.front() != '-') {
                    count = static_cast<double>(std::numeric_limits<long long>::max());
                }
            }
        }
        if (count > 1.0) {
            throw llm::LlmError(llm::LlmErrorCategory::RequestError,
                                "parallel sampling (n > 1) is not supported: only the first "
                                "choice would be read");
        }
    };
    refuse_parallel(request.parameters);

    // What the dialect writes itself, after the cap: a `parameters` key of
    // the same name is dropped below, so no key is ever sent twice.
    const nlohmann::json extra_fields = dialect.ExtraBodyFields(request);
    refuse_parallel(extra_fields);

    out += '{';
    bool first_key = true;

    // 1. parameters first, verbatim minus structural names -- see the comment
    //    on StructuralKeys() for why "dropped" preserves the old guarantee.
    //    The active cap field is dropped too, whether or not it is the
    //    historical "max_tokens": a parameters key of the same name would
    //    otherwise ride alongside the structural cap and the backend would
    //    see both.
    if (request.parameters.is_object()) {
        for (const auto& [key, value] : request.parameters.items()) {
            if (StructuralKeys().count(key) != 0) continue;
            if (key == cap_field) continue;
            if (dialect.ConsumesParameter(key, value)) continue;
            if (extra_fields.is_object() && extra_fields.contains(key)) continue;
            if (!first_key) out += ',';
            first_key = false;
            AppendStringValue(out, key);
            out += ':';
            out += Dump(value);
        }
    }

    // 2. Structural fields, always written from ChatRequest's own members --
    //    a misconfigured `parameters` can tweak generation, never mechanics.
    //    (Every key from here on carries its own leading comma.)
    if (!first_key) out += ',';
    first_key = false;
    AppendKey(out, "model");
    AppendStringValue(out, request.model);

    out += R"(,"messages":)";
    out += '[';
    // One flag for the WHOLE array: a single llm::Message can serialize into
    // SEVERAL wire messages (a user text flush plus one tool message per
    // result), so the flag is shared by every emission site, not per iteration.
    //
    // THE LAST WIRE MESSAGE IS HELD, not written immediately: when the dialect
    // marks the tail, its content must become a marked part array (the conversation-tail
    // breakpoint -- the OpenAI-shaped equivalent of provider-anthropic's
    // auto-placed top-level cache_control), and which message is last is only
    // known once the walk is over. Every earlier message flushes verbatim, so
    // the flag-off body and the flag-on prefix stay byte-stable -- the cached
    // prefix is never disturbed turn to turn.
    const ext::provider_openai::CacheMarkers markers = dialect.CacheMarking(request);
    const std::string& ttl = markers.ttl;

    const auto write_message = [&](const WireMessage& message, bool tail_breakpoint) {
        out += message.head;
        if (message.content_is_string && tail_breakpoint) {
            out += R"([{"type":"text","text":)";
            out += message.content;
            out += R"(,"cache_control":{"type":"ephemeral")";
            if (!ttl.empty()) {
                out += R"(,"ttl":)";
                AppendStringValue(out, ttl);
            }
            out += "}}]";
        } else {
            out += message.content;
        }
        out += message.tail;
    };

    bool first_message = true;
    WireMessage held;
    bool have_held = false;
    const auto emit_message = [&](WireMessage message) {
        if (have_held) {
            if (!first_message) out += ',';
            first_message = false;
            write_message(held, /*tail_breakpoint=*/false);
        }
        held = std::move(message);
        have_held = true;
    };

    if (request.system) {
        WireMessage system;
        system.head = R"({"role":"system","content":)";
        if (markers.system) {
            // A part array, not a bare string, so it can carry a cache_control
            // breakpoint: tools render before system on the wire, so this one
            // marker caches both -- the same tools+system strategy as
            // provider-anthropic's system block.
            system.head += R"([{"type":"text","text":)";
            AppendStringValue(system.head, *request.system);
            system.head += R"(,"cache_control":{"type":"ephemeral")";
            if (!ttl.empty()) {
                system.head += R"(,"ttl":)";
                AppendStringValue(system.head, ttl);
            }
            system.head += "}}]";
        } else {
            // In `content`, so a request whose last wire message is this one
            // still gets the conversation-tail breakpoint.
            AppendStringValue(system.content, *request.system);
            system.content_is_string = true;
        }
        system.tail = "}";
        emit_message(std::move(system));
    }

    for (const auto& message : request.messages) {
        std::string pending_text;
        std::string tool_calls;  // serialized incrementally alongside the walk
        bool first_tool_call = true;
        std::vector<const llm::ThinkingBlock*> reasoning;  // this model's, to send back

        // Assumes the harness invariant (confirmed in agent_loop.cpp): a User
        // message is either all TextBlocks or all ToolResultBlocks, never
        // mixed, so labeling a flush as "user" here is always correct.
        const auto flush_user_text = [&]() {
            if (!IsBlank(pending_text)) {  // see IsBlank
                WireMessage user;
                user.head = R"({"role":"user","content":)";
                user.content_is_string = true;
                AppendStringValue(user.content, pending_text);
                user.tail = "}";
                emit_message(std::move(user));
            }
            pending_text.clear();
        };

        for (const auto& block : message.content) {
            if (const auto* text = std::get_if<llm::TextBlock>(&block)) {
                pending_text += text->text;
            } else if (const auto* tool_use = std::get_if<llm::ToolUseBlock>(&block)) {
                if (!first_tool_call) tool_calls += ',';
                first_tool_call = false;
                tool_calls += R"({"id":)";
                AppendStringValue(tool_calls, tool_use->id);
                tool_calls += R"(,"type":"function","function":{"name":)";
                AppendStringValue(tool_calls, tool_use->name);
                // OpenAI's contract: arguments is a STRING containing JSON,
                // not a nested object. Escape the dump accordingly.
                tool_calls += R"(,"arguments":)";
                AppendStringValue(tool_calls, Dump(tool_use->input));
                tool_calls += "}}";
            } else if (const auto* tool_result = std::get_if<llm::ToolResultBlock>(&block)) {
                flush_user_text();
                WireMessage tool;
                tool.head = R"({"role":"tool","tool_call_id":)";
                AppendStringValue(tool.head, tool_result->tool_use_id);
                tool.head += R"(,"content":)";
                tool.content_is_string = true;
                AppendStringValue(tool.content, JoinResultContent(tool_result->content));
                tool.tail = "}";
                emit_message(std::move(tool));
            } else if (const auto* thinking = std::get_if<llm::ThinkingBlock>(&block)) {
                // Sent back to the model that wrote it, and to no other: after
                // a model switch the old model's thinking is not the new
                // one's, and a block with no producer (stored before it was
                // stamped, or edited since) is nobody's.
                if (replay_reasoning && message.role == llm::Role::Assistant &&
                    !thinking->producer.empty() && thinking->producer == request.model &&
                    (!thinking->text.empty() || thinking->provider_data)) {
                    reasoning.push_back(thinking);
                }
            }
        }

        if (IsBlank(pending_text)) pending_text.clear();  // see IsBlank
        if (message.role == llm::Role::User) {
            flush_user_text();
        } else if (pending_text.empty() && first_tool_call) {
            // Every block was dropped (an assistant turn consisting only of
            // ThinkingBlocks, or a zero-block message): skip the message
            // entirely rather than serialize {"role":"assistant","content":
            // ""}, the same rule provider-anthropic's request builder
            // applies for its own equivalent case. A content-less,
            // tool-call-less assistant turn is exactly the shape a strict
            // OpenAI-compatible backend (llama.cpp/vLLM) can 400 on.
        } else {
            WireMessage assistant;
            assistant.head = R"({"role":"assistant","content":)";
            // OpenAI allows a null content when tool_calls carries the payload.
            if (pending_text.empty() && !first_tool_call) {
                assistant.content = "null";  // nothing to hang a breakpoint on
            } else {
                assistant.content_is_string = true;
                AppendStringValue(assistant.content, pending_text);
            }
            if (!reasoning.empty()) {
                // Interleaved-thinking models (DeepSeek, GLM, Kimi, Qwen in
                // tool loops) reason worse without their earlier thinking,
                // and DeepSeek's API refuses a tool round without it. The
                // dialect names the field and adds what its platform wants.
                const ext::provider_openai::ReasoningReplay replay = dialect.ReasoningOut(reasoning);
                std::string joined;
                for (const auto* thinking : reasoning) {
                    if (thinking->text.empty()) continue;
                    if (!joined.empty()) joined += "\n\n";
                    joined += thinking->text;
                }
                // An empty name is no member: a "" key is refused by strict
                // servers on every later turn.
                const bool field_free =
                    !replay.field.empty() && AssistantMessageKeys().count(replay.field) == 0;
                if (!joined.empty() && field_free) {
                    assistant.tail += ',';
                    AppendStringValue(assistant.tail, replay.field);
                    assistant.tail += ':';
                    AppendStringValue(assistant.tail, joined);
                }
                if (replay.extra.is_object()) {
                    for (const auto& [key, value] : replay.extra.items()) {
                        // Never twice: not the text's member, nor one the
                        // message is built from -- a dialect is a plugin.
                        if (key == replay.field && !joined.empty() && field_free) continue;
                        if (key.empty() || AssistantMessageKeys().count(key) != 0) continue;
                        assistant.tail += ',';
                        AppendStringValue(assistant.tail, key);
                        assistant.tail += ':';
                        assistant.tail += Dump(value);
                    }
                }
            }
            if (!first_tool_call) {
                assistant.tail += R"(,"tool_calls":[)";
                assistant.tail += tool_calls;
                assistant.tail += ']';
            }
            assistant.tail += '}';
            emit_message(std::move(assistant));
        }
    }

    // The held message is the last wire message: the tail breakpoint lands on
    // it when the dialect marks the tail (and on nothing when it is a pre-marked system
    // message or a content-less assistant tool_call message).
    // Nothing to send (every message blank, no system prompt): "messages":
    // [] is rejected by every OpenAI-compatible server with a generic 400;
    // say what is wrong instead.
    if (!have_held) {
        throw std::invalid_argument("the request has no messages with content to send");
    }
    if (!first_message) out += ',';
    first_message = false;
    write_message(held, markers.tail);
    out += ']';

    out += R"(,"stream":)";
    out += stream ? "true" : "false";

    if (!request.tools.empty()) {
        out += R"(,"tools":)";
        out += Dump(ToOpenAiTools(request.tools));
        out += R"(,"tool_choice":)";
        out += Dump(ToOpenAiToolChoice(request.tool_choice));
    }

    if (request.max_tokens) {
        out += ',';
        // Escaped, not spliced: the config layer admits only the two
        // spellings, but this is public API and a key is still a string.
        AppendStringValue(out, cap_field);
        out += ':';
        out += std::to_string(*request.max_tokens);
    }

    // The dialect's own fields. Byte-stable position: after the cap, before
    // stream_options, so a session's serialized prefix -- which a platform's
    // prompt cache may key on -- does not shift turn to turn.
    if (extra_fields.is_object()) {
        for (const auto& [key, value] : extra_fields.items()) {
            // The request's own members win, as over `parameters`: a dialect
            // is a plugin, and the body never carries a key twice.
            if (StructuralKeys().count(key) != 0 || key == cap_field) continue;
            out += ',';
            AppendStringValue(out, key);
            out += ':';
            out += Dump(value);
        }
    }

    if (stream) {
        // Needed to get a usage-bearing chunk at the end of the SSE stream.
        out += R"(,"stream_options":{"include_usage":true})";
    }

    out += '}';
    return out;
}

}  // namespace minimal::provider_openai
