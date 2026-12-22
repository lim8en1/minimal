#include "openai_request.hpp"

#include <set>
#include <stdexcept>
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
// "cache_control" / "cache_ttl" are consumed by the builder (see
// CacheControlEnabled / CacheTtl) and must never leak onto the wire, same rule
// as provider-anthropic's treatment of "cache_ttl"; a boolean "session_id" is
// consumed the same way (see SessionIdRoutingValue) but a string passes through.
const std::set<std::string_view>& StructuralKeys() {
    static const std::set<std::string_view> keys = {"model",    "messages",   "stream",
                                                    "tools",    "tool_choice", "max_tokens",
                                                    "stream_options", "cache_control",
                                                    "cache_ttl"};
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

// OpenRouter routes OpenAI-shaped requests to backends that cache the way
// Anthropic does -- and Anthropic-model caching through OpenRouter is only
// reachable by marking message content parts with `cache_control`. The flag is
// OPT-IN per provider/model in providers.json ("parameters": {"cache_control":
// true}) because plain OpenAI, llama.cpp and vLLM cache prompts automatically
// (or reject unknown content-part fields outright); off, the builder's output
// is byte-identical to what it has always produced.
bool CacheControlEnabled(const nlohmann::json& parameters) {
    return parameters.is_object() && parameters.contains("cache_control") &&
           parameters.at("cache_control").is_boolean() &&
           parameters.at("cache_control").get<bool>();
}

// Same key provider-anthropic consumes, for parity: "5m" (the default, key
// omitted) or "1h". Only read when CacheControlEnabled is true -- off, the key
// is consumed and sent nowhere, so its value cannot matter.
std::string CacheTtl(const nlohmann::json& parameters) {
    if (parameters.is_object() && parameters.contains("cache_ttl") &&
        parameters.at("cache_ttl").is_string()) {
        std::string ttl = parameters.at("cache_ttl").get<std::string>();
        // Anthropic takes exactly these two; anything else reached the wire
        // verbatim and failed there as an opaque 400, or was silently
        // ignored by a proxy. Fail here with a name instead, as
        // provider-anthropic does.
        if (ttl != "5m" && ttl != "1h") {
            throw std::invalid_argument("cache_ttl must be \"5m\" or \"1h\" (got \"" + ttl + "\")");
        }
        return ttl;
    }
    return "";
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

std::string SessionIdRoutingValue(const llm::ChatRequest& request) {
    if (request.session_id.empty()) return {};
    if (!request.parameters.is_object()) return request.session_id;
    const auto it = request.parameters.find("session_id");
    if (it == request.parameters.end()) return request.session_id;
    if (it->is_boolean()) return it->get<bool>() ? request.session_id : std::string{};
    // A string (or any other JSON value) passes through the parameters loop
    // verbatim below as a STATIC routing key -- emitting the dynamic one too
    // would put duplicate keys on the wire.
    return {};
}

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
                             const std::string& max_tokens_field) {
    // The active output-cap key: empty/absent config means the historical
    // "max_tokens", which llama.cpp/vLLM and older OpenAI models accept.
    // "max_completion_tokens" is the spelling newer OpenAI models demand.
    const std::string cap_field =
        max_tokens_field.empty() ? std::string("max_tokens") : max_tokens_field;
    // THE WHOLE BODY IS SERIALIZED INCREMENTALLY. The previous version built a
    // nlohmann DOM of the entire history and then dump()ed it -- two
    // materializations of every message per provider call, against a stated
    // 512k-1M token goal. Only O(1)-sized pieces (parameters values, tool
    // definitions) go through nlohmann here; message text is escaped
    // straight into the output buffer.
    std::string out;

    // `n` (parallel sampling) would pass through to the wire verbatim, but the
    // response parser reads only choices[0] -- choices[1..n-1] would be
    // generated AND BILLED, then silently dropped. That silent data loss is
    // worse than a hard failure, so n > 1 is rejected up front; n absent or
    // n == 1 behaves exactly as before (it passes through unstripped).
    if (request.parameters.is_object()) {
        const auto n = request.parameters.find("n");
        if (n != request.parameters.end() && n->is_number() && n->get<double>() > 1.0) {
            throw llm::LlmError(llm::LlmErrorCategory::RequestError,
                                "parallel sampling (n > 1) is not supported: only the first "
                                "choice would be read");
        }
    }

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
            // A boolean "session_id" is consumed -- true keeps the dynamic
            // per-session routing key, false opts out -- and must never leak
            // onto the wire as a bare JSON true (see SessionIdRoutingValue).
            // A string value passes through verbatim as a STATIC routing key.
            if (key == "session_id" && value.is_boolean()) continue;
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
    // THE LAST WIRE MESSAGE IS HELD, not written immediately: when cache_control
    // is on, its content must become a marked part array (the conversation-tail
    // breakpoint -- the OpenAI-shaped equivalent of provider-anthropic's
    // auto-placed top-level cache_control), and which message is last is only
    // known once the walk is over. Every earlier message flushes verbatim, so
    // the flag-off body and the flag-on prefix stay byte-stable -- the cached
    // prefix is never disturbed turn to turn.
    const bool caching = CacheControlEnabled(request.parameters);
    const std::string ttl = caching ? CacheTtl(request.parameters) : std::string();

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
        if (caching) {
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
            AppendStringValue(system.head, *request.system);
        }
        system.tail = "}";
        emit_message(std::move(system));
    }

    for (const auto& message : request.messages) {
        std::string pending_text;
        std::string tool_calls;  // serialized incrementally alongside the walk
        bool first_tool_call = true;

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
            }
            // ThinkingBlock has no chat-completions equivalent -- dropped silently.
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
    // it when caching is on (and on nothing when it is a pre-marked system
    // message or a content-less assistant tool_call message).
    // Nothing to send (every message blank, no system prompt): "messages":
    // [] is rejected by every OpenAI-compatible server with a generic 400;
    // say what is wrong instead.
    if (!have_held) {
        throw std::invalid_argument("the request has no messages with content to send");
    }
    if (!first_message) out += ',';
    first_message = false;
    write_message(held, caching);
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

    // The sticky-routing key, default ON whenever the request carries one
    // (agent loop, compaction summarizer included) -- see
    // SessionIdRoutingValue. Byte-stable position: after the cap, before
    // stream_options, so a session's serialized prefix -- which OpenRouter
    // -side caching keys on -- does not shift turn to turn.
    if (const std::string session_id = SessionIdRoutingValue(request); !session_id.empty()) {
        out += ',';
        AppendKey(out, "session_id");
        AppendStringValue(out, session_id);
    }

    if (stream) {
        // Needed to get a usage-bearing chunk at the end of the SSE stream.
        out += R"(,"stream_options":{"include_usage":true})";
    }

    out += '}';
    return out;
}

}  // namespace minimal::provider_openai
