#include <catch2/catch_test_macros.hpp>

#include "openai_error_mapping.hpp"
#include "../plugins/server/provider-openai/policy.hpp"

#include <string>

#include "minimal/common/policy.hpp"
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
    CHECK(ClassifyHttpFailure(404, "{}", {}).category() == llm::LlmErrorCategory::RequestError);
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
    CHECK(std::string(ClassifyHttpFailure(404, R"({"detail":"Not Found"})", {}).what()) ==
          "Not Found");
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
    CHECK(quota.category() == llm::LlmErrorCategory::RequestError);
    CHECK_FALSE(quota.is_retryable());
    CHECK(quota.http_status() == 429);
    CHECK_FALSE(quota.retry_after().has_value());
    CHECK(ClassifyHttpFailure(429, R"({"error":{"code":"billing_hard_limit_reached"}})", {})
              .category() == llm::LlmErrorCategory::RequestError);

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
    CHECK(ClassifyErrorEventData(R"({"error":{"type":"exceed_context_size_error","code":400}})")
              .category() == llm::LlmErrorCategory::RequestError);
    CHECK(ClassifyErrorEventData(R"({"error":{"code":"insufficient_quota"}})").category() ==
          llm::LlmErrorCategory::RequestError);

    // llama.cpp / vLLM / OpenRouter: a numeric code is the status it stands for.
    CHECK(ClassifyErrorEventData(R"({"error":{"message":"busy","code":429}})").category() ==
          llm::LlmErrorCategory::RateLimit);
    CHECK(ClassifyErrorEventData(R"({"error":{"message":"bad gateway","code":502}})").category() ==
          llm::LlmErrorCategory::ServerError);
    CHECK(ClassifyErrorEventData(R"({"error":{"message":"bad","code":400}})").category() ==
          llm::LlmErrorCategory::RequestError);

    // Every auth needle, with no code to go on.
    for (const char* message : {"Unauthorized", "Invalid API key provided", "Authentication failed"}) {
        CHECK(ClassifyErrorEventData(std::string(R"({"error":{"message":")") + message + "\"}}")
                  .category() == llm::LlmErrorCategory::AuthError);
    }
}

TEST_CASE("OpenRouter's upstream detail rides the message, bounded",
          "[openai_error_mapping][invariant]") {
    // OpenRouter's own message is often only "Provider returned error"; the
    // cause is in error.metadata. Dropped, the user could not tell a dead
    // provider from a bad request.
    const llm::LlmError error = ClassifyHttpFailure(
        502,
        R"({"error":{"code":502,"message":"Provider returned error","metadata":{"provider_name":"Chutes","raw":"{\"detail\":\"model overloaded\"}"}}})",
        {});
    const std::string message = error.what();
    CHECK(message.find("Provider returned error") == 0);
    CHECK(message.find("provider: Chutes") != std::string::npos);
    CHECK(message.find(R"(upstream: {"detail":"model overloaded"})") != std::string::npos);

    // A raw object is quoted as JSON, on one line.
    const llm::LlmError object_raw = ClassifyErrorEventData(
        R"({"error":{"message":"m","metadata":{"raw":{"error":"a\nb"}}}})");
    CHECK(std::string(object_raw.what()).find(R"(upstream: {"error":"a\nb"})") != std::string::npos);

    // Bounded: a whole upstream body does not ride into a one-line notice.
    const std::string huge(provider_openai::kMaxUpstreamErrorBytes * 4, 'x');
    const llm::LlmError capped = ClassifyHttpFailure(
        500, R"({"error":{"message":"m","metadata":{"raw":")" + huge + "\"}}}", {});
    const std::string capped_message = capped.what();
    CHECK(capped_message.find("…[truncated]") != std::string::npos);
    CHECK(capped_message.size() < provider_openai::kMaxUpstreamErrorBytes + 100);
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
