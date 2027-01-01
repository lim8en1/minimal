#pragma once

#include <chrono>
#include <functional>
#include <map>
#include <optional>
#include <string>
#include <string_view>

#include <nlohmann/json.hpp>

#include "decision.hpp"
#include "minimal/net/http_client.hpp"

#include "settings.hpp"

namespace minimal::decision_advisor {

// The outcome of one AskSystemOne call, after retries. `answer`/`nouls` are set
// exactly when the endpoint answered 2xx with a parseable envelope; every
// other terminal condition -- budget exhausted, retries spent, cancel,
// non-retryable status, unparseable body -- is `abstain` with a reason for
// the log line. There is no error outcome that blocks the caller: a judge
// that cannot answer costs one human prompt, never the turn (the hooks
// fail-open posture).
struct SystemOneOutcome {
    bool ok = false;
    nlohmann::json answer;      // the verbatim answers map (present when ok)
    // p(yes) of every question asked, from the same ExtractNouls call that
    // validated the envelope (set exactly when ok).
    std::optional<std::map<std::string, double>> nouls;
    std::string answered_model;  // the response's model field, when present
    std::string abstain_reason;  // when !ok
    int attempts = 0;
    std::chrono::milliseconds total{0};
};

// Why a 2xx answer was refused: not every question came back as a Noul.
inline constexpr std::string_view kNoNoulAnswers = "response lacks a noul answer to a question";

// Asks one systemone question set -- `questions`, each a Noul, plus
// settings.extra_questions -- about `state`, and returns the envelope with
// p(yes) of every one of `questions` (what ResolveHazards reads).
//
// Retry/budget loop, shaped after TypeSafe's own SDK RetryPolicy (their
// defaults: max_retries 2, backoff 500ms doubling to 5s, jitter 0.25, retry
// 408/429/5xx + connection/timeout errors, honor Retry-After up to a cap):
//
//   retryable     408, 429, 500..599 but 501; HttpError{ConnectFailed,
//                 TlsHandshakeFailed, Timeout, TransferFailed}
//   non-retryable 401, 422, 501, any other status, unparseable body
//   abort         is_cancelled() (checked before every attempt and during
//                 every backoff sleep, in slices) or budget exhausted
//
// `budget` bounds attempts AND backoffs combined and is authoritative; a
// Retry-After header is clamped to settings.retry_after_cap_ms and the sleep
// to the budget remaining, so no server header can stretch one call past the
// budget. `jitter` 0 makes the delays deterministic (tests).
SystemOneOutcome AskSystemOne(const net::HttpClient& http, const Settings& settings,
                              const std::string& api_key, const nlohmann::json& state,
                              const nlohmann::json& questions,
                              std::function<bool()> is_cancelled);

// The policy delay before retry `attempt + 1`, before jitter: backoff_initial_ms
// doubled per attempt, saturating at backoff_max_ms.
std::chrono::milliseconds BackoffFor(int attempt, const Settings& settings);

}  // namespace minimal::decision_advisor
