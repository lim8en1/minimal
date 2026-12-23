#include "openai_error_mapping.hpp"

#include <cctype>
#include <chrono>
#include <cstdint>
#include <limits>
#include <optional>

#include "minimal/common/units.hpp"
#include "minimal/common/clock.hpp"
#include "minimal/common/http_status.hpp"
#include "minimal/common/utf8.hpp"
#include "minimal/llm/json_depth.hpp"
#include "minimal/llm/policy.hpp"
#include "minimal/common/policy.hpp"
#include "policy.hpp"

namespace minimal::provider_openai {

namespace {

using nlohmann::json;

// Only the head of an error body is ever parsed for a message
// (llm::kMaxErrorBodyBytes), and no extracted/embedded message grows beyond
// common::kMaxQuotedErrorBytes.

std::string_view HeadOf(std::string_view body) {
    if (body.size() > llm::kMaxErrorBodyBytes) body = body.substr(0, llm::kMaxErrorBodyBytes);
    return body;
}

// Cut at a character boundary: the message rides a protobuf string field,
// and half a UTF-8 sequence there is an invalid string, not a shorter one.
std::string Truncated(std::string text, std::size_t max_bytes) {
    if (text.size() <= max_bytes) return text;
    text.resize(common::Utf8FloorToBoundary(text, max_bytes));
    text += " …[truncated]";
    return text;
}

std::string CapMessage(std::string message) {
    return Truncated(std::move(message), common::kMaxQuotedErrorBytes);
}

std::string Lowered(std::string text) {
    for (char& c : text) c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
    return text;
}

// A JSON value as one line of text: strings verbatim, anything else dumped
// (invalid UTF-8 replaced, never thrown), line breaks flattened -- it is
// quoted into a one-line notice.
std::string OneLine(const json& value) {
    std::string text = value.is_string()
                           ? value.get<std::string>()
                           : value.dump(-1, ' ', false, json::error_handler_t::replace);
    for (char& c : text) {
        if (c == '\n' || c == '\r' || c == '\t') c = ' ';
    }
    return text;
}

// What an error document says, in whichever of the shapes it uses (see the
// header). Fields absent from the body stay empty.
struct ParsedError {
    std::string message;
    std::string code;    // a string error.code ("insufficient_quota")
    std::string type;    // error.type ("invalid_request_error")
    std::optional<int> numeric_code;  // an HTTP-status-like error.code (llama.cpp, vLLM, OpenRouter)
    std::string provider;  // error.metadata.provider_name (OpenRouter)
    std::string raw;       // error.metadata.raw: the upstream's own error
};

std::string StringField(const json& node, const char* key) {
    if (!node.is_object()) return {};
    const auto it = node.find(key);
    if (it == node.end() || !it->is_string()) return {};
    return it->get<std::string>();
}

ParsedError ParseErrorDocument(const json& document) {
    ParsedError parsed;
    if (!document.is_object()) return parsed;
    const json* node = &document;  // the flat {"message", "type", "code"} shape
    if (const auto error = document.find("error"); error != document.end()) {
        if (error->is_string()) {
            parsed.message = error->get<std::string>();
            return parsed;
        }
        if (error->is_object()) node = &*error;
    }
    parsed.message = StringField(*node, "message");
    if (parsed.message.empty()) {
        // FastAPI-style proxies answer {"detail": "..."} -- or a validation
        // list, which is still the server's own words.
        if (const auto detail = node->find("detail");
            detail != node->end() && !detail->is_null()) {
            parsed.message = OneLine(*detail);
        }
    }
    parsed.type = StringField(*node, "type");
    if (const auto code = node->find("code"); code != node->end()) {
        if (code->is_string()) {
            parsed.code = code->get<std::string>();
        } else if (code->is_number_integer()) {
            const std::int64_t value = code->get<std::int64_t>();
            if (value >= 0 && value <= std::numeric_limits<int>::max()) {
                parsed.numeric_code = static_cast<int>(value);
            }
        }
    }
    if (const auto metadata = node->find("metadata");
        metadata != node->end() && metadata->is_object()) {
        parsed.provider = StringField(*metadata, "provider_name");
        if (const auto raw = metadata->find("raw"); raw != metadata->end() && !raw->is_null()) {
            parsed.raw = OneLine(*raw);
        }
    }
    return parsed;
}

// The message a user reads: the server's own, else `fallback`, then the
// upstream detail a routing gateway attached -- which provider failed and
// what it said -- because the gateway's own text is often only "Provider
// returned error".
std::string ComposeMessage(const ParsedError& parsed, std::string fallback) {
    std::string message = CapMessage(parsed.message.empty() ? std::move(fallback) : parsed.message);
    std::string detail;
    if (!parsed.provider.empty()) {
        detail = "provider: " + Truncated(parsed.provider, kMaxUpstreamErrorBytes);
    }
    if (!parsed.raw.empty() && parsed.raw != parsed.message) {
        if (!detail.empty()) detail += "; ";
        detail += "upstream: " + Truncated(parsed.raw, kMaxUpstreamErrorBytes);
    }
    if (!detail.empty()) message += " (" + detail + ")";
    return message;
}

// What a recognized error.code / error.type says, beyond the status. Both are
// open sets across backends; these are the spellings that change a retry
// decision: OpenAI's, the Anthropic-style names gateways forward, llama.cpp's
// context overflow and vLLM's exception-class types.
enum class ErrorKind { Quota, RateLimit, Auth, Request, Server };

std::optional<ErrorKind> KindOfToken(const std::string& token) {
    if (token.empty()) return std::nullopt;
    const std::string lowered = Lowered(token);
    // A billing condition: no wait clears it, though OpenAI sends it as a 429.
    if (lowered == "insufficient_quota" || lowered == "billing_hard_limit_reached") {
        return ErrorKind::Quota;
    }
    if (lowered == "rate_limit_exceeded" || lowered == "rate_limit_error") return ErrorKind::RateLimit;
    if (lowered == "invalid_api_key" || lowered == "authentication_error" ||
        lowered == "permission_error") {
        return ErrorKind::Auth;
    }
    if (lowered == "context_length_exceeded" || lowered == "exceed_context_size_error" ||
        lowered == "invalid_request_error" || lowered == "not_found_error" ||
        lowered == "model_not_found" || lowered == "badrequesterror") {
        return ErrorKind::Request;
    }
    if (lowered == "server_error" || lowered == "api_error" || lowered == "overloaded_error" ||
        lowered == "internalservererror") {
        return ErrorKind::Server;
    }
    return std::nullopt;
}

// error.code first: it is the specific one (OpenAI's 401 carries type
// invalid_request_error and code invalid_api_key).
std::optional<ErrorKind> KindOf(const ParsedError& parsed) {
    if (const auto by_code = KindOfToken(parsed.code)) return by_code;
    return KindOfToken(parsed.type);
}

llm::LlmErrorCategory CategoryOf(ErrorKind kind) {
    switch (kind) {
        case ErrorKind::Quota:
        case ErrorKind::Request:
            return llm::LlmErrorCategory::RequestError;
        case ErrorKind::RateLimit:
            return llm::LlmErrorCategory::RateLimit;
        case ErrorKind::Auth:
            return llm::LlmErrorCategory::AuthError;
        case ErrorKind::Server:
            return llm::LlmErrorCategory::ServerError;
    }
    return llm::LlmErrorCategory::ServerError;
}

llm::LlmErrorCategory CategoryForStatus(int status) {
    if (status == common::kHttpTooManyRequests) return llm::LlmErrorCategory::RateLimit;
    if (status == common::kHttpUnauthorized || status == common::kHttpForbidden) {
        return llm::LlmErrorCategory::AuthError;
    }
    // Request Timeout is the HTTP analogue of the transport timeouts the loop
    // retries -- Azure-fronted gateways emit it routinely -- and used to fall
    // to RequestError, non-retryable, failing a whole turn on one transient
    // gateway timeout.
    if (status == common::kHttpRequestTimeout) return llm::LlmErrorCategory::Transport;
    // Not Implemented is the server saying it does not do this (llama-server
    // for an endpoint or feature it lacks): no retry changes it.
    if (status == common::kHttpNotImplemented) return llm::LlmErrorCategory::RequestError;
    if (status >= common::kHttpInternalServerError) return llm::LlmErrorCategory::ServerError;
    return llm::LlmErrorCategory::RequestError;
}

// An in-band error has no status of its own to fall back on; a message that
// names an auth failure is the one text signal worth reading.
bool NamesAuthFailure(const std::string& message) {
    const std::string lowered = Lowered(message);
    return lowered.find("unauthorized") != std::string::npos ||
           lowered.find("invalid api key") != std::string::npos ||
           lowered.find("authentication") != std::string::npos;
}

std::optional<json> ParseBounded(std::string_view text) {
    // The body is remote-authored; nlohmann's parser recurses once per
    // nesting level, so 64 KiB of `[` would overflow the stack here.
    if (!llm::JsonDepthWithinLimit(text)) return std::nullopt;
    try {
        return json::parse(text);
    } catch (const json::exception&) {
        // Not JSON, or a slice truncated mid-document.
        return std::nullopt;
    }
}

llm::LlmError ClassifyInBand(const ParsedError& parsed, std::string fallback) {
    llm::LlmErrorCategory category = llm::LlmErrorCategory::ServerError;
    if (const auto kind = KindOf(parsed)) {
        category = CategoryOf(*kind);
    } else if (parsed.numeric_code && *parsed.numeric_code >= common::kHttpBadRequest) {
        // llama.cpp, vLLM and OpenRouter put the HTTP status the failure would
        // have had in error.code: 429 and 5xx retry, a 400 does not.
        category = CategoryForStatus(*parsed.numeric_code);
    }
    std::string message = ComposeMessage(parsed, std::move(fallback));
    // ServerError is the default for an error with no status: a gateway blip
    // retries, and a bad key named only in the text does not hammer it.
    if (category == llm::LlmErrorCategory::ServerError && NamesAuthFailure(message)) {
        category = llm::LlmErrorCategory::AuthError;
    }
    return llm::LlmError(category, message);
}

// Retry-After in EITHER wire form -- seconds ("Retry-After: 30") or
// milliseconds ("retry-after-ms: 2500", what OpenAI's own 429s carry) -- and
// for ANY status that carries one, not just 429: OpenRouter and vLLM attach
// it to 503/529 overloads routinely. Hostile or absurd values (negative,
// overflow, an HTTP-date in the ms field) leave that hint unset rather than
// turning into a wild wait.
std::optional<std::chrono::milliseconds> ParseRetryAfterValue(const std::string& value, bool is_ms) {
    try {
        std::size_t consumed = 0;
        const long long parsed = std::stoll(value, &consumed);
        if (parsed <= 0 || consumed != value.size()) return std::nullopt;
        // The bound is checked on `parsed` itself, BEFORE the *1000
        // multiply below, not on the resulting duration: a value
        // std::stoll can parse but that is still absurd (e.g.
        // "9999999999999999" seconds) overflowed the signed 64-bit
        // multiply -- UB -- before a post-multiply `duration > minutes(10)`
        // check ever ran.
        constexpr long long kMaxMs = llm::kMaxRetryAfter.count();
        if (is_ms) {
            if (parsed > kMaxMs) return std::nullopt;
            return std::chrono::milliseconds(parsed);
        }
        if (parsed > common::MillisToSeconds(kMaxMs)) return std::nullopt;
        return std::chrono::seconds(parsed);
    } catch (const std::exception&) {
        return std::nullopt;  // non-numeric (e.g. an HTTP-date) -- leave unset
    }
}

// The precise form first; an unusable one falls through to Retry-After on the
// same response rather than discarding a valid hint beside it.
std::optional<std::chrono::milliseconds> ParseRetryAfter(const std::vector<net::HttpHeader>& headers) {
    if (const auto ms = net::FindHeaderCI(headers, "retry-after-ms")) {
        if (const auto parsed = ParseRetryAfterValue(*ms, /*is_ms=*/true)) return parsed;
    }
    if (const auto seconds = net::FindHeaderCI(headers, "Retry-After")) {
        return ParseRetryAfterValue(*seconds, /*is_ms=*/false);
    }
    return std::nullopt;
}

}  // namespace

llm::LlmError ClassifyHttpFailure(int status, const std::string& body, const std::vector<net::HttpHeader>& headers) {
    const std::optional<json> document = ParseBounded(HeadOf(body));
    const ParsedError parsed = document ? ParseErrorDocument(*document) : ParsedError{};
    std::optional<std::chrono::milliseconds> retry_after = ParseRetryAfter(headers);

    // The status decides, unless a recognized code/type says something it
    // cannot: an exhausted quota is final though sent as a 429, and a
    // rate-limit or auth code is the more specific reading of any status. A
    // request/server code never overrides it -- a 5xx calling itself
    // invalid_request_error is too ambiguous to stop retrying.
    llm::LlmErrorCategory category = CategoryForStatus(status);
    if (const auto kind = KindOf(parsed)) {
        if (*kind == ErrorKind::Quota || *kind == ErrorKind::RateLimit || *kind == ErrorKind::Auth) {
            category = CategoryOf(*kind);
        }
    }
    const std::string message = ComposeMessage(parsed, "HTTP " + std::to_string(status));
    const bool retryable = category == llm::LlmErrorCategory::RateLimit ||
                           category == llm::LlmErrorCategory::ServerError ||
                           category == llm::LlmErrorCategory::Transport;
    return llm::LlmError(category, message, status, retryable ? retry_after : std::nullopt);
}

llm::LlmError ClassifyErrorEventData(std::string_view data) {
    // The payload of an `event: error` SSE frame. Whatever it says, the stream
    // is over and the server said why. Not JSON (or too deep to parse): the
    // raw data is the best message there is.
    const std::optional<json> document = ParseBounded(HeadOf(data));
    const ParsedError parsed = document ? ParseErrorDocument(*document) : ParsedError{};
    return ClassifyInBand(parsed, std::string(data));
}

bool CarriesError(const json& document) {
    if (!document.is_object()) return false;
    const auto error = document.find("error");
    if (error == document.end() || error->is_null()) return false;
    // `"error": {}` / `""` / `false` -- a field present but saying nothing.
    if (error->is_string()) return !error->get_ref<const std::string&>().empty();
    if (error->is_boolean()) return error->get<bool>();
    return !error->empty();
}

llm::LlmError ClassifyInBandError(const json& document) {
    const ParsedError parsed = ParseErrorDocument(document);
    const auto error = document.is_object() ? document.find("error") : document.end();
    return ClassifyInBand(parsed, error != document.end() ? OneLine(*error)
                                                          : std::string("the backend reported an error"));
}

llm::LlmError ClassifyTransportFailure(const net::HttpError& error) {
    switch (error.kind()) {
        case net::HttpErrorKind::TlsCertificateError:
        case net::HttpErrorKind::LocalFailure:
            // Resending cannot change these, so they are not Transport: an
            // expired certificate or a CR in a configured header was retried
            // max_retries times, backing off to a minute, before the turn
            // failed with the same message. The message says why it stopped.
            return llm::LlmError(llm::LlmErrorCategory::RequestError,
                                 std::string(error.what()) +
                                     " (not retried: it fails the same way on every attempt)");
        case net::HttpErrorKind::ConnectFailed:
        case net::HttpErrorKind::TlsHandshakeFailed:
        case net::HttpErrorKind::Timeout:
        case net::HttpErrorKind::Cancelled:
        case net::HttpErrorKind::TransferFailed:
            break;
    }
    return llm::LlmError(llm::LlmErrorCategory::Transport, error.what());
}

}  // namespace minimal::provider_openai
