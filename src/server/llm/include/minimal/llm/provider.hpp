#pragma once

#include <chrono>
#include <optional>
#include <stdexcept>
#include <string>
#include <utility>
#include <vector>

#include <nlohmann/json.hpp>

#include "minimal/llm/chat.hpp"
#include "minimal/llm/provider_config.hpp"
#include "minimal/llm/stream_event.hpp"

namespace minimal::llm {

// ModelUnavailable: the model cannot serve this request now and no retry on
// the same connection brings it -- the backend does not have it (404,
// not_found_error, model_not_found) or the account behind it has no quota
// left. Not retryable, but unlike RequestError another model could serve the
// request: the loop falls back to one for the turn (settings
// `fallback_models`). Anything the request itself got wrong stays
// RequestError: another model would refuse it too.
enum class LlmErrorCategory {
    Transport,
    RateLimit,
    ServerError,
    AuthError,
    RequestError,
    ParseError,
    ModelUnavailable
};

// One error type with a category enum rather than a hierarchy: it has to cross
// two boundaries cleanly -- the agent loop's retry decision, and translation
// into a gRPC error payload -- and a hierarchy would need RTTI dispatch at the
// first and a message-per-type at the second.
class LlmError : public std::runtime_error {
public:
    LlmError(LlmErrorCategory category, const std::string& message,
             std::optional<int> http_status = std::nullopt,
             std::optional<std::chrono::milliseconds> retry_after = std::nullopt)
        : std::runtime_error(message),
          category_(category),
          http_status_(http_status),
          retry_after_(retry_after) {}

    LlmErrorCategory category() const { return category_; }
    std::optional<int> http_status() const { return http_status_; }
    std::optional<std::chrono::milliseconds> retry_after() const { return retry_after_; }

    bool is_retryable() const {
        switch (category_) {
            case LlmErrorCategory::Transport:
            case LlmErrorCategory::RateLimit:
            case LlmErrorCategory::ServerError:
                return true;
            case LlmErrorCategory::AuthError:
            case LlmErrorCategory::RequestError:
            case LlmErrorCategory::ParseError:
            case LlmErrorCategory::ModelUnavailable:
                return false;
        }
        return false;
    }

private:
    LlmErrorCategory category_;
    std::optional<int> http_status_;
    std::optional<std::chrono::milliseconds> retry_after_;
};

// The connection's key for one request, or nullopt for a keyless connection.
// A reference that does not resolve right now (a secret not stored yet, a
// host binding refusing this url) is an AuthError: retrying cannot fix it.
inline std::optional<std::string> RequestApiKey(const ProviderConfig& config) {
    if (!config.api_key.configured()) return std::nullopt;
    try {
        return config.api_key.Get().value;
    } catch (const std::exception& error) {
        throw LlmError(LlmErrorCategory::AuthError, std::string("api key: ") + error.what());
    }
}

// Deliberately two methods. An earlier QueryExtension/ProviderExtension
// capability-query layer was deleted once its only consumer (llama.cpp KV-cache
// slots) moved to a plugin.
//
// Thread-safety contract, load-bearing because instances are shared across
// concurrent sessions by the provider instance cache: implementations must hold
// NO mutable state across calls -- one HTTP handle per call, stream-reassembly
// state local to the call.
class LlmProvider {
public:
    virtual ~LlmProvider() = default;

    virtual ChatResponse Complete(const ChatRequest& request) = 0;

    // Returns the assembled response, not void: the caller needs the final
    // message to append to history, and the provider already maintains exactly
    // that state in order to reassemble streamed tool-call fragments. Returning
    // it stops every caller re-deriving it from the event stream.
    //
    // Retries are NOT performed here -- this throws a classified LlmError and
    // the agent loop owns backoff and attempt limits, since only it knows
    // whether a retry is still wanted.
    //
    // The sink: called synchronously on the calling thread, one event at a
    // time, and never after this returns or throws -- the agent loop's sink
    // mutates turn-local state with no lock (its stream guards). It may
    // close over the caller's frame for exactly that span.
    //
    // Stopping, the two ways the caller asks for it, both RETURNED, never
    // thrown -- a throw is an error the loop may retry:
    //   - the sink returns false (a stream guard cut the response off, or the
    //     session is going away): stop reading, close the open blocks
    //     through the sink, and return what was assembled so far with
    //     stop_reason Cancelled;
    //   - request.should_abort answers true: poll it at least about once a
    //     second while waiting on the backend (net::HttpClient does), and end
    //     the same way. A provider that never polls it holds a cancel or a
    //     session's termination until its backend speaks or times out.
    virtual ChatResponse StreamComplete(const ChatRequest& request, const StreamEventSink& sink) = 0;

    // True when the backend binds a replayed thinking block to the exact
    // conversation prefix that produced it and rejects the replay once that
    // prefix changed (newer Claude models). The agent loop then drops the
    // thinking of the messages a compaction keeps verbatim. Backends that
    // replay reasoning without tying it to the prefix keep the default: chat
    // completions sends a kept turn's reasoning back to the model that wrote
    // it as plain text, which DeepSeek's tool use even requires after a
    // compaction.
    virtual bool BindsThinkingToPrefix() const { return false; }
};

}  // namespace minimal::llm
