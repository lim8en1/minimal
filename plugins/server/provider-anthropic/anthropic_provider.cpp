#include "anthropic_provider.hpp"

#include <exception>
#include <mutex>
#include <set>
#include <string>
#include <utility>
#include <variant>
#include <vector>

#include "anthropic_error_mapping.hpp"
#include "anthropic_request.hpp"
#include "anthropic_response.hpp"
#include "anthropic_stream_reassembler.hpp"
#include "api_limits.hpp"
#include "minimal/net/sse_parser.hpp"
#include "minimal/common/units.hpp"
#include "minimal/common/http_status.hpp"
#include "minimal/common/logger.hpp"
#include "minimal/llm/policy.hpp"

namespace minimal::provider_anthropic {

namespace {


[[noreturn]] void RethrowParseErrorAsLlmError(const AnthropicParseError& error) {
    throw llm::LlmError(llm::LlmErrorCategory::ParseError, error.what());
}

// The stream's last steps -- closing its blocks through the sink, assembling
// the response -- with the feed path's classification: an exception out of
// the sink or Finalize other than a parse error escaped StreamComplete
// unclassified from here (same helper as provider-openai's).
template <typename Step>
llm::ChatResponse ClassifiedFinish(Step&& step) {
    try {
        return step();
    } catch (const AnthropicParseError& error) {
        RethrowParseErrorAsLlmError(error);
    } catch (const llm::LlmError&) {
        throw;
    } catch (const std::exception& error) {
        throw llm::LlmError(llm::LlmErrorCategory::ParseError, error.what());
    }
}

// BuildRequestBody runs OUTSIDE the transport try/catch blocks below, so an
// exception out of it used to escape the provider unclassified. The string
// escaping now replaces invalid UTF-8 rather than throwing; any residual
// serializer failure is still classified here (same shape as provider-openai).
std::string GuardedBuildRequestBody(const llm::ChatRequest& request, bool stream) {
    try {
        return BuildRequestBody(request, stream);
    } catch (const std::exception& error) {
        throw llm::LlmError(llm::LlmErrorCategory::RequestError,
                            "failed to build request body: " + std::string(error.what()));
    }
}

// The body leaves out the sampling values thinking refuses (anthropic_request.hpp):
// said once per endpoint and model, so an operator whose preset sets them
// learns why they have no effect there. Process-wide, as the provider holds
// no mutable state; one entry per endpoint and model a request names.
void WarnSamplingDroppedOnce(const std::string& base_url, const llm::ChatRequest& request) {
    const std::vector<std::string> dropped = SamplingDroppedForThinking(request);
    if (dropped.empty()) return;
    static std::mutex mutex;
    static std::set<std::pair<std::string, std::string>> warned;
    {
        const std::lock_guard<std::mutex> lock(mutex);
        if (!warned.emplace(base_url, request.model).second) return;
    }
    std::string keys;
    for (const auto& key : dropped) keys += (keys.empty() ? "" : ", ") + key;
    common::DefaultLogger().warn(
        "anthropic ({}): model {} runs with thinking on, which the API takes only with "
        "temperature {}, top_p {}-{} and no top_k; left out of its requests: {}",
        base_url, request.model, kThinkingTemperature, kThinkingMinTopP, kThinkingMaxTopP, keys);
}

// Every thinking block in the response is this request's model's: the
// request builder replays a signed block to that model only.
llm::ChatResponse StampProducer(llm::ChatResponse response, const std::string& model) {
    for (auto& block : response.content) {
        if (auto* thinking = std::get_if<llm::ThinkingBlock>(&block)) thinking->producer = model;
    }
    return response;
}

}  // namespace

net::HttpRequest AnthropicProvider::BuildHttpRequest(std::string body, bool streaming,
                                                     const std::string& session_id) const {
    net::HttpRequest request;
    std::string base = config_.base_url;
    while (!base.empty() && base.back() == '/') base.pop_back();
    // Unlike provider-openai's convention, base_url here is expected WITHOUT
    // a "/v1" suffix (the canonical Anthropic base is
    // "https://api.anthropic.com") -- the full endpoint path is "/v1/messages".
    request.url = base + "/v1/messages";
    request.headers.push_back({"Content-Type", "application/json"});
    request.headers.push_back({"anthropic-version", kAnthropicVersion});
    // x-api-key, not Authorization: Bearer -- Anthropic's own auth header.
    if (const auto key = llm::RequestApiKey(config_)) {
        request.headers.push_back({"x-api-key", *key});
    }
    // The session's provider-sticky-routing key, default ON whenever the
    // request carries one (agent loop, compaction summarizer included).
    if (!session_id.empty()) {
        request.headers.push_back({"x-session-id", session_id});
    }
    for (const auto& [name, value] : config_.headers) {
        request.headers.push_back({name, value});
    }
    request.body = std::move(body);
    request.connect_timeout = config_.connect_timeout;
    request.request_timeout = streaming ? std::chrono::milliseconds(0) : config_.request_timeout;
    request.idle_timeout = streaming ? config_.stream_idle_timeout : std::chrono::milliseconds(0);
    request.first_byte_timeout = streaming ? config_.first_byte_timeout : std::chrono::milliseconds(0);
    return request;
}

llm::ChatResponse AnthropicProvider::Complete(const llm::ChatRequest& request) {
    // The session's sticky-routing key, default ON whenever the request
    // carries one (agent loop, compaction summarizer included) -- see
    // SessionIdHeaderValue for the parameters contract.
    const std::string session_id = SessionIdHeaderValue(request);
    net::HttpRequest http_request = BuildHttpRequest(
        GuardedBuildRequestBody(request, /*stream=*/false), /*streaming=*/false, session_id);
    WarnSamplingDroppedOnce(config_.base_url, request);
    http_request.should_abort = request.should_abort;

    net::HttpResponse http_response;
    try {
        http_response = http_.Post(http_request);
    } catch (const net::HttpError& error) {
        // A cancel is the caller's own decision, not a transport loss: as in
        // StreamComplete, it comes back as an (empty) Cancelled response --
        // classified Transport, a retry policy would re-issue the request
        // the user just stopped.
        if (error.kind() == net::HttpErrorKind::Cancelled) {
            llm::ChatResponse cancelled;
            cancelled.stop_reason = llm::StopReason::Cancelled;
            return cancelled;
        }
        throw ClassifyTransportFailure(error);
    }

    if (!common::IsSuccessStatus(http_response.status)) {
        throw ClassifyHttpFailure(http_response.status, http_response.body, http_response.headers);
    }

    try {
        // The depth guard runs inside: a tool input past it is kept, marked.
        return StampProducer(ParseNonStreamingResponseBody(http_response.body), request.model);
    } catch (const AnthropicParseError& error) {
        RethrowParseErrorAsLlmError(error);
    } catch (const nlohmann::json::exception& error) {
        throw llm::LlmError(llm::LlmErrorCategory::ParseError, error.what());
    }
    __builtin_unreachable();  // both catch branches above always throw
}

llm::ChatResponse AnthropicProvider::StreamComplete(const llm::ChatRequest& request,
                                                    const llm::StreamEventSink& sink) {
    const std::string session_id = SessionIdHeaderValue(request);
    net::HttpRequest http_request = BuildHttpRequest(
        GuardedBuildRequestBody(request, /*stream=*/true), /*streaming=*/true, session_id);
    WarnSamplingDroppedOnce(config_.base_url, request);
    http_request.should_abort = request.should_abort;

    AnthropicStreamReassembler reassembler;
    net::SseParser sse_parser;
    int response_status = 0;
    std::vector<net::HttpHeader> response_headers;
    std::string error_body;
    bool is_error_status = false;
    bool cancelled_by_sink = false;
    bool error_body_capped = false;
    std::exception_ptr pending_error;

    // Both callbacks run inside libcurl's C call stack: an exception escaping
    // either is undefined behavior. on_headers has no false-returning sink
    // contract, so it stashes the exception (cheap, allocation-free
    // assignments run first, keeping the error-status bookkeeping consistent
    // even if the header-vector copy throws) for rethrow_pending_if_any()
    // once StreamPost unwinds.
    auto on_headers = [&](int status, const std::vector<net::HttpHeader>& headers) {
        is_error_status = !common::IsSuccessStatus(status);
        response_status = status;
        try {
            response_headers = headers;  // vector copy -- allocation can throw
        } catch (...) {
            pending_error = std::current_exception();
        }
    };

    // Same no-throw boundary: caught here, stashed, and rethrown once
    // StreamPost unwinds. Identical shape to provider-openai's on_chunk.
    auto on_chunk = [&](std::string_view chunk) -> bool {
        if (is_error_status) {
            // The append allocates too -- the barrier covers the whole
            // error-body branch, not just the parse path below.
            try {
                if (error_body.size() < llm::kMaxErrorBodyBytes) {
                    error_body.append(chunk.substr(0, llm::kMaxErrorBodyBytes - error_body.size()));
                    return true;
                }
                error_body_capped = true;
                return false;
            } catch (...) {
                pending_error = std::current_exception();
                return false;
            }
        }
        try {
            for (const auto& frame : sse_parser.Feed(chunk)) {
                // Anthropic delivers a mid-stream failure as a NAMED
                // `event: error` frame -- checked via the frame's own event
                // field (unlike FeedFrame, which switches on the JSON
                // payload's "type" and never sees this one, since the
                // reassembler's job is the happy path).
                if (frame.event == "error") {
                    throw ClassifyErrorEventData(frame.data);
                }
                // Keepalives and other non-data frames: a bare empty `data:`
                // line. json::parse("") throws, and the resulting ParseError
                // is NON-retryable -- a proxy that pings between chunks would
                // turn the whole turn into a hard failure. An empty payload
                // carries nothing to reassemble; skip it before parsing. (The
                // exact guard provider-openai has always had.)
                if (frame.data.find_first_not_of(" \t\r\n") == std::string::npos) {
                    continue;
                }
                if (!reassembler.FeedFrame(frame.data, sink)) {
                    cancelled_by_sink = true;
                    return false;
                }
            }
            return true;
        } catch (...) {
            pending_error = std::current_exception();
            return false;
        }
    };

    auto rethrow_pending_if_any = [&]() {
        if (!pending_error) return;
        try {
            std::rethrow_exception(pending_error);
        } catch (const AnthropicParseError& error) {
            RethrowParseErrorAsLlmError(error);
        } catch (const llm::LlmError&) {
            throw;  // already classified; re-wrapping would lose its category
        } catch (const nlohmann::json::exception& error) {
            throw llm::LlmError(llm::LlmErrorCategory::ParseError, error.what());
        } catch (const std::exception& error) {
            throw llm::LlmError(llm::LlmErrorCategory::ParseError, error.what());
        }
    };

    try {
        http_.StreamPost(http_request, on_headers, on_chunk);
    } catch (const net::HttpError& error) {
        rethrow_pending_if_any();
        if (error_body_capped && response_status != 0) {
            throw ClassifyHttpFailure(response_status, error_body, response_headers);
        }
        if (cancelled_by_sink || error.kind() == net::HttpErrorKind::Cancelled) {
            return ClassifiedFinish([&] {
                // Blocks announced but never closed: a user cancel is
                // reported as Cancelled, not a parse failure -- same
                // tolerance mode as provider-openai's.
                reassembler.CloseOpenBlocks(sink);
                llm::ChatResponse response =
                    reassembler.Finalize(/*tolerate_malformed_tool_calls=*/true);
                response.stop_reason = llm::StopReason::Cancelled;
                return StampProducer(std::move(response), request.model);
            });
        }
        // The connection dropped AFTER message_stop but before a tidy close:
        // the answer is whole and already billed. Finalized as a Transport
        // failure, it was thrown away and re-billed on retry -- the branch
        // provider-openai has for the same case.
        if (!is_error_status && reassembler.completed()) {
            return ClassifiedFinish([&] {
                reassembler.CloseOpenBlocks(sink);
                return StampProducer(reassembler.Finalize(), request.model);
            });
        }
        if (is_error_status && response_status != 0) {
            throw ClassifyHttpFailure(response_status, error_body, response_headers);
        }
        throw ClassifyTransportFailure(error);
    }

    rethrow_pending_if_any();

    if (is_error_status) {
        throw ClassifyHttpFailure(response_status, error_body, response_headers);
    }

    // A stream that ended cleanly but without a stop_reason/message_stop is a
    // truncated generation, classified the same retryable way an idle
    // timeout is -- the only difference is who closed the connection. Same
    // posture as provider-openai's completed() check.
    if (!reassembler.completed()) {
        ClassifiedFinish([&] {
            reassembler.CloseOpenBlocks(sink);
            return llm::ChatResponse{};
        });
        throw llm::LlmError(llm::LlmErrorCategory::Transport,
                            "stream ended without a completion (no stop_reason, no message_stop)");
    }

    return ClassifiedFinish([&] {
        reassembler.CloseOpenBlocks(sink);
        return StampProducer(reassembler.Finalize(), request.model);
    });
}

}  // namespace minimal::provider_anthropic
