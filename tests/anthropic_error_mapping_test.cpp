#include <catch2/catch_test_macros.hpp>

#include <string>

#include "anthropic_error_mapping.hpp"
#include "minimal/common/policy.hpp"
#include "minimal/llm/json_policy.hpp"

#include <nlohmann/json.hpp>

using namespace minimal;
using namespace minimal::provider_anthropic;

TEST_CASE("ClassifyHttpFailure: classifies by the body's own error.type", "[anthropic_error]") {
    const auto error = ClassifyHttpFailure(
        529, R"({"type":"error","error":{"type":"overloaded_error","message":"Overloaded"}})", {});
    CHECK(error.category() == llm::LlmErrorCategory::ServerError);
    CHECK(std::string(error.what()) == "Overloaded");
    CHECK(error.http_status() == 529);
}

TEST_CASE("ClassifyHttpFailure: rate_limit_error is retryable", "[anthropic_error]") {
    const auto error = ClassifyHttpFailure(
        429, R"({"type":"error","error":{"type":"rate_limit_error","message":"slow down"}})", {});
    CHECK(error.category() == llm::LlmErrorCategory::RateLimit);
    CHECK(error.is_retryable());
}

TEST_CASE("ClassifyHttpFailure: authentication_error is not retryable", "[anthropic_error]") {
    const auto error = ClassifyHttpFailure(
        401, R"({"type":"error","error":{"type":"authentication_error","message":"bad key"}})",
        {});
    CHECK(error.category() == llm::LlmErrorCategory::AuthError);
    CHECK_FALSE(error.is_retryable());
}

TEST_CASE("ClassifyHttpFailure: invalid_request_error is not retryable", "[anthropic_error]") {
    const auto error = ClassifyHttpFailure(
        400,
        R"({"type":"error","error":{"type":"invalid_request_error","message":"bad shape"}})", {});
    CHECK(error.category() == llm::LlmErrorCategory::RequestError);
    CHECK_FALSE(error.is_retryable());
}

TEST_CASE("ClassifyHttpFailure: a request or server type never overrides the status",
          "[anthropic_error]") {
    // Regression: a recognized request type made a 5xx fatal, against the
    // comment's "retryable 408/429/5xx stay retryable either way".
    const auto server = ClassifyHttpFailure(
        503, R"({"type":"error","error":{"type":"invalid_request_error","message":"odd"}})", {});
    CHECK(server.category() == llm::LlmErrorCategory::ServerError);
    CHECK(server.is_retryable());
    const auto request = ClassifyHttpFailure(
        400, R"({"type":"error","error":{"type":"overloaded_error","message":"odd"}})", {});
    CHECK(request.category() == llm::LlmErrorCategory::RequestError);
    // A rate-limit or auth type is the more specific reading of any status.
    const auto limited = ClassifyHttpFailure(
        400, R"({"type":"error","error":{"type":"rate_limit_error","message":"slow"}})", {});
    CHECK(limited.category() == llm::LlmErrorCategory::RateLimit);
    const auto auth = ClassifyHttpFailure(
        500, R"({"type":"error","error":{"type":"permission_error","message":"no"}})", {});
    CHECK(auth.category() == llm::LlmErrorCategory::AuthError);
}

TEST_CASE("ClassifyHttpFailure: falls back to status-code classification when the body isn't "
         "the expected JSON shape",
         "[anthropic_error]") {
    const auto rate_limited = ClassifyHttpFailure(429, "not json", {});
    CHECK(rate_limited.category() == llm::LlmErrorCategory::RateLimit);

    const auto server_error = ClassifyHttpFailure(503, "{}", {});
    CHECK(server_error.category() == llm::LlmErrorCategory::ServerError);

    const auto auth_error = ClassifyHttpFailure(403, "", {});
    CHECK(auth_error.category() == llm::LlmErrorCategory::AuthError);
}

TEST_CASE("ClassifyHttpFailure: Retry-After header, seconds only", "[anthropic_error]") {
    const auto error = ClassifyHttpFailure(
        429, R"({"type":"error","error":{"type":"rate_limit_error","message":"slow down"}})",
        {{"Retry-After", "30"}});
    REQUIRE(error.retry_after().has_value());
    CHECK(error.retry_after()->count() == 30000);
}

TEST_CASE("ClassifyHttpFailure: a hostile Retry-After value leaves the hint unset",
         "[anthropic_error]") {
    const auto error = ClassifyHttpFailure(429, "{}", {{"Retry-After", "not-a-number"}});
    CHECK_FALSE(error.retry_after().has_value());

    const auto negative = ClassifyHttpFailure(429, "{}", {{"Retry-After", "-5"}});
    CHECK_FALSE(negative.retry_after().has_value());

    // Refused by the cap, not overflowed on the way to milliseconds.
    const auto huge = ClassifyHttpFailure(429, "{}", {{"Retry-After", "9223372036854775807"}});
    CHECK_FALSE(huge.retry_after().has_value());
}

TEST_CASE("ClassifyHttpFailure: a long message is cut on a character boundary",
          "[anthropic_error]") {
    std::string message(minimal::common::kMaxQuotedErrorBytes - 1, 'x');
    message += "\xc3\xa9tail";
    const nlohmann::json body{{"error", {{"type", "invalid_request_error"}, {"message", message}}}};
    const std::string what = ClassifyHttpFailure(400, body.dump(), {}).what();
    CHECK(what.find("\xc3 ") == std::string::npos);
    CHECK(what.find("x …[truncated]") != std::string::npos);
}

TEST_CASE("ClassifyErrorEventData: an event: error SSE frame", "[anthropic_error]") {
    const auto error = ClassifyErrorEventData(
        R"({"type":"error","error":{"type":"overloaded_error","message":"Overloaded"}})");
    CHECK(error.category() == llm::LlmErrorCategory::ServerError);
    CHECK(std::string(error.what()) == "Overloaded");
}

TEST_CASE("ClassifyErrorEventData: non-JSON data falls back to ServerError with the raw text",
         "[anthropic_error]") {
    const auto error = ClassifyErrorEventData("something went wrong");
    CHECK(error.category() == llm::LlmErrorCategory::ServerError);
    CHECK(std::string(error.what()) == "something went wrong");
}

TEST_CASE("ClassifyTransportFailure: a transient kind maps to retryable Transport",
          "[anthropic_error]") {
    for (const auto kind : {net::HttpErrorKind::ConnectFailed, net::HttpErrorKind::TlsHandshakeFailed,
                            net::HttpErrorKind::Timeout, net::HttpErrorKind::TransferFailed}) {
        const auto error = ClassifyTransportFailure(net::HttpError(kind, "connection refused"));
        CHECK(error.category() == llm::LlmErrorCategory::Transport);
        CHECK(error.is_retryable());
        CHECK(std::string(error.what()) == "connection refused");
    }
}

TEST_CASE("ClassifyTransportFailure: a certificate or local failure is not retried, and says so",
          "[anthropic_error]") {
    const auto tls = ClassifyTransportFailure(net::HttpError(
        net::HttpErrorKind::TlsCertificateError,
        "TLS certificate verification failed: SSL peer certificate or SSH remote key was not OK"));
    CHECK(tls.category() == llm::LlmErrorCategory::RequestError);
    CHECK_FALSE(tls.is_retryable());
    CHECK(std::string(tls.what()) ==
          "TLS certificate verification failed: SSL peer certificate or SSH remote key was not OK "
          "(not retried: it fails the same way on every attempt)");

    const auto local = ClassifyTransportFailure(
        net::HttpError(net::HttpErrorKind::LocalFailure, "response body exceeded 64 MiB; refusing to buffer it"));
    CHECK(local.category() == llm::LlmErrorCategory::RequestError);
    CHECK_FALSE(local.is_retryable());
    CHECK(std::string(local.what()) ==
          "response body exceeded 64 MiB; refusing to buffer it "
          "(not retried: it fails the same way on every attempt)");
}

TEST_CASE("ClassifyHttpFailure: a body nested past the depth limit is not parsed",
          "[anthropic_error]") {
    // A recognized error.type beside a deep pad: parsed, it would override the
    // status; refused unparsed, the status decides.
    std::string pad(llm::kMaxJsonDepth + 1, '[');
    pad += std::string(llm::kMaxJsonDepth + 1, ']');
    const std::string body = R"({"type":"error","error":{"type":"rate_limit_error",)"
                             R"("message":"slow down","pad":)" + pad + "}}";
    const auto error = ClassifyHttpFailure(500, body, {});
    CHECK(error.category() == llm::LlmErrorCategory::ServerError);
    CHECK(std::string(error.what()) == "HTTP 500");

    const auto frame = ClassifyErrorEventData(body);
    CHECK(frame.category() == llm::LlmErrorCategory::ServerError);
}

TEST_CASE("ClassifyErrorEventData: a null message keeps the error's type", "[anthropic_error]") {
    // Regression: value() threw on the null, and an invalid_request_error
    // fell back to a retried ServerError.
    const auto error = ClassifyErrorEventData(
        R"({"type":"error","error":{"type":"invalid_request_error","message":null}})");
    CHECK(error.category() == llm::LlmErrorCategory::RequestError);
}

TEST_CASE("ClassifyHttpFailure: 501 is not retried", "[anthropic_error]") {
    CHECK(ClassifyHttpFailure(501, "not implemented", {}).category() ==
          llm::LlmErrorCategory::RequestError);
    CHECK(ClassifyHttpFailure(502, "bad gateway", {}).category() ==
          llm::LlmErrorCategory::ServerError);
}

TEST_CASE("a model the backend does not serve is ModelUnavailable", "[anthropic_error]") {
    const auto missing = ClassifyHttpFailure(
        404, R"({"type":"error","error":{"type":"not_found_error","message":"model: claude-x"}})",
        {});
    CHECK(missing.category() == llm::LlmErrorCategory::ModelUnavailable);
    CHECK_FALSE(missing.is_retryable());
    CHECK(missing.http_status() == 404);
    // The status alone says it; a streamed frame says it by its type.
    CHECK(ClassifyHttpFailure(404, "not found", {}).category() ==
          llm::LlmErrorCategory::ModelUnavailable);
    CHECK(ClassifyErrorEventData(R"({"type":"error","error":{"type":"not_found_error","message":"gone"}})")
              .category() == llm::LlmErrorCategory::ModelUnavailable);
    // A gateway's 400 naming it is refined; a retryable status never is.
    CHECK(ClassifyHttpFailure(
              400, R"({"type":"error","error":{"type":"not_found_error","message":"gone"}})", {})
              .category() == llm::LlmErrorCategory::ModelUnavailable);
    CHECK(ClassifyHttpFailure(
              529, R"({"type":"error","error":{"type":"not_found_error","message":"odd"}})", {})
              .category() == llm::LlmErrorCategory::ServerError);
}
