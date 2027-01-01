#include "anthropic_error_mapping.hpp"

#include <chrono>
#include <optional>

#include <nlohmann/json.hpp>
#include "minimal/common/units.hpp"
#include "minimal/common/utf8.hpp"
#include "minimal/common/http_status.hpp"
#include "minimal/llm/json_depth.hpp"
#include "minimal/llm/policy.hpp"
#include "minimal/common/policy.hpp"

namespace minimal::provider_anthropic {

namespace {

// Anthropic's error body is always {"type":"error","error":{"type":...,
// "message":...}}. The inner `error.type` is a closed, documented set. An
// HTTP failure is classified by its status, which the type refines only where
// it says more (rate_limit_error, authentication/permission errors) -- the
// rule provider-openai follows too. A streamed "error" event has no status,
// so there the type decides.
struct ParsedError {
    bool ok = false;
    std::string type;
    std::string message;
};

// Only the head of an error body is ever parsed. The body can be as large as
// the HTTP client's caps (net::kMaxResponseBodyBytes for a GET,
// net::kMaxPostBodyBytes for a completion -- net/policy.hpp), so handing all of it to nlohmann to
// extract one string is a self-inflicted stall on a hostile (or merely
// absurd) error body (llm::kMaxErrorBodyBytes).

std::string_view HeadOf(const std::string& body) {
    std::string_view slice(body);
    if (slice.size() > llm::kMaxErrorBodyBytes) slice = slice.substr(0, llm::kMaxErrorBodyBytes);
    return slice;
}

ParsedError ParseErrorBody(const std::string& body) {
    // The extracted message is server-authored; cap it too so no
    // classification path can embed more than this into an exception.
    ParsedError parsed;
    // The same nesting guard as every other wire parse in this plugin: a
    // remote error body or SSE error frame is as hostile as any other.
    const std::string_view head = HeadOf(body);
    if (!llm::JsonDepthWithinLimit(head)) return parsed;
    try {
        auto json = nlohmann::json::parse(head);
        if (!json.contains("error")) return parsed;
        const auto& error = json.at("error");
        // A present-but-null field degrades to empty, as in the stream
        // reassembler: value() threw on it, and the whole classification
        // fell back to the status (a null message turned an
        // invalid_request_error into a retried ServerError).
        const auto string_or_empty = [&error](const char* key) {
            const auto it = error.find(key);
            return it != error.end() && it->is_string() ? it->get<std::string>() : std::string{};
        };
        parsed.type = string_or_empty("type");
        parsed.message = string_or_empty("message");
        if (parsed.message.size() > common::kMaxQuotedErrorBytes) {
            // On a character boundary: the message is shown and logged.
            parsed.message = common::TruncateUtf8Bytes(parsed.message, common::kMaxQuotedErrorBytes);
            parsed.message += " …[truncated]";
        }
        parsed.ok = true;
    } catch (const nlohmann::json::exception&) {
        // Not JSON, or not the expected shape (including a slice truncated
        // mid-document) -- caller falls back to status.
    }
    return parsed;
}

// nullopt = the type is not in Anthropic's documented set. The caller must
// then fall back to the HTTP status rather than the conservative
// non-retryable default this used to return: a gateway that answers 503 with
// a body we do not recognize was downgraded from retryable ServerError to
// RequestError purely because its error shape was unfamiliar, and the retry
// loop stopped retrying an outage that was clearly retryable by status.
std::optional<llm::LlmErrorCategory> CategoryForErrorType(const std::string& type) {
    if (type == "rate_limit_error") return llm::LlmErrorCategory::RateLimit;
    if (type == "authentication_error" || type == "permission_error") {
        return llm::LlmErrorCategory::AuthError;
    }
    if (type == "overloaded_error" || type == "api_error") return llm::LlmErrorCategory::ServerError;
    // The model (or the endpoint) is not there: no retry brings it, but
    // another model can serve the turn.
    if (type == "not_found_error") return llm::LlmErrorCategory::ModelUnavailable;
    if (type == "invalid_request_error" || type == "request_too_large") {
        return llm::LlmErrorCategory::RequestError;
    }
    return std::nullopt;
}

llm::LlmErrorCategory CategoryForStatus(int status) {
    if (status == common::kHttpTooManyRequests) return llm::LlmErrorCategory::RateLimit;
    if (status == common::kHttpUnauthorized || status == common::kHttpForbidden) return llm::LlmErrorCategory::AuthError;
    if (status == common::kHttpRequestTimeout) return llm::LlmErrorCategory::Transport;   // gateway timeout analogue
    // The model is not served here (a retired or mistyped id).
    if (status == common::kHttpNotFound) return llm::LlmErrorCategory::ModelUnavailable;
    // 501: the endpoint or feature does not exist there; no retry brings it
    // (provider-openai's rule).
    if (status == common::kHttpNotImplemented) return llm::LlmErrorCategory::RequestError;
    if (status >= common::kHttpInternalServerError) return llm::LlmErrorCategory::ServerError;
    return llm::LlmErrorCategory::RequestError;
}

// Standard "Retry-After" only (seconds) -- unlike OpenAI, Anthropic has no
// documented millisecond-precision variant to prefer. Hostile or absurd
// values (negative, overflow, an HTTP-date) leave the hint unset rather than
// turning into a wild wait, same discipline as provider-openai's parser.
std::optional<std::chrono::milliseconds> ParseRetryAfter(
    const std::vector<net::HttpHeader>& headers) {
    const auto value = net::FindHeaderCI(headers, "Retry-After");
    if (!value) return std::nullopt;
    try {
        std::size_t consumed = 0;
        const long long seconds = std::stoll(*value, &consumed);
        if (seconds <= 0 || consumed != value->size()) return std::nullopt;
        // Compared in seconds: converting a huge count to milliseconds first
        // overflowed (UB) before the cap could refuse it.
        if (seconds > std::chrono::duration_cast<std::chrono::seconds>(llm::kMaxRetryAfter).count()) {
            return std::nullopt;
        }
        const auto duration = std::chrono::seconds(seconds);
        return std::chrono::duration_cast<std::chrono::milliseconds>(duration);
    } catch (const std::exception&) {
        return std::nullopt;  // non-numeric (e.g. an HTTP-date) -- leave unset
    }
}

}  // namespace

llm::LlmError ClassifyHttpFailure(int status, const std::string& body,
                                  const std::vector<net::HttpHeader>& headers) {
    const ParsedError parsed = ParseErrorBody(body);
    const std::optional<std::chrono::milliseconds> retry_after = ParseRetryAfter(headers);

    // The status decides, unless the type is a rate-limit or auth error: the
    // more specific reading of any status. A request or server type never
    // overrides it -- a 5xx calling itself invalid_request_error is too
    // ambiguous to stop retrying, so 408/429/5xx stay retryable either way
    // (provider-openai's ClassifyHttpFailure rule).
    llm::LlmErrorCategory category = CategoryForStatus(status);
    const auto by_type =
        parsed.ok && !parsed.type.empty() ? CategoryForErrorType(parsed.type) : std::nullopt;
    if (by_type == llm::LlmErrorCategory::RateLimit || by_type == llm::LlmErrorCategory::AuthError) {
        category = *by_type;
    }
    // A missing model refines a status that was final anyway (a gateway's
    // 400 naming not_found_error), never a retryable one: provider-openai's
    // rule.
    if (by_type == llm::LlmErrorCategory::ModelUnavailable &&
        category == llm::LlmErrorCategory::RequestError) {
        category = *by_type;
    }
    const std::string message =
        parsed.ok && !parsed.message.empty() ? parsed.message : ("HTTP " + std::to_string(status));
    return llm::LlmError(category, message, status, retry_after);
}

llm::LlmError ClassifyErrorEventData(std::string_view data) {
    // The payload of an `event: error` SSE frame -- how Anthropic delivers a
    // mid-stream failure (most commonly overloaded_error). No HTTP status or
    // headers travel with it, so there is no Retry-After to parse here.
    const ParsedError parsed = ParseErrorBody(std::string(data));
    // No HTTP status travels with an SSE error frame, so an unrecognized type
    // falls back to ServerError (retryable) -- the mid-stream analogue of the
    // status-based fallback above, and the same default the no-type case
    // always used.
    const auto by_type =
        parsed.ok && !parsed.type.empty() ? CategoryForErrorType(parsed.type) : std::nullopt;
    const llm::LlmErrorCategory category =
        by_type.value_or(llm::LlmErrorCategory::ServerError);
    // The raw-frame fallback is capped: the frame is server/gateway-authored
    // and bounded only by the SSE parser's 1 MiB line cap, so an unbounded
    // embed would put a mebibyte of remote text into the exception message
    // -- and through it, into the session error the model and user see.
    // (A parsed message is already capped and marked by ParseErrorBody.)
    const bool from_body = parsed.ok && !parsed.message.empty();
    std::string message = from_body ? parsed.message : std::string(data);
    if (!from_body && message.size() > common::kMaxQuotedErrorBytes) {
        message = common::TruncateUtf8Bytes(message, common::kMaxQuotedErrorBytes);
        message += " …[truncated]";
    }
    return llm::LlmError(category, message);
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

}  // namespace minimal::provider_anthropic
