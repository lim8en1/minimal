// cost-view's TotalsFeed (compiled in directly, the bundled-plugin pattern)
// against a scripted stream: pushes fill a per-session cache, an uncached
// focus is seeded once, a dead stream degrades to stale-marked figures and
// fallback polling, and teardown stays bounded.
//
// The feed runs a real worker thread; assertions spin on Render() with a
// deadline (the checklist-view test's WaitFor) rather than sleeping.

#include <algorithm>
#include <atomic>
#include <chrono>
#include <condition_variable>
#include <deque>
#include <map>
#include <mutex>
#include <set>
#include <stdexcept>
#include <string>
#include <thread>
#include <vector>

#include <catch2/catch_test_macros.hpp>

#include <nlohmann/json.hpp>

#include "cost_view_format.hpp"
#include "totals_feed.hpp"
#include "minimal/v1/session_service.pb.h"

using namespace std::chrono_literals;
using minimal::client::cost_view::kStaleSuffix;
using minimal::client::cost_view::TotalsFeed;
using minimal::client::cost_view::TotalsField;
namespace plugins = minimal::client::plugins;

namespace {

template <typename Pred>
bool WaitFor(Pred&& pred, std::chrono::milliseconds timeout = 3000ms) {
    const auto start = std::chrono::steady_clock::now();
    while (std::chrono::steady_clock::now() - start < timeout) {
        if (pred()) return true;
        std::this_thread::sleep_for(1ms);
    }
    return pred();
}

std::string TotalsPush(const std::string& session_id, double cost) {
    return nlohmann::json{{"type", "totals"},
                          {"session_id", session_id},
                          {"turns", 1},
                          {"total_cost_known", true},
                          {"total_cost", cost},
                          {"models", nlohmann::json::array({{{"input_tokens", 1'000},
                                                             {"output_tokens", 2'000}}})}}
        .dump();
}

// A scripted cost-tracker: PluginSubscribe delivers queued pushes, and a
// heartbeat every 10 ms while idle (the server hub's contract, which is what
// lets the subscriber stop). PluginCall answers "totals" from a per-session
// table; a missing session is the server's refusal (nullopt).
class StreamApi final : public plugins::ClientApi {
public:
    std::optional<MessagePage> GetMessages(const std::string&, std::optional<std::int64_t>,
                                           int) override {
        return std::nullopt;
    }

    std::optional<std::string> PluginCall(const std::string&, const std::string&,
                                          const std::string& payload) override {
        std::lock_guard<std::mutex> lock(mtx_);
        const auto session_id = nlohmann::json::parse(payload).value("session_id", "");
        ++calls_[session_id];
        if (throw_) throw std::runtime_error("seam bug");
        const auto it = totals_.find(session_id);
        if (it == totals_.end()) return std::nullopt;
        return it->second;
    }

    std::optional<minimal::v1::ListModelsResponse> ListModels(bool, std::string*) override {
        return std::nullopt;
    }
    std::optional<minimal::v1::ListAgentPresetsResponse> ListAgentPresets(std::string*) override {
        return std::nullopt;
    }
    std::optional<minimal::v1::ListSessionsResponse> ListSessions(const SessionQuery&,
                                                                  std::string*) override {
        return std::nullopt;
    }
    bool DeleteSession(const std::string&, std::string*) override { return false; }
    minimal::client::SubscribeOutcome PluginSubscribe(
        const std::string&, const std::string&, const std::string&,
        const std::function<bool(const std::string&)>& on_payload) override {
        std::unique_lock<std::mutex> lock(mtx_);
        ++subscribes_;
        if (throw_) throw std::runtime_error("seam bug");
        if (refuse_) return minimal::client::SubscribeOutcome::kError;
        for (;;) {
            cv_.wait_for(lock, 10ms, [this] { return end_ || !queue_.empty(); });
            if (end_) {
                end_ = false;
                return minimal::client::SubscribeOutcome::kError;
            }
            std::string payload = R"({"type":"heartbeat"})";
            if (!queue_.empty()) {
                payload = std::move(queue_.front());
                queue_.pop_front();
            }
            lock.unlock();
            const bool keep = on_payload(payload);
            lock.lock();
            if (!keep) return minimal::client::SubscribeOutcome::kCancelled;
        }
    }

    void Push(std::string payload) {
        {
            std::lock_guard<std::mutex> lock(mtx_);
            queue_.push_back(std::move(payload));
        }
        cv_.notify_all();
    }
    void EndStream() {
        {
            std::lock_guard<std::mutex> lock(mtx_);
            end_ = true;
        }
        cv_.notify_all();
    }
    void SetThrow(bool value) {
        std::lock_guard<std::mutex> lock(mtx_);
        throw_ = value;
    }
    void SetRefuse(bool refuse) {
        std::lock_guard<std::mutex> lock(mtx_);
        refuse_ = refuse;
    }
    void SetTotals(const std::string& session_id, std::string body) {
        std::lock_guard<std::mutex> lock(mtx_);
        totals_[session_id] = std::move(body);
    }
    int Calls(const std::string& session_id) {
        std::lock_guard<std::mutex> lock(mtx_);
        return calls_[session_id];
    }
    int Subscribes() {
        std::lock_guard<std::mutex> lock(mtx_);
        return subscribes_;
    }

private:
    std::mutex mtx_;
    std::condition_variable cv_;
    std::deque<std::string> queue_;
    bool end_ = false;
    bool refuse_ = false;
    bool throw_ = false;
    int subscribes_ = 0;
    std::map<std::string, std::string> totals_;
    std::map<std::string, int> calls_;
};

constexpr TotalsFeed::Timing kFastTiming{20ms, 100ms};

}  // namespace

TEST_CASE("pushes fill a per-session cache; a switch to a cached session renders at once",
          "[cost_view]") {
    StreamApi api;
    TotalsFeed feed(&api, kFastTiming);
    api.Push(TotalsPush("s2", 2.0));
    api.Push(TotalsPush("s1", 1.0));

    REQUIRE(WaitFor([&] { return !feed.Render("s1", TotalsField::kCost).empty(); }));
    CHECK(feed.Render("s1", TotalsField::kCost) == "$1.00");
    CHECK(feed.Render("s1", TotalsField::kTokenDetail) == "i 1k · o 2k");
    // The tab switch: no blank frame, no fetch to wait on.
    CHECK(feed.Render("s2", TotalsField::kCost) == "$2.00");
}

TEST_CASE("a turns:0 push clears the session's figures", "[cost_view]") {
    StreamApi api;
    TotalsFeed feed(&api, kFastTiming);
    api.Push(TotalsPush("s1", 1.0));
    REQUIRE(WaitFor([&] { return !feed.Render("s1", TotalsField::kCost).empty(); }));

    api.Push(R"({"type":"totals","session_id":"s1","turns":0})");
    CHECK(WaitFor([&] { return feed.Render("s1", TotalsField::kCost).empty(); }));
}

TEST_CASE("an uncached focused session is seeded with exactly one call", "[cost_view]") {
    StreamApi api;
    api.SetTotals("s3", TotalsPush("s3", 3.0));
    // A failed seed's first retry is a poll interval away: past this test.
    TotalsFeed feed(&api, TotalsFeed::Timing{1s, 100ms});

    REQUIRE(WaitFor([&] { return !feed.Render("s3", TotalsField::kCost).empty(); }));
    CHECK(feed.Render("s3", TotalsField::kCost) == "$3.00");
    std::this_thread::sleep_for(100ms);   // ~10 heartbeats
    CHECK(api.Calls("s3") == 1);

    // A session with nothing recorded (the server refuses) is not re-asked
    // on every heartbeat either.
    CHECK(feed.Render("empty", TotalsField::kCost).empty());
    REQUIRE(WaitFor([&] { return api.Calls("empty") == 1; }));
    std::this_thread::sleep_for(100ms);
    CHECK(api.Calls("empty") == 1);
}

// The server's refusal ("nothing recorded") and a failed call look alike: a
// seed that got no answer is asked again, so a transient failure heals.
TEST_CASE("a failed seed is retried, not kept as \"nothing recorded\"", "[cost_view]") {
    StreamApi api;
    TotalsFeed feed(&api, kFastTiming);
    CHECK(feed.Render("s4", TotalsField::kCost).empty());
    REQUIRE(WaitFor([&] { return api.Calls("s4") >= 1; }));
    api.SetTotals("s4", TotalsPush("s4", 4.0));
    CHECK(WaitFor([&] { return feed.Render("s4", TotalsField::kCost) == "$4.00"; }));
}

// SDK feed policy: consecutive stream failures double the fallback period
// and failed polls the poll wait. Without it, this second would hold ~10
// subscribes and ~50 calls.
TEST_CASE("a server without cost-tracker is not hammered", "[cost_view]") {
    StreamApi api;
    api.SetRefuse(true);
    TotalsFeed feed(&api, TotalsFeed::Timing{20ms, 100ms, 400ms});
    feed.SetFocus("s1");   // nothing recorded: every poll fails
    std::this_thread::sleep_for(1s);
    CHECK(api.Subscribes() <= 5);
    CHECK(api.Calls("s1") <= 25);
    CHECK(api.Calls("s1") >= 1);
}

TEST_CASE("a seam that throws costs the feed its answers, not the client", "[cost_view][regression]") {
    // Review: an escape from PluginSubscribe/PluginCall ended the worker
    // thread, uncaught: std::terminate.
    StreamApi api;
    api.SetThrow(true);
    TotalsFeed feed(&api, kFastTiming);
    feed.SetFocus("s1");
    REQUIRE(WaitFor([&] { return api.Subscribes() >= 2 && api.Calls("s1") >= 1; }));
    api.SetThrow(false);
    api.SetTotals("s1", TotalsPush("s1", 1.0));
    CHECK(WaitFor([&] { return feed.Render("s1", TotalsField::kCost) == "$1.00"; }));
}

TEST_CASE("a dead stream marks figures stale, polls, and resubscribes", "[cost_view]") {
    StreamApi api;
    TotalsFeed feed(&api, kFastTiming);
    api.Push(TotalsPush("s1", 1.0));
    REQUIRE(WaitFor([&] { return !feed.Render("s1", TotalsField::kCost).empty(); }));

    // The server goes away; its "totals" call fails too: last-known, marked.
    api.EndStream();
    const std::string stale = std::string("$1.00") + kStaleSuffix;
    REQUIRE(WaitFor([&] { return feed.Render("s1", TotalsField::kCost) == stale; }));

    // The fallback poll recovers the figure (and clears the mark)...
    api.SetTotals("s1", TotalsPush("s1", 1.5));
    CHECK(WaitFor(
        [&] { return feed.Render("s1", TotalsField::kCost) == "$1.50"; }));
    // ...and the stream is retried once the fallback period is over.
    CHECK(WaitFor([&] { return api.Subscribes() >= 2; }));
}

TEST_CASE("a live stream's server coming back is re-subscribed at once, not a period later",
          "[cost_view][regression]") {
    // Regression: after a reconnect the stream was taken again only once the
    // whole fallback period (30 s, doubling) had passed; until then other
    // sessions' pushes were lost and only the focused one was polled.
    StreamApi api;
    TotalsFeed feed(&api, TotalsFeed::Timing{10ms, 60s, 60s});
    api.Push(TotalsPush("s1", 1.0));
    REQUIRE(WaitFor([&] { return feed.Render("s1", TotalsField::kCost) == "$1.00"; }));

    // The server dies: its "totals" call fails too.
    api.EndStream();
    const std::string stale = std::string("$1.00") + kStaleSuffix;
    REQUIRE(WaitFor([&] { return feed.Render("s1", TotalsField::kCost) == stale; }));
    REQUIRE(WaitFor([&] { return api.Calls("s1") >= 2; }));   // a poll that failed
    CHECK(api.Subscribes() == 1);

    // Back (the client reconnected): the poll answers, and the stream is
    // taken again -- its pushes are fresh figures for any session.
    api.SetTotals("s1", TotalsPush("s1", 1.5));
    CHECK(WaitFor([&] { return api.Subscribes() == 2; }));
    api.Push(TotalsPush("s2", 2.0));
    CHECK(WaitFor([&] { return feed.Render("s2", TotalsField::kCost) == "$2.00"; }));
    CHECK(feed.Render("s1", TotalsField::kCost) == "$1.50");
}

TEST_CASE("a server that answers all along is not re-subscribed in a loop", "[cost_view]") {
    // The stream ended but every poll answers: nothing says the server went
    // and came back, so the fallback period is waited out.
    StreamApi api;
    api.SetTotals("s1", TotalsPush("s1", 1.0));
    TotalsFeed feed(&api, TotalsFeed::Timing{10ms, 60s, 60s});
    feed.SetFocus("s1");
    // The seed follows the stream's first payload: a live stream is lost.
    REQUIRE(WaitFor([&] { return api.Calls("s1") == 1; }));
    api.EndStream();
    REQUIRE(WaitFor([&] { return api.Calls("s1") >= 5; }));   // polls, answered
    CHECK(api.Subscribes() == 1);
}

TEST_CASE("shutdown stops the re-subscribing", "[cost_view]") {
    StreamApi api;
    api.SetRefuse(true);   // every subscribe fails: the feed keeps retrying
    {
        TotalsFeed feed(&api, TotalsFeed::Timing{5ms, 10ms, 20ms});
        feed.SetFocus("s1");
        REQUIRE(WaitFor([&] { return api.Subscribes() >= 3; }));
    }
    const int at_shutdown = api.Subscribes();
    std::this_thread::sleep_for(100ms);   // several retry periods
    CHECK(api.Subscribes() == at_shutdown);
}

TEST_CASE("a failed seed keeps the last good figures, marked stale", "[cost_view]") {
    StreamApi api;
    TotalsFeed feed(&api, kFastTiming);
    api.Push(TotalsPush("s1", 1.0));
    REQUIRE(WaitFor([&] { return !feed.Render("s1", TotalsField::kCost).empty(); }));

    // The stream drops and comes back; the server still cannot answer
    // "totals", so the resubscribed stream's seed fails.
    api.EndStream();
    const std::string stale = std::string("$1.00") + kStaleSuffix;
    REQUIRE(WaitFor([&] { return feed.Render("s1", TotalsField::kCost) == stale; }));
    REQUIRE(WaitFor([&] { return api.Subscribes() >= 2; }));
    std::this_thread::sleep_for(100ms);   // heartbeats on the new stream: seeds that fail
    CHECK(feed.Render("s1", TotalsField::kCost) == stale);
}

TEST_CASE("a stream that comes back drops the seed backoff the outage earned", "[cost_view]") {
    // Failed seeds on a stream whose server cannot answer "totals" back off
    // toward max_fallback_period; a healed server's new stream must not wait
    // that out with the figures still marked stale.
    StreamApi api;
    TotalsFeed feed(&api, TotalsFeed::Timing{20ms, 100ms, 5000ms});
    api.Push(TotalsPush("s1", 1.0));
    REQUIRE(WaitFor([&] { return !feed.Render("s1", TotalsField::kCost).empty(); }));
    api.EndStream();
    const std::string stale = std::string("$1.00") + kStaleSuffix;
    REQUIRE(WaitFor([&] { return feed.Render("s1", TotalsField::kCost) == stale; }));
    REQUIRE(WaitFor([&] { return api.Subscribes() >= 2; }));
    std::this_thread::sleep_for(1500ms);   // failing seeds: the backoff passes a second

    api.EndStream();
    REQUIRE(WaitFor([&] { return api.Subscribes() >= 3; }));
    api.SetTotals("s1", TotalsPush("s1", 1.5));   // healed
    CHECK(WaitFor([&] { return feed.Render("s1", TotalsField::kCost) == "$1.50"; }, 400ms));
}

TEST_CASE("a totals body without a turn count keeps the figures, marked stale",
          "[cost_view]") {
    StreamApi api;
    TotalsFeed feed(&api, kFastTiming);
    api.Push(TotalsPush("s1", 1.0));
    REQUIRE(WaitFor([&] { return !feed.Render("s1", TotalsField::kCost).empty(); }));
    api.Push(R"({"type":"totals","session_id":"s1","total_cost_known":true,"total_cost":9})");
    const std::string stale = std::string("$1.00") + kStaleSuffix;
    CHECK(WaitFor([&] { return feed.Render("s1", TotalsField::kCost) == stale; }));
}

TEST_CASE("a malformed totals push keeps the figures, marked stale", "[cost_view]") {
    StreamApi api;
    TotalsFeed feed(&api, kFastTiming);
    api.Push(TotalsPush("s1", 1.0));
    REQUIRE(WaitFor([&] { return !feed.Render("s1", TotalsField::kCost).empty(); }));

    api.Push(R"({"type":"totals","session_id":"s1","turns":"many"})");
    const std::string stale = std::string("$1.00") + kStaleSuffix;
    CHECK(WaitFor([&] { return feed.Render("s1", TotalsField::kCost) == stale; }));
    std::this_thread::sleep_for(50ms);
    CHECK(feed.Render("s1", TotalsField::kCost) == stale);
}

TEST_CASE("a server without the stream still fills through polling", "[cost_view]") {
    StreamApi api;
    api.SetRefuse(true);
    api.SetTotals("s1", TotalsPush("s1", 1.0));
    TotalsFeed feed(&api, kFastTiming);
    CHECK(WaitFor(
        [&] { return feed.Render("s1", TotalsField::kCost) == "$1.00"; }));
}

TEST_CASE("a closed tab's figures are forgotten, the focused one's kept", "[cost_view]") {
    StreamApi api;
    TotalsFeed feed(&api, kFastTiming);
    api.Push(TotalsPush("s2", 2.0));
    api.Push(TotalsPush("s1", 1.0));
    REQUIRE(WaitFor([&] { return !feed.Render("s1", TotalsField::kCost).empty(); }));
    REQUIRE(WaitFor([&] { return !feed.Render("s2", TotalsField::kCost).empty(); }));
    feed.SetFocus("s1");
    feed.Forget("s2");
    feed.Forget("s1");   // focused: kept
    CHECK(feed.Render("s2", TotalsField::kCost).empty());
    feed.SetFocus("s1");
    CHECK_FALSE(feed.Render("s1", TotalsField::kCost).empty());
}

TEST_CASE("teardown is bounded by the stream's heartbeat", "[cost_view]") {
    StreamApi api;
    const auto start = std::chrono::steady_clock::now();
    {
        TotalsFeed feed(&api, kFastTiming);
        feed.SetFocus("s1");   // starts the worker
        REQUIRE(WaitFor([&] { return api.Subscribes() == 1; }));
    }
    CHECK(std::chrono::steady_clock::now() - start < 1s);
}

TEST_CASE("the feed subscribes only once a session is focused", "[cost_view]") {
    // Regression (cold start): every TUI start opened the totals stream and
    // its worker at plugin load, before any session existed to show.
    StreamApi api;
    TotalsFeed feed(&api, kFastTiming);
    CHECK(feed.Render("", TotalsField::kCost).empty());   // the empty app's frame
    feed.SetFocus("");
    std::this_thread::sleep_for(50ms);
    CHECK(api.Subscribes() == 0);

    api.Push(TotalsPush("s1", 1.0));
    CHECK(WaitFor([&] { return feed.Render("s1", TotalsField::kCost) == "$1.00"; }));
    CHECK(api.Subscribes() >= 1);
}

namespace {

// The host's repaint seam, recording what a frame drawn then would show.
class RedrawRecorder final : public plugins::HostUi {
public:
    void RequestRedraw() override {
        TotalsFeed* shown_by = feed.load();
        std::string shown = shown_by != nullptr ? shown_by->Render("s1", TotalsField::kCost) : "";
        std::lock_guard<std::mutex> lock(mtx_);
        drawn_.push_back(std::move(shown));
    }
    void ShowView(const std::string&) override {}
    void CloseView(const std::string&) override {}
    void SetPanelVisible(const std::string&, bool) override {}
    void FocusPanel(const std::string&) override {}
    std::vector<plugins::KeyBindingInfo> KeyBindings() const override { return {}; }
    std::vector<minimal::client::CommandCatalogEntry> CommandCatalog() const override {
        return {};
    }
    std::vector<std::string> ThemeNames() const override { return {}; }

    bool Drew(const std::string& text) {
        std::lock_guard<std::mutex> lock(mtx_);
        return std::find(drawn_.begin(), drawn_.end(), text) != drawn_.end();
    }

    std::atomic<TotalsFeed*> feed{nullptr};

private:
    std::mutex mtx_;
    std::vector<std::string> drawn_;
};

}  // namespace

TEST_CASE("a dead stream's stale mark is drawn at once, not at the next unrelated frame",
          "[cost_view][regression]") {
    StreamApi api;
    RedrawRecorder host;
    // The stream is retried only after a long fallback: no heartbeat redraws
    // in the window this test watches.
    TotalsFeed feed(&api, TotalsFeed::Timing{20ms, 5000ms, 5000ms});
    host.feed = &feed;
    feed.SetHostUi(&host);
    feed.SetFocus("s1");   // starts the worker and its stream
    REQUIRE(WaitFor([&] { return api.Subscribes() == 1; }));
    api.Push(TotalsPush("s1", 1.0));
    REQUIRE(WaitFor([&] { return host.Drew("$1.00"); }));
    api.EndStream();
    CHECK(WaitFor([&] { return host.Drew(std::string("$1.00") + kStaleSuffix); }, 1000ms));
    feed.SetHostUi(nullptr);
    host.feed = nullptr;
}

TEST_CASE("a malformed polled reply's stale mark is drawn at once", "[cost_view][regression]") {
    StreamApi api;
    api.SetRefuse(true);   // polling only
    api.SetTotals("s1", TotalsPush("s1", 1.0));
    RedrawRecorder host;
    // The stream is retried only after a long fallback: no stream redraws in
    // the window this test watches.
    TotalsFeed feed(&api, TotalsFeed::Timing{20ms, 5000ms, 5000ms});
    host.feed = &feed;
    feed.SetHostUi(&host);
    feed.SetFocus("s1");
    REQUIRE(WaitFor([&] { return host.Drew("$1.00"); }));
    // Read, but without a turn count: the figures stay, marked stale.
    api.SetTotals("s1", R"({"type":"totals","session_id":"s1","turns":"many"})");
    CHECK(WaitFor([&] { return host.Drew(std::string("$1.00") + kStaleSuffix); }, 1000ms));
    feed.SetHostUi(nullptr);
    host.feed = nullptr;
}

TEST_CASE("figures for a session no open tab shows are dropped on a heartbeat",
          "[cost_view][regression]") {
    // The stream pushes every session the server's turns touch; each was
    // cached for good, so a long-running TUI grew without bound.
    class OneTab final : public plugins::FocusProvider {
    public:
        std::string FocusedSessionId() const override { return "s1"; }
        std::vector<plugins::TabInfo> Tabs() const override {
            ++reads;   // once per heartbeat
            return {{"t1", "s1", "one"}};
        }
        mutable std::atomic<int> reads{0};
    } focus;
    StreamApi api;
    TotalsFeed feed(&api, kFastTiming, &focus);
    feed.SetFocus("s1");
    api.Push(TotalsPush("elsewhere", 2.0));
    api.Push(TotalsPush("s1", 1.0));
    REQUIRE(WaitFor([&] { return !feed.Render("s1", TotalsField::kCost).empty(); }));
    // A heartbeat after both pushes has been handled once the next one is
    // read: the stream delivers in order, one payload at a time.
    const int seen = focus.reads.load();
    REQUIRE(WaitFor([&] { return focus.reads.load() > seen + 1; }));
    // Read once: Render is also the focus hint, so the read itself is the
    // only thing that may focus it.
    CHECK(feed.Render("elsewhere", TotalsField::kCost).empty());
    feed.SetFocus("s1");
    CHECK_FALSE(feed.Render("s1", TotalsField::kCost).empty());
}
