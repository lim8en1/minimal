#include <catch2/catch_test_macros.hpp>

#include <limits>

#include "minimal/llm/token_accounting.hpp"

using namespace minimal::llm;

TEST_CASE("context occupancy uses only the last turn, never a running sum", "[token_accounting]") {
    TokenAccumulator acc;
    acc.RecordTurn(Usage{100, 20, 0, 0});
    acc.RecordTurn(Usage{500, 30, 0, 0});  // a later turn's input already contains prior history
    acc.RecordTurn(Usage{900, 40, 0, 0});

    CHECK(acc.last_occupancy() == 940);  // 900 + 40, NOT the sum across all three turns
}

TEST_CASE("cumulative totals are additive across turns", "[token_accounting]") {
    TokenAccumulator acc;
    acc.RecordTurn(Usage{100, 20, 0, 0});
    acc.RecordTurn(Usage{500, 30, 0, 0});

    auto totals = acc.cumulative();
    CHECK(totals.total_output_tokens == 50);
    CHECK(totals.total_input_tokens == 600);
}

TEST_CASE("a zero-usage turn contributes 0, not a crash", "[token_accounting]") {
    TokenAccumulator acc;
    acc.RecordTurn(Usage{100, 20, 0, 0});
    acc.RecordTurn(Usage{0, 0, 0, 0});

    CHECK(acc.last_occupancy() == 0);
    CHECK(acc.cumulative().total_output_tokens == 20);
}

TEST_CASE("context_occupancy is a pure function of one Usage", "[token_accounting]") {
    CHECK(context_occupancy(Usage{10, 5, 0, 0}) == 15);
}

TEST_CASE("ReportedUsage: all-zero is the proxy gap, any field is a report", "[token_accounting]") {
    CHECK_FALSE(ReportedUsage(Usage{}));
    CHECK_FALSE(ReportedUsage(Usage{0, 0, 0, 0}));
    CHECK(ReportedUsage(Usage{1, 0, 0, 0}));
    CHECK(ReportedUsage(Usage{0, 1, 0, 0}));
    CHECK(ReportedUsage(Usage{0, 0, 1, 0}));
    CHECK(ReportedUsage(Usage{0, 0, 0, 1}));
}

TEST_CASE("ForgetLast drops the last report without touching totals", "[token_accounting]") {
    // After a fold, an elision or a zero-usage round the report describes a
    // context that no longer exists; the token counter stands in for it. The
    // cumulative totals are genuinely additive quantities and stay.
    TokenAccumulator acc;
    acc.RecordTurn(Usage{100, 20, 0, 0});
    acc.ForgetLast();

    CHECK(acc.last_occupancy() == 0);
    CHECK(acc.last_reported_context() == 0);
    CHECK(acc.cumulative().total_output_tokens == 20);
    CHECK(acc.cumulative().total_input_tokens == 100);

    // A subsequent real report is the last one again.
    acc.RecordTurn(Usage{900, 40, 0, 0});
    CHECK(acc.last_occupancy() == 940);
    CHECK(acc.cumulative().total_input_tokens == 1000);
}

TEST_CASE("context occupancy counts cache tokens, which are context too", "[token_accounting]") {
    // input_tokens is the UNCACHED portion (Anthropic's convention, which
    // provider-openai's ParseUsage now normalizes to). The context served from
    // / written to the prompt cache must be added back or the status bar and
    // the compaction trigger under-count cached sessions.
    CHECK(context_occupancy(Usage{10, 5, 80, 5}) == 100);

    TokenAccumulator acc;
    acc.RecordTurn(Usage{900, 40, 800, 0});
    CHECK(acc.last_occupancy() == 1740);
}

TEST_CASE("negative usage cannot suppress the compaction trigger", "[token_accounting][invariant]") {
    // The trigger compares occupancy < threshold, so a provider reporting a
    // negative value (sentinel, misparse, hostile gateway) would silently
    // disable compaction for the whole session. Fields clamp at zero in the
    // occupancy sum; the raw fields stay untouched for the status bar.
    const Usage negative{-500, -10, -1000, -5};
    CHECK(context_occupancy(negative) == 0);

    TokenAccumulator acc;
    acc.RecordTurn(negative);
    CHECK(acc.last_occupancy() == 0);
}

TEST_CASE("request_context_tokens is what the model received, without output",
          "[token_accounting]") {
    // Output counts reasoning the next request never carries, so it is left
    // out of the display basis -- and kept in occupancy, where over-counting
    // is the safe direction for the compaction trigger.
    CHECK(request_context_tokens(Usage{10, 5, 80, 5}) == 95);
    CHECK(context_occupancy(Usage{10, 5, 80, 5}) == 100);
    CHECK(request_context_tokens(Usage{-500, 10, -1000, -5}) == 0);
}

TEST_CASE("last_reported_context is the last report, and nothing once forgotten",
          "[token_accounting]") {
    TokenAccumulator acc;
    CHECK(acc.last_reported_context() == 0);

    acc.RecordTurn(Usage{900, 40, 800, 10});
    CHECK(acc.last_reported_context() == 1710);

    // A forgotten report (resume, a compaction, a zero-usage proxy) is not
    // passed off as the backend's count of what followed.
    acc.ForgetLast();
    CHECK(acc.last_reported_context() == 0);

    acc.RecordTurn(Usage{1200, 30, 0, 0});
    CHECK(acc.last_reported_context() == 1200);
}
