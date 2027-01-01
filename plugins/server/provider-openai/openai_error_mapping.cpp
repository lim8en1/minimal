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

namespace minimal::provider_openai {

namespace {

using nlohmann::json;

// What an error that says nothing reads as.
constexpr std::string_view kBackendReportedError = "the backend reported an error";

// Only the head of an error body is ever parsed for a message
// (llm::kMaxErrorBodyBytes), and no extracted/embedded message grows beyond
// common::kMaxQuotedErrorBytes.

std::string_view HeadOf(std::string_view body) {
    if (body.size() > llm::kMaxErrorBodyBytes) body = body.substr(0, llm::kMaxErrorBodyBytes);
    return body;
}

// Cut at a character boundary: the message rides a protobuf string field,
// and half a UTF-8 sequence there is an invalid string, not a shorter one.
constexpr std::string_view kTruncatedMark = " …[truncated]";

std::string Truncated(std::string text, std::size_t max_bytes) {
    if (text.size() <= max_bytes) return text;
    text.resize(common::Utf8FloorToBoundary(text, max_bytes));
    text += kTruncatedMark;
    return text;
}

constexpr unsigned char kDelete = 0x7F;  // NOLINT(readability-magic-numbers): ASCII DEL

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

// What an error code or type means for the retry decision. Quota and Request
// are final, RateLimit and Server retry, Auth is final and named as such.
// Missing (the model is not served there) is final too; it and Quota are what
// a fallback model can fix (ModelUnavailable).
enum class ErrorKind { Quota, Missing, RateLimit, Auth, Request, Server };

// What an error document says, in whichever of the shapes it uses (see the
// header). Fields absent from the body stay empty.
struct ParsedError {
    ext::provider_openai::ErrorFacts facts;  // message, and what the dialect added
    std::string code;    // a string error.code ("insufficient_quota")
    std::string type;    // error.type ("invalid_request_error")
    // An HTTP error status the body names as a numeric error.code (llama.cpp,
    // vLLM, OpenRouter): in band it is the only status there is.
    std::optional<int> status;
};

std::string StringField(const json& node, const char* key) {
    if (!node.is_object()) return {};
    const auto it = node.find(key);
    if (it == node.end() || !it->is_string()) return {};
    return it->get<std::string>();
}

// A numeric error.code that is an HTTP error status (4xx/5xx), else nullopt:
// any other number is not a status, and must not steer the retry decision.
std::optional<int> ErrorStatus(const json& node) {
    const auto code = node.find("code");
    if (code == node.end() || !code->is_number_integer()) return std::nullopt;
    // Range-checked before narrowing, signed or not: a huge literal is no status.
    std::int64_t value = 0;
    if (code->is_number_unsigned()) {
        const auto unsigned_value = code->get<std::uint64_t>();
        if (unsigned_value > static_cast<std::uint64_t>(std::numeric_limits<int>::max())) {
            return std::nullopt;
        }
        value = static_cast<std::int64_t>(unsigned_value);
    } else {
        value = code->get<std::int64_t>();
    }
    if (value < common::kHttpBadRequest || value > std::numeric_limits<int>::max()) return std::nullopt;
    const int status = static_cast<int>(value);
    if (status >= common::kHttpInternalServerError && !common::IsServerErrorStatus(status)) {
        return std::nullopt;
    }
    return status;
}

ParsedError ParseErrorDocument(const json& document, const Dialect& dialect) {
    ParsedError parsed;
    if (!document.is_object()) return parsed;
    const json* node = &document;  // the flat {"message", "type", "code"} shape
    if (const auto error = document.find("error"); error != document.end()) {
        if (error->is_string()) {
            // {"error": "text"}: the text is all the error says; the dialect
            // still sees the body, which is where anything else would be.
            parsed.facts.message = error->get<std::string>();
            // Any type/code/status sits beside it, at the top level.
            parsed.type = StringField(document, "type");
            parsed.code = StringField(document, "code");
            parsed.status = ErrorStatus(document);
            dialect.EnrichError(document, parsed.facts);
            return parsed;
        }
        if (error->is_object()) node = &*error;
    }
    parsed.facts.message = StringField(*node, "message");
    if (parsed.facts.message.empty()) {
        // FastAPI-shaped servers (vLLM, LiteLLM, many proxies) answer
        // {"detail": "..."}, a validation list, or an object carrying a
        // message -- the server's own words in every case, on any host.
        if (const auto detail = node->find("detail"); detail != node->end() && !detail->is_null()) {
            const std::string nested = StringField(*detail, "message");
            parsed.facts.message = nested.empty() ? OneLine(*detail) : nested;
        }
    }
    parsed.type = StringField(*node, "type");
    parsed.code = StringField(*node, "code");
    parsed.status = ErrorStatus(*node);
    dialect.EnrichError(*node, parsed.facts);
    return parsed;
}

// The message a user reads: the server's own, else `fallback`, then the
// upstream detail the dialect read -- which provider behind a gateway failed
// and what it said, because the gateway's own text is often only "Provider
// returned error".
std::string ComposeMessage(const ParsedError& parsed, std::string fallback) {
    // Valid UTF-8 whatever arrived: a raw frame's head is the fallback text,
    // and Truncated keeps only the cut on a boundary.
    std::string message =
        common::ScrubUtf8(parsed.facts.message.empty() ? fallback : parsed.facts.message);
    // Budgeted so the dialect's detail still shows after a long server text:
    // capping the text to the whole cap first left the detail past it, cut
    // off by the final cap. The detail gets at most half.
    if (!parsed.facts.upstream.empty()) {
        std::string upstream = Truncated(common::ScrubUtf8(parsed.facts.upstream),
                                         common::kMaxQuotedErrorBytes / 2);
        // What the text may take beside the detail; only a text past it
        // is cut, and then the marker comes out of the same room.
        const std::size_t room =
            common::kMaxQuotedErrorBytes - upstream.size() - std::string_view(" ()").size();
        if (message.size() > room) message = Truncated(std::move(message), room - kTruncatedMark.size());
        message += " (";
        message += upstream;
        message += ')';
    }
    // One line, and bounded as a whole, whatever the server or the dialect
    // wrote: the message is quoted into a one-line notice.
    for (char& c : message) {
        const auto byte = static_cast<unsigned char>(c);
        if (byte < ' ' || byte == kDelete) c = ' ';
    }
    return CapMessage(std::move(message));
}

// What a recognized error.code / error.type says, beyond the status. Both are
// open sets across backends; these are the spellings that change a retry
// decision: OpenAI's, the Anthropic-style names gateways forward, and the
// local servers' (llama.cpp's context overflow, vLLM's exception classes) --
// read on every entry, dialect or none, so an entry that names no dialect
// still compacts on an overflow.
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
    // The model is not served there (OpenAI's model_not_found, the
    // Anthropic-style not_found_error a gateway forwards, vLLM's class).
    if (lowered == "model_not_found" || lowered == "not_found_error" || lowered == "notfounderror") {
        return ErrorKind::Missing;
    }
    if (lowered == "context_length_exceeded" || lowered == "exceed_context_size_error" ||
        lowered == "invalid_request_error" || lowered == "badrequesterror") {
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
        // No retry on this connection brings either back; another model can
        // still serve the turn (the loop's fallback).
        case ErrorKind::Quota:
        case ErrorKind::Missing:
            return llm::LlmErrorCategory::ModelUnavailable;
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
    // Not Found: the model is not served here (a retired or mistyped id).
    if (status == common::kHttpNotFound) return llm::LlmErrorCategory::ModelUnavailable;
    // Not Implemented is the server saying it does not do this (llama-server
    // for an endpoint or feature it lacks): no retry changes it.
    if (status == common::kHttpNotImplemented) return llm::LlmErrorCategory::RequestError;
    if (status >= common::kHttpInternalServerError) return llm::LlmErrorCategory::ServerError;
    return llm::LlmErrorCategory::RequestError;
}

// The status's category, refined by what the body's code or type says where
// it says more: a quota, rate-limit or auth code over any status, a missing
// model over a status that was final anyway -- a 503 naming model_not_found
// may be a model still loading, and stays retried.
llm::LlmErrorCategory RefinedByKind(llm::LlmErrorCategory by_status, std::optional<ErrorKind> kind) {
    if (!kind) return by_status;
    if (*kind == ErrorKind::Quota || *kind == ErrorKind::RateLimit || *kind == ErrorKind::Auth) {
        return CategoryOf(*kind);
    }
    if (*kind == ErrorKind::Missing && by_status == llm::LlmErrorCategory::RequestError) {
        return CategoryOf(*kind);
    }
    return by_status;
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
    const auto kind = KindOf(parsed);
    if (parsed.status) {
        // The status the failure would have had, as the body names it: 429
        // and 5xx retry, a 400 does not. As in ClassifyHttpFailure, only a
        // quota, rate-limit or auth code says more than it does, and a
        // missing model more than a request-class status.
        category = RefinedByKind(CategoryForStatus(*parsed.status), kind);
    } else if (kind) {
        category = CategoryOf(*kind);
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

llm::LlmError ClassifyHttpFailure(int status, const std::string& body, const std::vector<net::HttpHeader>& headers,
                                  const Dialect& dialect) {
    const std::optional<json> document = ParseBounded(HeadOf(body));
    const ParsedError parsed = document ? ParseErrorDocument(*document, dialect) : ParsedError{};
    std::optional<std::chrono::milliseconds> retry_after = ParseRetryAfter(headers);

    // The status decides, unless a recognized code/type says something it
    // cannot: an exhausted quota is final though sent as a 429, and a
    // rate-limit or auth code is the more specific reading of any status. A
    // request/server code never overrides it -- a 5xx calling itself
    // invalid_request_error is too ambiguous to stop retrying. A missing model
    // refines only a status that was final anyway (a 400 naming
    // model_not_found): never a retryable one (RefinedByKind).
    const llm::LlmErrorCategory category = RefinedByKind(CategoryForStatus(status), KindOf(parsed));
    const std::string message = ComposeMessage(parsed, "HTTP " + std::to_string(status));
    const bool retryable = category == llm::LlmErrorCategory::RateLimit ||
                           category == llm::LlmErrorCategory::ServerError ||
                           category == llm::LlmErrorCategory::Transport;
    return llm::LlmError(category, message, status, retryable ? retry_after : std::nullopt);
}

llm::LlmError ClassifyErrorEventData(std::string_view data, const Dialect& dialect) {
    // The payload of an `event: error` SSE frame. Whatever it says, the stream
    // is over and the server said why. Not JSON (or too deep to parse): the
    // raw data is the best message there is.
    const std::optional<json> document = ParseBounded(HeadOf(data));
    const ParsedError parsed = document ? ParseErrorDocument(*document, dialect) : ParsedError{};
    // A blank frame still names an error; the raw fallback is its head only
    // (the frame may be a mebibyte, and the message is capped anyway).
    const bool blank = data.find_first_not_of(" \t\r\n") == std::string_view::npos;
    return ClassifyInBand(parsed, blank ? std::string(kBackendReportedError)
                                        : std::string(HeadOf(data)));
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

llm::LlmError ClassifyInBandError(const json& document, const Dialect& dialect) {
    const ParsedError parsed = ParseErrorDocument(document, dialect);
    const auto error = document.is_object() ? document.find("error") : document.end();
    return ClassifyInBand(parsed,
                          error != document.end() ? OneLine(*error)
                                                  : std::string(kBackendReportedError));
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
