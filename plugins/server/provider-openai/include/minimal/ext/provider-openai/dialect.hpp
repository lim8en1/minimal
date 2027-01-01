#pragma once

// provider-openai's dialect contract: what differs per PLATFORM behind the one
// OpenAI chat-completions protocol. provider-openai speaks the plain protocol;
// a dialect plugin (openai-openrouter, openai-litellm, openai-vllm, ...)
// implements this interface for one platform and Provides it as
// "provider-openai.dialect.<name>" (DialectServiceName). A providers.json
// entry selects it with "dialect": "<name>"; an entry without one gets the
// built-in generic dialect, every hook at its default below.
//
// Abstract and header-only (docs/PLUGINS.md, "Extending another plugin"): the
// host calls through the vtable and never links the plugin. Every hook has a
// do-nothing default, so a dialect overrides only what its platform changes,
// and every hook is const and stateless -- one instance serves every entry
// that names it, from concurrent sessions.
//
// The host keeps the protocol itself: the request body, SSE, tool calls,
// finish_reason, refusal, the legacy function_call shape, [DONE], in-band
// `error` objects, Retry-After, reasoning (read as `reasoning_content` or
// `reasoning`, replayed as `reasoning_content` to the model that wrote it),
// prompt_tokens_details, and what every OpenAI-compatible server's errors
// say: OpenAI's error words and the local servers' (llama.cpp's context
// overflow, vLLM's exception classes), a FastAPI `detail`, a numeric
// error.code standing in for the status. A dialect adds to it; it never
// replaces it, and the host bounds what it adds.

#include <cstdint>
#include <functional>
#include <optional>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include <nlohmann/json.hpp>

#include "minimal/llm/chat.hpp"
#include "minimal/llm/model_catalog.hpp"
#include "minimal/llm/provider.hpp"

namespace minimal::ext::provider_openai {

// "provider-openai.dialect.<name>": the ServiceRegistry name a dialect is
// Provided under, and the prefix the host lists the loaded ones by.
inline constexpr std::string_view kDialectServicePrefix = "provider-openai.dialect.";

inline std::string DialectServiceName(std::string_view dialect) {
    std::string name(kDialectServicePrefix);
    name += dialect;
    return name;
}

// What the host read from an error document, for a dialect to complete.
struct ErrorFacts {
    // The server's own words (error.message, else a FastAPI detail); empty
    // means the host's fallback ("HTTP 503", the raw frame).
    std::string message;
    // Detail appended to the message in parentheses: which upstream failed
    // and what it said. The host flattens it to one line and caps it.
    std::string upstream;
};

// Where the request carries prompt-cache breakpoints, the Anthropic-style
// `cache_control: {"type":"ephemeral"}` on a content part. `system` marks the
// system prompt (tools render before it, so the marker caches both); `tail`
// marks the last wire message's text, the growing conversation's edge. An
// empty ttl leaves the backend's default.
struct CacheMarkers {
    bool system = false;
    bool tail = false;
    std::string ttl;
};

// One response message's or stream delta's reasoning: its text, and what the
// platform sends beside it to have back on replay (OpenRouter's
// reasoning_details) -- null when nothing.
struct ReasoningPiece {
    std::string text;
    nlohmann::json data = nullptr;
};

// How replayed reasoning rides an assistant message: the member its text goes
// under, and further members built from the blocks' provider_data.
struct ReasoningReplay {
    std::string field = "reasoning_content";
    nlohmann::json extra = nlohmann::json::object();
};

// One GET on <entry url>/<endpoint> with the entry's auth and headers,
// returning the 2xx body. A non-2xx status throws a classified
// llm::LlmError; a failure below HTTP (no connection, a timeout, a body past
// the cap) throws the transport's std::runtime_error, so a dialect that
// degrades on any failure catches std::exception.
using CatalogFetch = std::function<std::string(std::string_view endpoint)>;

// POSTs `body`, a JSON document, to `url` with the entry's auth and headers
// and within the count's deadline; returns the 2xx response's body. A
// refusal throws llm::LlmError (classified as the chat path's would be), a
// failure below HTTP the transport's std::runtime_error. Valid only during
// the CountTokens call it is handed to.
using CountPost = std::function<std::string(const std::string& url, const std::string& body)>;

class Dialect {
public:
    virtual ~Dialect() = default;

    // --- providers.json options ---------------------------------------------

    // The keys of the entry's "options" this dialect owns. A key neither the
    // host nor the selected dialect owns is a parse error naming the entry.
    virtual std::vector<std::string> OptionKeys() const { return {}; }

    // Checks the owned keys' values: `options` holds only those keys -- none,
    // when the entry sets none, so a required option can be asked for.
    // Called for every entry selecting the dialect. Throws std::exception
    // with a message starting "options.<key>: "; the host prefixes the entry.
    virtual void ValidateOptions(const nlohmann::json& options) const { (void)options; }

    // --- request ------------------------------------------------------------

    // Headers every request on the entry carries, chat and discovery alike.
    // `headers` holds the entry's own "headers" already; append to it, and
    // leave a name the operator set alone. Sent as given: the host neither
    // dedupes nor bounds what a dialect appends here.
    virtual void ExtraHeaders(const llm::ProviderConfig& config,
                              std::vector<std::pair<std::string, std::string>>& headers) const {
        (void)config;
        (void)headers;
    }

    // True when `parameters.<key>` is an instruction to this dialect rather
    // than a body field: it is then not sent. Everything else in
    // `parameters` passes through verbatim.
    virtual bool ConsumesParameter(std::string_view key, const nlohmann::json& value) const {
        (void)key;
        (void)value;
        return false;
    }

    // Top-level body fields the platform reads, written after the output cap.
    // A `parameters` key of the same name is dropped, so the body never
    // carries the key twice.
    virtual nlohmann::json ExtraBodyFields(const llm::ChatRequest& request) const {
        (void)request;
        return nlohmann::json::object();
    }

    // Where to place prompt-cache breakpoints. May throw
    // std::invalid_argument for a setting it cannot send; the request then
    // fails naming it.
    virtual CacheMarkers CacheMarking(const llm::ChatRequest& request) const {
        (void)request;
        return {};
    }

    // --- response -------------------------------------------------------------

    // The reasoning of a response message or a stream delta, when the
    // platform spells it other than `reasoning_content` or `reasoning`, or
    // sends more beside it. nullopt: the host reads `reasoning_content`, else
    // `reasoning`, and no data.
    virtual std::optional<ReasoningPiece> ReadReasoning(const nlohmann::json& message_or_delta) const {
        (void)message_or_delta;
        return std::nullopt;
    }

    // Folds the data pieces of one thinking block -- one per stream delta that
    // carried some, or the one of a whole message -- into what is stored as
    // ThinkingBlock::provider_data. nullopt: nothing worth keeping.
    virtual std::optional<std::string> FoldReasoningData(
        const std::vector<nlohmann::json>& pieces) const {
        (void)pieces;
        return std::nullopt;
    }

    // How an assistant message's replayed reasoning goes back: `blocks` are
    // the message's thinking blocks this model wrote, in order; the host
    // joins their text under `field`, and adds `extra`.
    virtual ReasoningReplay ReasoningOut(const std::vector<const llm::ThinkingBlock*>& blocks) const {
        (void)blocks;
        return {};
    }

    // Usage fields beyond OpenAI's. Called with `usage` as the host read it:
    // input_tokens still the wire's prompt_tokens (cached included), and
    // cache_read_input_tokens from prompt_tokens_details.cached_tokens. The
    // host clamps the cached tokens to the input, then subtracts them from it.
    virtual void ReadUsageExtras(const nlohmann::json& usage_json, llm::Usage& usage) const {
        (void)usage_json;
        (void)usage;
    }

    // --- errors ---------------------------------------------------------------

    // Completes `facts` from the error object: the body's `error` object, or
    // the body itself for a flat {"message", ...} or {"error": "text"} shape.
    // Called for every error whose body is a JSON object: HTTP failures,
    // `event: error` frames and in-band errors alike -- not for a body that
    // is not JSON, nor a bare finish_reason "error" with no error object.
    // What it writes is capped by the host.
    virtual void EnrichError(const nlohmann::json& error, ErrorFacts& facts) const {
        (void)error;
        (void)facts;
    }

    // --- model catalog --------------------------------------------------------

    // The context window and output cap of one /models row, in the
    // platform's spelling. A non-positive or fractional value is absent: a
    // guessed window is worse than none.
    virtual std::optional<std::int64_t> ContextWindow(const nlohmann::json& row) const {
        (void)row;
        return std::nullopt;
    }
    virtual std::optional<int> OutputCap(const nlohmann::json& row) const {
        (void)row;
        return std::nullopt;
    }

    // The weights one /models row says the model is served from -- a GGUF
    // file's base name, a model repository -- as llm::DiscoveredModel::
    // artifact: the hint a metadata catalog that knows models by their
    // weights looks them up by. Empty: the row does not say.
    virtual std::string Artifact(const nlohmann::json& row) const {
        (void)row;
        return {};
    }

    // Runs after the /models listing parsed: a dialect whose platform
    // reports more elsewhere fetches it through `fetch` and merges it into
    // `models`. A failure it does not handle fails the listing.
    virtual void EnrichCatalog(const llm::ProviderConfig& config,
                               std::vector<llm::DiscoveredModel>& models,
                               const CatalogFetch& fetch) const {
        (void)config;
        (void)models;
        (void)fetch;
    }

    // The "@effort" ladder a discovered model's metadata advertises in this
    // platform's own shape, in selector order; the host sends an advertised
    // rung verbatim as reasoning_effort. Empty: the platform says the model
    // has no ladder (a reasoning toggle), which stands. nullopt: nothing of
    // the platform's in `metadata`, and a metadata catalog's ladder applies
    // when the entry consults one.
    virtual std::optional<std::vector<std::string>> EffortLadder(
        const nlohmann::json& metadata) const {
        (void)metadata;
        return std::nullopt;
    }

    // The request parameters of one "@effort" rung, when the platform spells
    // rungs its own way: `word` is any rung ("none" included), `metadata` the
    // model's. Top-level body fields, merged over the model's parameters.
    // nullopt: the host's spelling -- a rung EffortLadder advertises
    // verbatim as reasoning_effort, any other core's generic mapping.
    virtual std::optional<nlohmann::json> EffortParameters(const std::string& word,
                                                           const nlohmann::json& metadata) const {
        (void)word;
        (void)metadata;
        return std::nullopt;
    }

    // --- token counting -------------------------------------------------------

    // True when CountTokens counts. The host asks it before building the
    // body, and at startup, where an entry counted by the "openai" counter
    // on a dialect that does not count is a warning.
    virtual bool CountsTokens() const { return false; }

    // The input tokens of `chat_body` -- the chat completion request as it
    // would be sent, not streamed, its parameters included -- by the
    // platform's own count, asked through `post`. Called only when
    // CountsTokens. nullopt: no count this time, and the "openai" token
    // counter answers that it cannot count (core moves on to the next
    // counter). Throws for a count that failed.
    virtual std::optional<std::int64_t> CountTokens(const llm::ProviderConfig& config,
                                                    const std::string& chat_body,
                                                    const CountPost& post) const {
        (void)config;
        (void)chat_body;
        (void)post;
        return std::nullopt;
    }
};

}  // namespace minimal::ext::provider_openai
