#pragma once

#include <string>
#include <string_view>
#include <vector>

#include <nlohmann/json.hpp>

#include "minimal/llm/provider.hpp"
#include "minimal/net/http_client.hpp"
#include "openai_dialects.hpp"

namespace minimal::provider_openai {

// Every classifier here reads the OpenAI error shape
// ({"error":{"message","type","code"}}), its flat {"message", ...} and
// {"error":"text"} variants, and what any OpenAI-compatible server says
// beside them: a FastAPI {"detail"} (a string, a validation list or an
// object with a message) as the message, and a numeric error.code that is an
// HTTP error status as the status of an in-band error. It then hands the
// error object to the dialect (Dialect::EnrichError) for what a platform adds
// -- the upstream that failed -- and bounds what the dialect wrote. A
// recognized `error.code`/`error.type` (OpenAI's words, the gateways'
// Anthropic-style names, llama.cpp's and vLLM's) refines the category: a 429
// for an exhausted quota is not retried, a mid-stream rate_limit_exceeded is
// a RateLimit, an in-band context overflow is a RequestError.

// status/body/headers of a completed non-2xx response -> a classified
// LlmError. Pure: no network/curl involved, hence unit-testable with
// synthetic inputs.
llm::LlmError ClassifyHttpFailure(int status, const std::string& body, const std::vector<net::HttpHeader>& headers,
                                  const Dialect& dialect = GenericDialect());

// The payload of an `event: error` SSE frame -> a classified LlmError. Pure.
// These frames are how OpenAI-shaped gateways deliver mid-stream failures;
// they used to be silently swallowed and the turn came back empty.
llm::LlmError ClassifyErrorEventData(std::string_view data, const Dialect& dialect = GenericDialect());

// A parsed body that arrived as success -- a 200 response, an ordinary
// `data:` stream chunk -- but carries an `error` member instead of (or beside)
// a completion: how gateways and local servers report a failure once the
// status line is already sent. Classified like an `event: error` frame (no
// HTTP status travels with it; a numeric error.code in the body stands in).
bool CarriesError(const nlohmann::json& document);
llm::LlmError ClassifyInBandError(const nlohmann::json& document,
                                  const Dialect& dialect = GenericDialect());

// A transient HttpErrorKind (connect, TLS handshake, timeout, broken
// transfer) maps to LlmErrorCategory::Transport, which the loop retries; one
// that recurs on every attempt (TlsCertificateError, LocalFailure) maps to
// RequestError, with a message saying it was not retried. Cancelled is
// deliberately never passed here -- both OpenAiProvider entry points
// intercept it before classification and return a partial ChatResponse with
// StopReason::Cancelled instead.
llm::LlmError ClassifyTransportFailure(const net::HttpError& error);

}  // namespace minimal::provider_openai
