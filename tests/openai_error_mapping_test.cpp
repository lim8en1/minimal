#include <catch2/catch_test_macros.hpp>

#include "openai_error_mapping.hpp"

#include <string>
#include <string_view>

#include "minimal/agent/retry_policy.hpp"
#include "minimal/common/policy.hpp"
#include "minimal/common/utf8.hpp"
#include "minimal/llm/policy.hpp"

using namespace minimal;
using namespace minimal::provider_openai;

TEST_CASE("ClassifyHttpFailure: 429 with Retry-After", "[openai_error_mapping]") {
    llm::LlmError error = ClassifyHttpFailure(429, R"({"error":{"message":"slow down"}})", {{"Retry-After", "30"}});

    CHECK(error.category() == llm::LlmErrorCategory::RateLimit);
    REQUIRE(error.retry_after().has_value());
    CHECK(error.retry_after()->count() == 30000);
    CHECK(std::string(error.what()) == "slow down");
}

TEST_CASE("ClassifyHttpFailure: 429 without Retry-After", "[openai_error_mapping]") {
    llm::LlmError error = ClassifyHttpFailure(429, "{}", {});
    CHECK(error.category() == llm::LlmErrorCategory::RateLimit);
    CHECK_FALSE(error.retry_after().has_value());
}

TEST_CASE("ClassifyHttpFailure: 401 and 403 are AuthError", "[openai_error_mapping]") {
    CHECK(ClassifyHttpFailure(401, "{}", {}).category() == llm::LlmErrorCategory::AuthError);
    CHECK(ClassifyHttpFailure(403, "{}", {}).category() == llm::LlmErrorCategory::AuthError);
}

TEST_CASE("ClassifyHttpFailure: 5xx is ServerError", "[openai_error_mapping]") {
    CHECK(ClassifyHttpFailure(500, "{}", {}).category() == llm::LlmErrorCategory::ServerError);
    CHECK(ClassifyHttpFailure(503, "{}", {}).category() == llm::LlmErrorCategory::ServerError);
}

TEST_CASE("ClassifyHttpFailure: other 4xx is RequestError", "[openai_error_mapping]") {
    CHECK(ClassifyHttpFailure(400, "{}", {}).category() == llm::LlmErrorCategory::RequestError);
    CHECK(ClassifyHttpFailure(422, "{}", {}).category() == llm::LlmErrorCategory::RequestError);
}

TEST_CASE("ClassifyHttpFailure: falls back to a generic message when body isn't the expected shape",
          "[openai_error_mapping]") {
    llm::LlmError error = ClassifyHttpFailure(500, "not json at all", {});
    CHECK(std::string(error.what()) == "HTTP 500");
}

TEST_CASE("ClassifyTransportFailure: a transient kind maps to retryable Transport",
          "[openai_error_mapping]") {
    for (const auto kind : {net::HttpErrorKind::ConnectFailed, net::HttpErrorKind::TlsHandshakeFailed,
                            net::HttpErrorKind::Timeout, net::HttpErrorKind::TransferFailed}) {
        const llm::LlmError error = ClassifyTransportFailure(net::HttpError(kind, "x"));
        CHECK(error.category() == llm::LlmErrorCategory::Transport);
        CHECK(error.is_retryable());
        CHECK(std::string(error.what()) == "x");
    }
}

TEST_CASE("ClassifyTransportFailure: a certificate or local failure is not retried, and says so",
          "[openai_error_mapping][invariant]") {
    // Retried, these backed off max_retries times (minutes) before failing
    // the turn with the very message the first attempt had.
    const llm::LlmError tls = ClassifyTransportFailure(net::HttpError(
        net::HttpErrorKind::TlsCertificateError,
        "TLS certificate verification failed: SSL peer certificate or SSH remote key was not OK"));
    CHECK(tls.category() == llm::LlmErrorCategory::RequestError);
    CHECK_FALSE(tls.is_retryable());
    CHECK(std::string(tls.what()) ==
          "TLS certificate verification failed: SSL peer certificate or SSH remote key was not OK "
          "(not retried: it fails the same way on every attempt)");

    const llm::LlmError local = ClassifyTransportFailure(
        net::HttpError(net::HttpErrorKind::LocalFailure, "request header 'X-Tenant' contains CR or LF"));
    CHECK(local.category() == llm::LlmErrorCategory::RequestError);
    CHECK_FALSE(local.is_retryable());
    CHECK(std::string(local.what()) ==
          "request header 'X-Tenant' contains CR or LF "
          "(not retried: it fails the same way on every attempt)");
}

TEST_CASE("ClassifyHttpFailure: 408 is retryable, not a dead-end RequestError",
          "[openai_error_mapping][invariant]") {
    // HTTP 408 is the HTTP analogue of the transport timeouts the loop
    // retries; Azure-fronted gateways emit it routinely. Under RequestError it
    // failed a whole turn on one transient gateway timeout.
    llm::LlmError error = ClassifyHttpFailure(408, "{}", {});
    CHECK(error.category() == llm::LlmErrorCategory::Transport);
    CHECK(error.is_retryable());
}

TEST_CASE("ClassifyHttpFailure: Retry-After in both wire forms, on any status",
          "[openai_error_mapping]") {
    // Seconds form, on a 429 (the shape that always worked).
    llm::LlmError seconds = ClassifyHttpFailure(429, "{}", {{"Retry-After", "30"}});
    REQUIRE(seconds.retry_after().has_value());
    CHECK(*seconds.retry_after() == std::chrono::milliseconds{30000});

    // Milliseconds form -- what OpenAI's own 429s carry. Silently ignored
    // before; the only consumer of retry_after() now honors it.
    llm::LlmError ms = ClassifyHttpFailure(429, "{}", {{"retry-after-ms", "2500"}});
    REQUIRE(ms.retry_after().has_value());
    CHECK(*ms.retry_after() == std::chrono::milliseconds{2500});

    // Any status: OpenRouter/vLLM attach it to 503/529 overloads.
    llm::LlmError overload = ClassifyHttpFailure(503, "{}", {{"Retry-After", "5"}});
    CHECK(overload.category() == llm::LlmErrorCategory::ServerError);
    REQUIRE(overload.retry_after().has_value());
    CHECK(*overload.retry_after() == std::chrono::milliseconds{5000});
}

TEST_CASE("ClassifyHttpFailure: hostile Retry-After values leave the hint unset",
          "[openai_error_mapping]") {
    CHECK_FALSE(ClassifyHttpFailure(429, "{}", {{"Retry-After", "-5"}}).retry_after().has_value());
    CHECK_FALSE(ClassifyHttpFailure(429, "{}", {{"Retry-After", "99999999999999999999"}})
                    .retry_after()
                    .has_value());
    CHECK_FALSE(
        ClassifyHttpFailure(429, "{}", {{"Retry-After", "http://date"}}).retry_after().has_value());
    // Trailing garbage is not a value the server stated.
    CHECK_FALSE(ClassifyHttpFailure(429, "{}", {{"retry-after-ms", "12x"}}).retry_after().has_value());

    // "9999999999999999" (seconds) is well within std::stoll's range (unlike
    // the "99999999999999999999" case above, which throws out_of_range and
    // never reaches the multiply) but overflows the SIGNED 64-bit `parsed *
    // 1000LL` -- UB -- if that multiply runs before the sanity bound is
    // checked. The bound must reject it on `parsed` itself, pre-multiply.
    CHECK_FALSE(ClassifyHttpFailure(429, "{}", {{"Retry-After", "9999999999999999"}})
                    .retry_after()
                    .has_value());
}

TEST_CASE("ClassifyErrorEventData: an event:error frame becomes a classified error",
          "[openai_error_mapping][invariant]") {
    // These frames are how gateways deliver mid-stream failures; they used to
    // be silently swallowed and the turn came back EMPTY, presented as
    // success. The classification is ServerError (retryable -- a gateway
    // blip) unless the message names an auth failure (a bad key must not
    // hammer the backend with retries).
    llm::LlmError server =
        ClassifyErrorEventData(R"({"error":{"message":"upstream overloaded"}})");
    CHECK(server.category() == llm::LlmErrorCategory::ServerError);
    CHECK(std::string(server.what()) == "upstream overloaded");

    llm::LlmError auth =
        ClassifyErrorEventData(R"({"error":{"message":"invalid api key"}})");
    CHECK(auth.category() == llm::LlmErrorCategory::AuthError);
    CHECK_FALSE(auth.is_retryable());

    llm::LlmError raw = ClassifyErrorEventData("gateway exploded");
    CHECK(std::string(raw.what()) == "gateway exploded");
}

TEST_CASE("ClassifyHttpFailure / ClassifyErrorEventData: deep nesting is refused, not recursed",
          "[openai_error_mapping][invariant]") {
    // A hostile gateway answering 5xx with 64 KiB of `[` reached ~65k
    // nesting levels in nlohmann's recursive parser and overflowed the
    // stack; it must classify by status with the generic message instead.
    const std::string deep(llm::kMaxErrorBodyBytes, '[');
    const llm::LlmError http = ClassifyHttpFailure(502, deep, {});
    CHECK(http.category() == llm::LlmErrorCategory::ServerError);
    CHECK(std::string(http.what()) == "HTTP 502");

    const llm::LlmError event = ClassifyErrorEventData(deep);
    CHECK(event.category() == llm::LlmErrorCategory::ServerError);
}

TEST_CASE("ClassifyHttpFailure: status, http_status and the edge statuses",
          "[openai_error_mapping]") {
    const llm::LlmError too_large = ClassifyHttpFailure(413, "{}", {});
    CHECK(too_large.category() == llm::LlmErrorCategory::RequestError);
    CHECK(too_large.http_status() == 413);
    // 408 keeps its Retry-After: it is retried.
    const llm::LlmError timeout = ClassifyHttpFailure(408, "{}", {{"Retry-After", "3"}});
    CHECK(timeout.retry_after() == std::chrono::milliseconds{3000});
    // 501: the server does not do this; no retry changes it.
    const llm::LlmError not_implemented = ClassifyHttpFailure(501, "{}", {});
    CHECK(not_implemented.category() == llm::LlmErrorCategory::RequestError);
    CHECK_FALSE(not_implemented.is_retryable());
}

TEST_CASE("ClassifyHttpFailure: the message comes from whichever error shape the body uses",
          "[openai_error_mapping]") {
    // An empty message is no message: the status says more.
    CHECK(std::string(ClassifyHttpFailure(500, R"({"error":{"message":""}})", {}).what()) ==
          "HTTP 500");
    CHECK(std::string(ClassifyHttpFailure(400, R"({"message":"flat"})", {}).what()) == "flat");
    // FastAPI's detail, on any entry: a string, a validation list (one
    // line), or an object's message.
    CHECK(std::string(ClassifyHttpFailure(404, R"({"detail":"Not Found"})", {}).what()) ==
          "Not Found");
    CHECK(std::string(ClassifyHttpFailure(
                          422, R"({"detail":[{"loc":["body"],"msg":"field\nrequired"}]})", {})
                          .what()) == R"([{"loc":["body"],"msg":"field\nrequired"}])");
    CHECK(std::string(ClassifyHttpFailure(504, R"({"detail":{"message":"upstream timed out"}})", {})
                          .what()) == "upstream timed out");
    // The message wins over a detail beside it.
    CHECK(std::string(ClassifyHttpFailure(400, R"({"message":"m","detail":"d"})", {}).what()) == "m");
    CHECK(std::string(ClassifyHttpFailure(400, R"({"error":"bad"})", {}).what()) == "bad");
    // vLLM's older flat shape: message and a numeric code at the top level.
    CHECK(std::string(ClassifyHttpFailure(
                          400, R"({"object":"error","message":"too long","type":"BadRequestError","code":400})",
                          {})
                          .what()) == "too long");
}

TEST_CASE("ClassifyHttpFailure: retry-after-ms wins, and an unusable one falls through",
          "[openai_error_mapping]") {
    const llm::LlmError both =
        ClassifyHttpFailure(429, "{}", {{"Retry-After", "30"}, {"retry-after-ms", "1500"}});
    CHECK(both.retry_after() == std::chrono::milliseconds{1500});
    // A broken precise hint must not discard the valid coarse one beside it.
    const llm::LlmError fallback =
        ClassifyHttpFailure(429, "{}", {{"retry-after-ms", "soon"}, {"Retry-After", "7"}});
    CHECK(fallback.retry_after() == std::chrono::milliseconds{7000});
}

TEST_CASE("ClassifyHttpFailure: a recognized error code/type refines the status",
          "[openai_error_mapping][invariant]") {
    // OpenAI's exhausted quota is a 429 no wait fixes: retried max_retries
    // times with backoff, it was minutes of waiting on a billing condition.
    const llm::LlmError quota = ClassifyHttpFailure(
        429,
        R"({"error":{"message":"You exceeded your current quota","type":"insufficient_quota","code":"insufficient_quota"}})",
        {{"Retry-After", "20"}});
    // Not retried, but another model can serve the turn.
    CHECK(quota.category() == llm::LlmErrorCategory::ModelUnavailable);
    CHECK_FALSE(quota.is_retryable());
    CHECK(quota.http_status() == 429);
    CHECK_FALSE(quota.retry_after().has_value());
    CHECK(ClassifyHttpFailure(429, R"({"error":{"code":"billing_hard_limit_reached"}})", {})
              .category() == llm::LlmErrorCategory::ModelUnavailable);

    // A plain 429 rate limit stays one.
    CHECK(ClassifyHttpFailure(429, R"({"error":{"type":"requests","code":"rate_limit_exceeded"}})", {})
              .category() == llm::LlmErrorCategory::RateLimit);
    // OpenAI's 401: type invalid_request_error, code invalid_api_key -- the
    // code is the specific one.
    CHECK(ClassifyHttpFailure(
              401, R"({"error":{"type":"invalid_request_error","code":"invalid_api_key"}})", {})
              .category() == llm::LlmErrorCategory::AuthError);
    // A request/server code never overrides a retryable status: a 5xx
    // calling itself invalid_request_error is too ambiguous to stop retrying.
    CHECK(ClassifyHttpFailure(503, R"({"error":{"type":"invalid_request_error"}})", {})
              .category() == llm::LlmErrorCategory::ServerError);
    // An unknown code defers to the status.
    CHECK(ClassifyHttpFailure(503, R"({"error":{"code":"something_new"}})", {}).category() ==
          llm::LlmErrorCategory::ServerError);
}

TEST_CASE("ClassifyErrorEventData: code/type, a numeric code and the auth needles",
          "[openai_error_mapping][invariant]") {
    // Mid-stream, no status travels with the frame: the code decides.
    CHECK(ClassifyErrorEventData(R"({"error":{"message":"slow","code":"rate_limit_exceeded"}})")
              .category() == llm::LlmErrorCategory::RateLimit);
    // A context overflow must be a RequestError, or the loop's compaction
    // recovery (which requires one) never runs.
    const llm::LlmError overflow = ClassifyErrorEventData(
        R"({"error":{"message":"This model's maximum context length is 8192 tokens","type":"invalid_request_error","code":"context_length_exceeded"}})");
    CHECK(overflow.category() == llm::LlmErrorCategory::RequestError);
    CHECK(ClassifyErrorEventData(R"({"error":{"code":"insufficient_quota"}})").category() ==
          llm::LlmErrorCategory::ModelUnavailable);

    // A numeric code is the HTTP status the failure would have had (llama.cpp,
    // vLLM, OpenRouter): 429 and 5xx retry, a 400 does not.
    CHECK(ClassifyErrorEventData(R"({"error":{"message":"bad","code":400}})").category() ==
          llm::LlmErrorCategory::RequestError);
    CHECK(ClassifyErrorEventData(R"({"error":{"message":"busy","code":429}})").category() ==
          llm::LlmErrorCategory::RateLimit);
    CHECK(ClassifyErrorEventData(R"({"error":{"message":"down","code":503}})").category() ==
          llm::LlmErrorCategory::ServerError);
    // A number that is no HTTP error status says nothing; nor does a huge one.
    for (const char* code : {"0", "-400", "200", "600", "100000", "18446744073709551615"}) {
        CAPTURE(code);
        CHECK(ClassifyErrorEventData(std::string(R"({"error":{"message":"bad","code":)") + code + "}}")
                  .category() == llm::LlmErrorCategory::ServerError);
    }

    // Every auth needle, with no code to go on.
    for (const char* message : {"Unauthorized", "Invalid API key provided", "Authentication failed"}) {
        CHECK(ClassifyErrorEventData(std::string(R"({"error":{"message":")") + message + "\"}}")
                  .category() == llm::LlmErrorCategory::AuthError);
    }
}

TEST_CASE("ClassifyErrorEventData: a numeric 5xx code is not made fatal by a request type",
          "[openai_error_mapping]") {
    // Regression: in band, a recognized request type overrode the status the
    // code names, unlike ClassifyHttpFailure.
    CHECK(ClassifyErrorEventData(
              R"({"error":{"message":"x","code":503,"type":"invalid_request_error"}})")
              .category() == llm::LlmErrorCategory::ServerError);
    // A quota, rate-limit or auth token still says more than the status.
    CHECK(ClassifyErrorEventData(R"({"error":{"message":"x","code":500,"type":"rate_limit_error"}})")
              .category() == llm::LlmErrorCategory::RateLimit);
}

TEST_CASE("ClassifyErrorEventData: a blank frame still says an error happened",
          "[openai_error_mapping]") {
    // Regression: an `event: error` with empty data had an empty message.
    CHECK(std::string(ClassifyErrorEventData("").what()) == "the backend reported an error");
    CHECK(std::string(ClassifyErrorEventData(" \n").what()) == "the backend reported an error");
}

TEST_CASE("ClassifyErrorEventData: a string error reads its siblings' type and status",
          "[openai_error_mapping]") {
    // Regression: `{"error": "text"}` returned before reading a top-level
    // code, so it was always a retryable ServerError.
    const auto request = ClassifyErrorEventData(R"({"error":"bad input","code":400})");
    CHECK(request.category() == llm::LlmErrorCategory::RequestError);
    CHECK(std::string(request.what()) == "bad input");
    CHECK(ClassifyErrorEventData(R"({"error":"slow down","type":"rate_limit_error"})").category() ==
          llm::LlmErrorCategory::RateLimit);
}

TEST_CASE("the local servers' errors need no dialect", "[openai_error_mapping][invariant]") {
    // An entry that names no dialect -- every local-server entry written
    // before dialects existed -- still classifies llama.cpp's and vLLM's
    // errors: they are tolerance, not a platform's.
    using Category = llm::LlmErrorCategory;

    // llama-server's context overflow, as it sends it: a request error the
    // loop's compaction recovery acts on, mid-stream or as a 400.
    const char* overflow =
        R"({"error":{"code":400,"message":"the request exceeds the available context size, try increasing it","type":"exceed_context_size_error"}})";
    const llm::LlmError in_band = ClassifyErrorEventData(overflow);
    CHECK(in_band.category() == Category::RequestError);
    CHECK(agent::RetryPolicy::IsContextOverflow(in_band));
    CHECK(agent::RetryPolicy::IsContextOverflow(ClassifyHttpFailure(400, overflow, {})));
    // A request word never overrides a 5xx.
    CHECK(ClassifyHttpFailure(500, R"({"error":{"type":"exceed_context_size_error"}})", {})
              .category() == Category::ServerError);

    // vLLM's exception classes, in its older flat shape too.
    const llm::LlmError flat = ClassifyErrorEventData(
        R"({"object":"error","message":"too long","type":"BadRequestError","code":400})");
    CHECK(flat.category() == Category::RequestError);
    CHECK(std::string(flat.what()) == "too long");
    CHECK(ClassifyErrorEventData(R"({"error":{"type":"InternalServerError"}})").category() ==
          Category::ServerError);
}

namespace {

// Reads an `origin` as upstream detail.
class OriginDialect final : public Dialect {
public:
    void EnrichError(const nlohmann::json& error,
                     ext::provider_openai::ErrorFacts& facts) const override {
        if (error.contains("origin") && error.at("origin").is_string()) {
            facts.upstream = "origin: " + error.at("origin").get<std::string>();
        }
    }
};

}  // namespace

TEST_CASE("a dialect's upstream detail, bounded by the host", "[openai_error_mapping][dialect]") {
    OriginDialect dialect;
    // Upstream detail follows the message, on every surface.
    CHECK(std::string(ClassifyHttpFailure(502, R"({"error":{"message":"m","origin":"up"}})", {},
                                          dialect)
                          .what()) == "m (origin: up)");
    CHECK(std::string(ClassifyErrorEventData(R"({"message":"flat","origin":"up"})", dialect).what()) ==
          "flat (origin: up)");
    // {"error": "text"} reaches the dialect too: the body is all there is.
    CHECK(std::string(ClassifyErrorEventData(R"({"error":"text","origin":"up"})", dialect).what()) ==
          "text (origin: up)");

    // Whatever the dialect wrote is one line and capped: the message is the
    // host's to bound.
    const std::string huge(common::kMaxQuotedErrorBytes * 4, 'x');
    const std::string message =
        ClassifyHttpFailure(502, nlohmann::json{{"error", {{"message", "m"}, {"origin", "a\nb" + huge}}}}.dump(),
                            {}, dialect)
            .what();
    CHECK(message.find('\n') == std::string::npos);
    // Bounded as a whole, not per part: the cap plus its truncation marker.
    const std::size_t bound = common::kMaxQuotedErrorBytes + std::string(" …[truncated]").size();
    CHECK(message.size() <= bound);
    const std::string both =
        ClassifyHttpFailure(502, nlohmann::json{{"error", {{"message", huge}, {"origin", huge}}}}.dump(),
                            {}, dialect)
            .what();
    CHECK(both.size() <= bound);
    // A long server text leaves room for the detail: capped whole first,
    // the detail fell past the final cap.
    const std::string long_text =
        ClassifyHttpFailure(502, nlohmann::json{{"error", {{"message", huge}, {"origin", "up"}}}}.dump(),
                            {}, dialect)
            .what();
    CHECK(long_text.size() <= bound);
    CHECK(long_text.find("(origin: up)") != std::string::npos);
    // A text that fits beside the detail is kept whole, not marked cut.
    const std::string fits(common::kMaxQuotedErrorBytes - std::string_view(" (origin: up)").size(), 'y');
    const std::string whole =
        ClassifyHttpFailure(502, nlohmann::json{{"error", {{"message", fits}, {"origin", "up"}}}}.dump(),
                            {}, dialect)
            .what();
    CHECK(whole.find("truncated") == std::string::npos);
    CHECK(whole.size() == common::kMaxQuotedErrorBytes);
    // Bytes that are no UTF-8, from a raw frame, do not ride into the message.
    std::string raw = "bad ";
    raw += '\xff';
    raw += " frame";
    CHECK(common::ScrubUtf8(ClassifyErrorEventData(raw, dialect).what()) ==
          ClassifyErrorEventData(raw, dialect).what());
    // The server's own text is one line too.
    CHECK(std::string(ClassifyHttpFailure(500, nlohmann::json{{"error", {{"message", "line1\nline2"}}}}.dump(),
                                          {}, dialect)
                          .what()) == "line1 line2");
}

TEST_CASE("CarriesError / ClassifyInBandError: an error member on a success-shaped body",
          "[openai_error_mapping]") {
    CHECK(CarriesError(nlohmann::json::parse(R"({"error":{"message":"x"}})")));
    CHECK(CarriesError(nlohmann::json::parse(R"({"error":"x"})")));
    CHECK_FALSE(CarriesError(nlohmann::json::parse(R"({"error":null})")));
    CHECK_FALSE(CarriesError(nlohmann::json::parse(R"({"error":{}})")));
    CHECK_FALSE(CarriesError(nlohmann::json::parse(R"({"error":""})")));
    CHECK_FALSE(CarriesError(nlohmann::json::parse(R"({"choices":[]})")));

    const llm::LlmError error = ClassifyInBandError(
        nlohmann::json::parse(R"({"error":{"code":"server_error","message":"Provider disconnected"}})"));
    CHECK(error.category() == llm::LlmErrorCategory::ServerError);
    CHECK(std::string(error.what()) == "Provider disconnected");
    CHECK_FALSE(error.http_status().has_value());
    // No message: the error object itself is the best text there is.
    CHECK(std::string(ClassifyInBandError(nlohmann::json::parse(R"({"error":{"code":503}})")).what()) ==
          R"({"code":503})");
}

TEST_CASE("a model the backend does not serve is ModelUnavailable", "[openai_error_mapping]") {
    using Category = llm::LlmErrorCategory;
    // By status: a 404 is a retired or mistyped model, whatever the body.
    const llm::LlmError missing = ClassifyHttpFailure(
        404,
        R"({"error":{"message":"The model `gpt-9` does not exist","type":"invalid_request_error","code":"model_not_found"}})",
        {});
    CHECK(missing.category() == Category::ModelUnavailable);
    CHECK_FALSE(missing.is_retryable());
    CHECK(missing.http_status() == 404);
    CHECK(ClassifyHttpFailure(404, "{}", {}).category() == Category::ModelUnavailable);
    // By code or type: a gateway's 400 naming the model refines the status,
    // and so does an in-band error (OpenRouter's carry no status).
    CHECK(ClassifyHttpFailure(400, R"({"error":{"code":"model_not_found"}})", {}).category() ==
          Category::ModelUnavailable);
    CHECK(ClassifyErrorEventData(R"({"error":{"type":"not_found_error","message":"gone"}})")
              .category() == Category::ModelUnavailable);
    CHECK(ClassifyErrorEventData(R"({"object":"error","type":"NotFoundError","message":"gone"}})")
              .category() == Category::ModelUnavailable);
    // Never over a retryable status: a 503 naming it may be a model loading.
    CHECK(ClassifyHttpFailure(503, R"({"error":{"code":"model_not_found"}})", {}).category() ==
          Category::ServerError);
    CHECK(ClassifyErrorEventData(R"({"error":{"code":503,"type":"model_not_found"}})")
              .category() == Category::ServerError);
}
