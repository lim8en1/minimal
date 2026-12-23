#pragma once

#include <string>
#include <string_view>
#include <vector>

#include <nlohmann/json.hpp>

#include "minimal/llm/provider.hpp"
#include "minimal/net/http_client.hpp"

namespace minimal::provider_openai {

// Every classifier here reads whatever error fields the body carries, with no
// per-vendor switch -- the OpenAI shape ({"error":{"message","type","code"}}),
// llama.cpp's and vLLM's (a numeric `code`, a `type` of their own), the flat
// {"message"} / {"detail"} / {"error":"text"} shapes of other proxies, and
// OpenRouter's upstream detail (error.metadata.provider_name / .raw, quoted
// into the message up to kMaxUpstreamErrorBytes). A recognized
// `error.code`/`error.type` refines the category: a 429 for an exhausted
// quota is not retried, a mid-stream rate_limit_exceeded is a RateLimit.

// status/body/headers of a completed non-2xx response -> a classified
// LlmError. Pure: no network/curl involved, hence unit-testable with
// synthetic inputs.
llm::LlmError ClassifyHttpFailure(int status, const std::string& body, const std::vector<net::HttpHeader>& headers);

// The payload of an `event: error` SSE frame -> a classified LlmError. Pure.
// These frames are how OpenAI-shaped gateways deliver mid-stream failures;
// they used to be silently swallowed and the turn came back empty.
llm::LlmError ClassifyErrorEventData(std::string_view data);

// A parsed body that arrived as success -- a 200 response, an ordinary
// `data:` stream chunk -- but carries an `error` member instead of (or beside)
// a completion: how OpenRouter and llama.cpp report a failure once the status
// line is already sent. Classified like an `event: error` frame (no HTTP
// status travels with it; a numeric error.code stands in for one).
bool CarriesError(const nlohmann::json& document);
llm::LlmError ClassifyInBandError(const nlohmann::json& document);

// A transient HttpErrorKind (connect, TLS handshake, timeout, broken
// transfer) maps to LlmErrorCategory::Transport, which the loop retries; one
// that recurs on every attempt (TlsCertificateError, LocalFailure) maps to
// RequestError, with a message saying it was not retried. Cancelled is
// deliberately never passed here -- both OpenAiProvider entry points
// intercept it before classification and return a partial ChatResponse with
// StopReason::Cancelled instead.
llm::LlmError ClassifyTransportFailure(const net::HttpError& error);

}  // namespace minimal::provider_openai
