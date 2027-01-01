#include "systemone_client.hpp"

#include <algorithm>
#include <cstddef>
#include <chrono>
#include <cmath>
#include <functional>
#include <random>
#include <thread>
#include <string_view>
#include <utility>
#include <vector>

#include "decision.hpp"
#include "minimal/common/logger.hpp"
#include "minimal/common/http_status.hpp"
#include "minimal/common/utf8.hpp"
#include "policy.hpp"
#include "minimal/common/policy.hpp"

namespace minimal::decision_advisor {
namespace {

using namespace std::chrono_literals;

// Statuses the loop retries -- HTTP semantics, not a tunable: TypeSafe's own
// SDK policy (408/429/5xx), of which 429 and 529-overloaded are the ones the
// docs actually predict. Minus 501: llama-server's answer for a model that is
// not a decision model, which no retry can change.
bool IsRetryableStatus(int status) {
    return status == common::kHttpRequestTimeout || status == common::kHttpTooManyRequests ||
           (common::IsServerErrorStatus(status) && status != common::kHttpNotImplemented);
}

bool IsRetryableTransport(net::HttpErrorKind kind) {
    switch (kind) {
        case net::HttpErrorKind::ConnectFailed:
        case net::HttpErrorKind::TlsHandshakeFailed:
        case net::HttpErrorKind::Timeout:
        case net::HttpErrorKind::TransferFailed:
            return true;
        case net::HttpErrorKind::Cancelled:
            return false;  // a cancel is terminal everywhere: abstain
        case net::HttpErrorKind::TlsCertificateError:
            return false;  // a bad certificate recurs on every attempt
        case net::HttpErrorKind::LocalFailure:
            return false;  // so does a request this side refuses to send
    }
    return false;
}

// Retry-After (seconds) or retry-after-ms (milliseconds), case-insensitively --
// FindHeaderCI exists precisely for callers assembling headers from a response.
// Clamped to `cap` while still a double: "inf" or "1e300" parse, and casting
// them to an integer count is undefined.
std::optional<std::chrono::milliseconds> RetryAfterOf(const net::HttpResponse& response,
                                                      std::chrono::milliseconds cap) {
    const auto clamped = [cap](double millis) -> std::optional<std::chrono::milliseconds> {
        if (!(millis >= 0.0)) return std::nullopt;  // negative, or NaN
        const double limit = static_cast<double>(cap.count());
        return std::chrono::milliseconds(static_cast<std::int64_t>(std::min(millis, limit)));
    };
    if (auto seconds = net::FindHeaderCI(response.headers, "Retry-After")) {
        try {
            const std::chrono::duration<double, std::milli> millis =
                std::chrono::duration<double>(std::stod(*seconds));
            if (auto delay = clamped(millis.count())) return delay;
        } catch (...) {
        }  // an HTTP-date or garbage value is treated as absent
    }
    if (auto millis = net::FindHeaderCI(response.headers, "retry-after-ms")) {
        try {
            return clamped(std::stod(*millis));
        } catch (...) {
        }
    }
    return std::nullopt;
}

// A [0, jitter] fraction of `delay`, subtracted (ParseSettings keeps jitter in
// [0, 1]). One engine per thread: the loop runs a handful of times per Advise,
// so there is no distribution worth sharing state for.
std::chrono::milliseconds ApplyJitter(std::chrono::milliseconds delay, double jitter) {
    if (jitter <= 0.0) return delay;
    static thread_local std::mt19937_64 engine{std::random_device{}()};
    const double fraction = std::uniform_real_distribution<double>(0.0, jitter)(engine);
    const double scaled = static_cast<double>(delay.count()) * (1.0 - fraction);
    return std::chrono::milliseconds(static_cast<int64_t>(std::max(0.0, scaled)));
}

nlohmann::json BuildBody(const Settings& settings, const nlohmann::json& state,
                         nlohmann::json questions) {
    // Identical shape for every backend (verified live): {"state", "model",
    // "questions"} with the model id VALUE carrying the backend namespace.
    for (auto it = settings.extra_questions.begin(); it != settings.extra_questions.end(); ++it) {
        questions[it.key()] = it.value();  // fan-out: same request, logged only
    }
    return nlohmann::json{{"state", state}, {"model", settings.model},
                          {"questions", std::move(questions)}};
}

// One bounded sleep: the delay asked for, clamped to the budget remaining, sliced so a cancel never waits out a backoff.
// Returns false when the caller should give up (cancelled or budget gone).
bool SleepFor(std::chrono::milliseconds delay, std::chrono::milliseconds budget_left,
              const std::function<bool()>& is_cancelled) {
    if (budget_left <= 0ms) return false;
    // A zero delay (Retry-After: 0) means retry now, not give up.
    auto remaining = std::min({delay, budget_left});
    if (remaining <= 0ms) return !is_cancelled();
    auto deadline = std::chrono::steady_clock::now() + remaining;
    for (;;) {
        if (is_cancelled()) return false;
        auto now = std::chrono::steady_clock::now();
        if (now >= deadline) return true;
        // Sliced so a cancel is noticed within the host's poll slice.
        const auto slice = std::min(common::kCancelPollSlice,
                                    std::chrono::duration_cast<std::chrono::milliseconds>(
                                        deadline - now));
        std::this_thread::sleep_for(slice);
    }
}

// A server echoing the rejected key in its 401 body must not put it in the
// log or /config.
// One pass, built anew: the text may be a whole response body, and a
// replace per occurrence moves the tail each time.
std::string MaskKey(std::string text, const std::string& api_key) {
    if (api_key.empty()) return text;
    std::size_t at = text.find(api_key);
    if (at == std::string::npos) return text;
    std::string out;
    out.reserve(text.size());
    std::size_t from = 0;
    for (; at != std::string::npos; at = text.find(api_key, from)) {
        out.append(text, from, at - from).append(kMaskedKey);
        from = at + api_key.size();
    }
    out.append(text, from, std::string::npos);
    return out;
}

// The server's own words for a refusal, when it gave any: {"error":
// {"message": ...}} (llama-server, OpenAI-shape) or {"error": "..."}, else the
// clipped body. llama-server answers a GGUF converted without Clef's decision
// head with 501 "This model is not a decision model" -- the status alone
// would not say which of the operator's knobs is wrong.
std::string ErrorDetailOf(const std::string& body, const std::string& api_key) {
    auto parsed = nlohmann::json::parse(body, nullptr, /*allow_exceptions=*/false);
    std::string detail;
    if (parsed.is_object()) {
        if (auto error = parsed.find("error"); error != parsed.end()) {
            if (error->is_string()) {
                detail = error->get<std::string>();
            } else if (error->is_object()) {
                if (auto message = error->find("message");
                    message != error->end() && message->is_string()) {
                    detail = message->get<std::string>();
                }
            }
        }
    }
    if (detail.empty()) detail = body;
    // Masked, then folded, then cut: a key across the cut would leave its
    // prefix unmatched. The text reaches log lines, the abstain reason and
    // /config rows, so no CR/LF/ESC and no byte cut mid-character -- and the
    // ellipsis is inside the bound.
    detail = common::FoldControls(MaskKey(std::move(detail), api_key));
    if (detail.size() > kMaxErrorDetailBytes) {
        detail = common::TruncateUtf8Bytes(detail, kMaxErrorDetailBytes - kEllipsis.size()) +
                 std::string(kEllipsis);
    }
    return detail;
}

// scheme://host[:port] of the endpoint, for log lines: a path, query or
// userinfo can carry a credential.
std::string OriginOf(const std::string& url) {
    const auto scheme = url.find("://");
    const std::size_t host = scheme == std::string::npos ? 0 : scheme + 3;
    // find_first_of from `host` is at or past it: the authority is never
    // negative, and an '@' is looked for inside it only.
    const std::size_t end = std::min(url.find_first_of("/?#", host), url.size());
    std::string_view authority = std::string_view(url).substr(host, end - host);
    if (const auto at = authority.rfind('@'); at != std::string_view::npos) {
        authority.remove_prefix(at + 1);
    }
    return url.substr(0, host) + std::string(authority);
}

}  // namespace

std::chrono::milliseconds BackoffFor(int attempt, const Settings& settings) {
    // Doubles until backoff_max_ms, then stays there: saturating, so no
    // attempt count can overflow and no shift cap is needed.
    std::int64_t delay = settings.backoff_initial_ms;
    for (int i = 0; i < attempt && delay < settings.backoff_max_ms; ++i) delay *= 2;
    return std::chrono::milliseconds(std::min<std::int64_t>(delay, settings.backoff_max_ms));
}

SystemOneOutcome AskSystemOne(const net::HttpClient& http, const Settings& settings,
                              const std::string& api_key, const nlohmann::json& state,
                              const nlohmann::json& questions,
                              std::function<bool()> is_cancelled) {
    SystemOneOutcome outcome;
    if (!is_cancelled) is_cancelled = [] { return false; };
    // The answers the caller acts on: every question it asked, never the
    // extra_questions merged in beside them (logged only).
    std::vector<std::string> ids;
    for (const auto& item : questions.items()) ids.push_back(item.key());

    const auto started = std::chrono::steady_clock::now();
    const auto deadline = started + std::chrono::milliseconds(settings.budget_ms);

    net::HttpRequest request;
    request.url = settings.endpoint;
    // Replace, not throw, on invalid UTF-8 (a summary cut mid-character):
    // a throw here would skip the call and its decision-log line alike.
    request.body = BuildBody(settings, state, questions)
                       .dump(-1, ' ', false, nlohmann::json::error_handler_t::replace);
    // An empty key sends no header at all -- a local llama-server started
    // without --api-key -- rather than a "Bearer " with nothing after it.
    if (!api_key.empty()) request.headers.push_back({"Authorization", "Bearer " + api_key});
    request.headers.push_back({"Content-Type", "application/json"});
    // A cancel lands mid-transfer, not only between attempts.
    request.should_abort = is_cancelled;

    const int total_attempts = settings.max_retries + 1;
    for (int attempt = 0; attempt < total_attempts; ++attempt) {
        if (is_cancelled()) {
            outcome.abstain_reason = "cancelled";
            break;
        }
        const auto budget_left = std::chrono::duration_cast<std::chrono::milliseconds>(
            deadline - std::chrono::steady_clock::now());
        if (budget_left <= 0ms) {
            outcome.abstain_reason = "budget exhausted";
            break;
        }

        // Each attempt gets the per-attempt cap or what is left of the budget,
        // whichever is less: a late attempt must not outlive budget_ms. A cap
        // that is not positive (a caller's computed one) is no cap of its
        // own -- never the transport's "0 = no timeout" -- so the budget left
        // bounds the attempt.
        const auto cap = settings.request_timeout_ms > 0
                             ? std::chrono::milliseconds(settings.request_timeout_ms)
                             : budget_left;
        request.request_timeout = std::min(cap, budget_left);
        ++outcome.attempts;
        bool transport_retryable = false;
        std::string transport_error;
        std::optional<int> status;
        std::optional<net::HttpResponse> response;
        try {
            response = http.Post(request);
        } catch (const net::HttpError& e) {
            transport_error = e.what();
            transport_retryable = IsRetryableTransport(e.kind());
        } catch (const std::exception& e) {
            transport_error = e.what();
        }

        if (!response) {
            if (is_cancelled()) {
                outcome.abstain_reason = "cancelled";
                break;
            }
            if (transport_retryable && attempt + 1 < total_attempts) {
                const auto budget_left_now = std::chrono::duration_cast<std::chrono::milliseconds>(
                    deadline - std::chrono::steady_clock::now());
                const auto backoff = ApplyJitter(BackoffFor(attempt, settings), settings.jitter);
                common::DefaultLogger().warn(
                    "decision-advisor: attempt {} to {} failed ({}); retrying",
                    attempt + 1, OriginOf(request.url), transport_error);
                if (!SleepFor(backoff, budget_left_now, is_cancelled)) {
                    outcome.abstain_reason =
                        is_cancelled() ? "cancelled" : "budget exhausted";
                    break;
                }
                continue;
            }
            outcome.abstain_reason = transport_error.empty() ? "unknown transport error"
                                                             : transport_error;
            break;
        }

        status = response->status;
        if (common::IsSuccessStatus(response->status)) {
            auto parsed = nlohmann::json::parse(response->body, nullptr,
                                                /*allow_exceptions=*/false);
            if (parsed.is_discarded()) {
                outcome.abstain_reason = "unparseable response body";
                break;
            }
            // A 2xx body that is not the expected envelope is a contract
            // violation: never retried (it would recur), never guessed at.
            auto nouls = ExtractNouls(parsed, ids);
            if (nouls == std::nullopt) {
                outcome.abstain_reason = std::string(kNoNoulAnswers);
                break;
            }
            outcome.ok = true;
            outcome.nouls = std::move(nouls);
            outcome.answer = parsed.at("answers");
            if (auto model = parsed.find("model"); model != parsed.end() && model->is_string()) {
                outcome.answered_model = model->get<std::string>();
            }
            break;
        }
        if (IsRetryableStatus(*status) && attempt + 1 < total_attempts) {
            const auto budget_left_now = std::chrono::duration_cast<std::chrono::milliseconds>(
                deadline - std::chrono::steady_clock::now());
            // retry_after_cap_ms bounds the server's header only; the policy
            // backoff has backoff_max_ms. SleepFor clamps both to the budget.
            const auto delay =
                RetryAfterOf(*response, std::chrono::milliseconds(settings.retry_after_cap_ms))
                    .value_or(ApplyJitter(BackoffFor(attempt, settings), settings.jitter));
            common::DefaultLogger().warn("decision-advisor: attempt {} got HTTP {}; retrying",
                                         attempt + 1, *status);
            if (!SleepFor(delay, budget_left_now, is_cancelled)) {
                outcome.abstain_reason = is_cancelled() ? "cancelled" : "budget exhausted";
                break;
            }
            continue;
        }
        // Non-retryable status, or retries spent: fail open with one warn line
        // (401s and 422s recur on every call -- the log line is how the
        // operator finds out the key is wrong or the rubric malformed).
        const std::string detail = ErrorDetailOf(response->body, api_key);
        common::DefaultLogger().warn(
            "decision-advisor: giving up after {} attempt(s), HTTP {} from {}{}",
            outcome.attempts, *status, OriginOf(request.url), detail.empty() ? "" : ": " + detail);
        outcome.abstain_reason = "HTTP " + std::to_string(*status);
        if (!detail.empty()) outcome.abstain_reason += " (" + detail + ")";
        break;
    }

    outcome.total = std::chrono::duration_cast<std::chrono::milliseconds>(
        std::chrono::steady_clock::now() - started);
    if (outcome.attempts == 0) {
        // Cancelled or budget spent before the first attempt fired.
        outcome.total = std::chrono::milliseconds(0);
    }
    if (!outcome.ok && outcome.abstain_reason.empty()) {
        outcome.abstain_reason = "retries exhausted";
    }
    return outcome;
}

}  // namespace minimal::decision_advisor
