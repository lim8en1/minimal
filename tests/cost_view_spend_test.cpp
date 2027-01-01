// cost-view's spend panel: the pure wire model (spend_model.hpp), the
// on-demand SpendFeed (compiled in directly, the bundled-plugin pattern) over
// a scripted cost-tracker, and the panel's render. The extern "C" wiring in
// cost_view_plugin.cpp stays out, like every other bundled plugin.
//
// The feed runs a real worker thread; assertions spin with a deadline rather
// than sleeping a fixed amount.

#include <chrono>
#include <condition_variable>
#include <map>
#include <mutex>
#include <string>
#include <thread>
#include <vector>

#include <catch2/catch_test_macros.hpp>

#include <ftxui/component/event.hpp>
#include <ftxui/dom/elements.hpp>
#include <ftxui/screen/screen.hpp>

#include <nlohmann/json.hpp>

#include "minimal/client/sdk/theme.hpp"
#include "spend_feed.hpp"
#include "spend_model.hpp"
#include "spend_panel_view.hpp"
#include "minimal/v1/session_service.pb.h"

using namespace std::chrono_literals;
using namespace minimal::client::cost_view;
using minimal::client::ColorDepth;
using minimal::client::Theme;
namespace plugins = minimal::client::plugins;

namespace {

constexpr int kScreenWidth = 60;

std::string ToText(const ftxui::Element& element) {
    auto screen = ftxui::Screen::Create(ftxui::Dimension::Fixed(kScreenWidth),
                                        ftxui::Dimension::Fixed(16));
    ftxui::Render(screen, element);
    std::string text;
    for (int y = 0; y < screen.dimy(); ++y) {
        for (int x = 0; x < screen.dimx(); ++x) text += screen.at(x, y);
        text += '\n';
    }
    return text;
}

template <typename Pred>
bool WaitFor(Pred&& pred, std::chrono::milliseconds timeout = 3000ms) {
    const auto start = std::chrono::steady_clock::now();
    while (std::chrono::steady_clock::now() - start < timeout) {
        if (pred()) return true;
        std::this_thread::sleep_for(1ms);
    }
    return pred();
}

nlohmann::json Row(const std::string& label, double cost, bool known, int turns,
                   int unpriced = 0) {
    return {{"label", label},       {"cost", cost},  {"cost_known", known},
            {"turns", turns},       {"unpriced_turns", unpriced}};
}

// A three-day report: an empty day, a $1 day, and today at a $2 floor with
// one unpriced turn.
std::string DayReport() {
    return nlohmann::json{
        {"by", "day"},
        {"buckets", nlohmann::json::array({Row("2026-12-16 Wed", 0.0, true, 0),
                                           Row("2026-12-17 Thu", 1.0, true, 2),
                                           Row("2026-12-18 Fri", 2.0, false, 3, 1)})},
        {"total", Row("", 3.0, false, 5, 1)},
        {"current", {{"hour", Row("2026-12-18 14:00", 0.0, true, 0)},
                     {"day", Row("2026-12-18 Fri", 2.0, false, 3, 1)},
                     {"week", Row("2026-W51", 3.0, false, 5, 1)},
                     {"month", Row("2026-12", 7.5, true, 9)}}},
        {"skipped_sessions", 0}}
        .dump();
}

std::string WeekReport() {
    return nlohmann::json{{"by", "week"},
                          {"buckets", nlohmann::json::array({Row("2026-W51", 3.0, true, 5)})},
                          {"total", Row("", 3.0, true, 5)}}
        .dump();
}

// A project-scoped report, as the server echoes it: the directory resolved.
std::string ProjectReport() {
    auto body = nlohmann::json::parse(WeekReport());
    body["project"] = "/private/work/repo";
    return body.dump();
}

// A scripted cost-tracker answering "spend" per period -- and per project,
// keyed "<by>@<project>"; anything else (or a failing server) is the
// transport's nullopt.
class SpendApi final : public plugins::ClientApi {
public:
    std::optional<MessagePage> GetMessages(const std::string&, std::optional<std::int64_t>,
                                           int) override {
        return std::nullopt;
    }
    std::optional<std::string> PluginCall(const std::string& plugin, const std::string& method,
                                          const std::string& payload) override {
        {
            // A call held until the test lets it answer.
            std::unique_lock<std::mutex> gate(gate_mtx_);
            ++entered_;
            gate_cv_.wait(gate, [this] { return gate_open_; });
        }
        std::lock_guard<std::mutex> lock(mtx_);
        const auto request = nlohmann::json::parse(payload);
        const std::string project = request.value("project", "");
        const std::string by = request.value("by", "") + (project.empty() ? "" : "@" + project);
        ++calls_[by];
        if (fail_ || plugin != "cost-tracker" || method != "spend") return std::nullopt;
        const auto it = reports_.find(by);
        if (it == reports_.end()) return std::nullopt;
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
    std::string ProjectRoot() const override { return project_root; }
    minimal::client::SubscribeOutcome PluginSubscribe(
        const std::string&, const std::string&, const std::string&,
        const std::function<bool(const std::string&)>&) override {
        return minimal::client::SubscribeOutcome::kError;
    }

    void SetReport(const std::string& by, std::string body) {
        std::lock_guard<std::mutex> lock(mtx_);
        reports_[by] = std::move(body);
    }
    void SetFail(bool fail) {
        std::lock_guard<std::mutex> lock(mtx_);
        fail_ = fail;
    }
    int Calls(const std::string& by) {
        std::lock_guard<std::mutex> lock(mtx_);
        return calls_[by];
    }
    int TotalCalls() {
        std::lock_guard<std::mutex> lock(mtx_);
        int total = 0;
        for (const auto& [by, count] : calls_) total += count;
        return total;
    }

    std::string project_root;  // set before the feed is built: it reads it once

    int Entered() {
        std::lock_guard<std::mutex> lock(gate_mtx_);
        return entered_;
    }
    void Hold() {
        std::lock_guard<std::mutex> lock(gate_mtx_);
        gate_open_ = false;
    }
    void Release() {
        {
            std::lock_guard<std::mutex> lock(gate_mtx_);
            gate_open_ = true;
        }
        gate_cv_.notify_all();
    }

private:
    std::mutex gate_mtx_;
    std::condition_variable gate_cv_;
    bool gate_open_ = true;
    int entered_ = 0;
    std::mutex mtx_;
    std::map<std::string, std::string> reports_;
    std::map<std::string, int> calls_;
    bool fail_ = false;
};

// Keeps the plugin state the panel saves, and counts frame requests.
class StateUi final : public plugins::HostUi {
public:
    void RequestRedraw() override {}
    void RequestRedrawAfter(std::chrono::milliseconds) override { ++delayed_redraws; }
    void ShowView(const std::string&) override {}
    void CloseView(const std::string&) override {}
    void SetPanelVisible(const std::string&, bool) override {}
    void FocusPanel(const std::string&) override {}
    std::vector<plugins::KeyBindingInfo> KeyBindings() const override { return {}; }
    std::vector<minimal::client::CommandCatalogEntry> CommandCatalog() const override {
        return {};
    }
    std::vector<std::string> ThemeNames() const override { return {}; }
    nlohmann::json LoadState() const override { return state; }
    bool SaveState(const nlohmann::json& saved) override {
        state = saved;
        return true;
    }
    nlohmann::json state;
    int delayed_redraws = 0;
};

// Refresh long enough that a fresh report is still fresh when the test looks.
const SpendFeed::Timing kFastTiming{500ms, 20ms, 80ms};

}  // namespace

TEST_CASE("the spend model parses the report and never prices the unknown as zero",
          "[cost_view][spend]") {
    const auto snapshot = ParseSpend(DayReport());
    REQUIRE(snapshot.has_value());
    REQUIRE(snapshot->buckets.size() == 3);
    CHECK(snapshot->buckets[2].label == "2026-12-18 Fri");
    CHECK(snapshot->buckets[2].unpriced_turns == 1);
    REQUIRE(snapshot->this_month.has_value());
    CHECK(snapshot->this_month->cost == 7.5);

    CHECK(FormatSpendCost(snapshot->buckets[0]) == "-");          // nothing happened
    CHECK(FormatSpendCost(snapshot->buckets[1]) == "$1.00");
    CHECK(FormatSpendCost(snapshot->buckets[2]) == ">= $2.00");   // a floor
    CHECK(FormatSpendCost(SpendRow{"", 0.0, false, 2, 2}) == "cost?");
    CHECK(FormatSpendSummary(*snapshot) == "today >= $2.00 · this week >= $3.00 · this month $7.50");

    // Garbage and other shapes are no report; a hostile field degrades.
    CHECK_FALSE(ParseSpend("{broken").has_value());
    CHECK_FALSE(ParseSpend(R"({"buckets": 3})").has_value());
    CHECK_FALSE(ParseSpend("[]").has_value());
    const auto hostile = ParseSpend(
        R"({"buckets": [{"label": 7, "cost": -1.0, "cost_known": true, "turns": "x"}, 5],
            "total": {"turns": 0}})");
    REQUIRE(hostile.has_value());
    CHECK(hostile->buckets[0].label.empty());
    CHECK_FALSE(hostile->buckets[0].cost_known);
    CHECK(hostile->buckets[0].turns == 0);
    // A missing cost_known is unknown, not free.
    CHECK_FALSE(ParseSpend(R"({"buckets": [{"cost": 0.0, "turns": 1}], "total": {"turns": 0}})")
                    ->buckets[0]
                    .cost_known);
    // Known with no figure (missing or mistyped) is unknown too: it read $0.
    const auto figureless = ParseSpend(
        R"({"buckets": [{"cost_known": true, "turns": 1}, {"cost": "2", "cost_known": true,
            "turns": 1}], "total": {"turns": 0}})");
    REQUIRE(figureless.has_value());
    CHECK(FormatSpendCost(figureless->buckets[0]) == "cost?");
    CHECK(FormatSpendCost(figureless->buckets[1]) == "cost?");
    // No window total is no report: its line would read $0 over real spend.
    CHECK_FALSE(ParseSpend(R"({"buckets": []})").has_value());
    CHECK_FALSE(ParseSpend(R"({"buckets": [], "total": 5})").has_value());
    // An empty total is none either: its 0 turns drew "$0.0000".
    CHECK_FALSE(ParseSpend(R"({"buckets": [{"cost": 1.0, "turns": 1}], "total": {}})").has_value());
}

TEST_CASE("spend bars are proportional to the largest bucket", "[cost_view][spend]") {
    CHECK(SpendBarCells(2.0, 2.0, 20) == 20);
    CHECK(SpendBarCells(1.0, 2.0, 20) == 10);
    CHECK(SpendBarCells(0.0001, 2.0, 20) == 1);   // any spend shows
    CHECK(SpendBarCells(0.0, 2.0, 20) == 0);
    CHECK(SpendBarCells(1.0, 0.0, 20) == 0);
    CHECK(SpendBar(1.0, 2.0, 4) == "██");
    CHECK(NextSpendPeriod(SpendPeriod::kMonth) == SpendPeriod::kHour);
    CHECK(ParseSpendPeriod("week") == SpendPeriod::kWeek);
    CHECK_FALSE(ParseSpendPeriod("fortnight").has_value());
}

TEST_CASE("the spend feed fetches on demand, refreshes when due, and keeps a stale report",
          "[cost_view][spend][feed]") {
    SpendApi api;
    api.SetReport("day", DayReport());
    SpendFeed feed(&api, kFastTiming);

    // Nothing is asked until something renders.
    std::this_thread::sleep_for(30ms);
    CHECK(api.Calls("day") == 0);

    REQUIRE(WaitFor([&] { return feed.Get({SpendPeriod::kDay}).snapshot != nullptr; }));
    CHECK(api.Calls("day") == 1);
    CHECK_FALSE(feed.Get({SpendPeriod::kDay}).stale);
    // Fresh: asked again only once the refresh interval passes.
    CHECK(feed.Get({SpendPeriod::kDay}).due_in > 0ms);
    REQUIRE(WaitFor([&] {
        (void)feed.Get({SpendPeriod::kDay});
        return api.Calls("day") >= 2;
    }));

    // A failing server keeps the last report, marked stale, and backs off.
    api.SetFail(true);
    REQUIRE(WaitFor([&] { return feed.Get({SpendPeriod::kDay}).stale; }));
    const auto stale = feed.Get({SpendPeriod::kDay});
    REQUIRE(stale.snapshot != nullptr);
    CHECK(stale.snapshot->buckets.size() == 3);

    // Healed: fresh again.
    api.SetFail(false);
    REQUIRE(WaitFor([&] { return !feed.Get({SpendPeriod::kDay}).stale; }));

    // Each period has its own report.
    api.SetReport("week", WeekReport());
    REQUIRE(WaitFor([&] { return feed.Get({SpendPeriod::kWeek}).snapshot != nullptr; }));
    CHECK(feed.Get({SpendPeriod::kWeek}).snapshot->buckets.size() == 1);
    CHECK(feed.Get({SpendPeriod::kDay}).snapshot->buckets.size() == 3);
}

TEST_CASE("a spend feed without an api stays quiet; teardown stays bounded",
          "[cost_view][spend][feed]") {
    SpendFeed feed(nullptr, kFastTiming);
    const auto view = feed.Get({SpendPeriod::kDay});
    CHECK(view.snapshot == nullptr);
    CHECK_FALSE(view.failed);
}

TEST_CASE("the spend panel renders the summary and newest-first bars; Tab cycles the period",
          "[cost_view][spend][panel]") {
    SpendApi api;
    api.SetReport("day", DayReport());
    api.SetReport("week", WeekReport());
    StateUi ui;
    auto feed = std::make_shared<SpendFeed>(&api, kFastTiming);
    SpendPanelView view(feed, &ui);
    view.OnTheme(Theme::Parse(R"({"name":"t","colors":{}})", ColorDepth::Truecolor));
    view.OnShow();
    CHECK(view.spec().id == "cost.panel");
    CHECK(view.spec().default_keybinding == "alt+u");
    ftxui::Component component = view.component();

    CHECK(ToText(component->Render()).find("fetching") != std::string::npos);
    REQUIRE(WaitFor([&] { return feed->Get({SpendPeriod::kDay}).snapshot != nullptr; }));
    const std::string text = ToText(component->Render());
    CHECK(text.find("spend · by day") != std::string::npos);
    CHECK(text.find("project") == std::string::npos);   // unscoped: no scope label, no p hint
    CHECK(text.find("today >= $2.00 · this week >= $3.00 · this month $7.50") !=
          std::string::npos);
    CHECK(text.find("last 3 days: >= $3.00 · 5 turn(s) (1 unpriced)") != std::string::npos);
    // Newest first, each with its bar: today's is the full width, Thursday's
    // half, the empty day none.
    const auto today = text.find("2026-12-18 Fri");
    const auto thursday = text.find("2026-12-17 Thu");
    const auto empty = text.find("2026-12-16 Wed");
    REQUIRE(today != std::string::npos);
    REQUIRE(thursday != std::string::npos);
    REQUIRE(empty != std::string::npos);
    CHECK(today < thursday);
    CHECK(thursday < empty);
    std::string full;
    for (int i = 0; i < kSpendBarWidth; ++i) full += "█";
    const std::string today_row = text.substr(today, text.find('\n', today) - today);
    CHECK(today_row.find(full) != std::string::npos);
    CHECK(today_row.find(">= $2.00") != std::string::npos);
    const std::string thursday_row = text.substr(thursday, text.find('\n', thursday) - thursday);
    CHECK(thursday_row.find(SpendBar(1.0, 2.0, kSpendBarWidth) + " ") != std::string::npos);
    CHECK(thursday_row.find(full) == std::string::npos);
    const std::string empty_row = text.substr(empty, text.find('\n', empty) - empty);
    CHECK(empty_row.find("█") == std::string::npos);
    CHECK(ui.delayed_redraws > 0);   // a frame is asked for when the report falls due

    // Tab: the next period, remembered in the plugin's state.
    REQUIRE(component->OnEvent(ftxui::Event::Tab));
    CHECK(view.period() == SpendPeriod::kWeek);
    CHECK(ui.state == nlohmann::json{{"period", "week"}, {"scope", "all"}});
    REQUIRE(WaitFor([&] { return feed->Get({SpendPeriod::kWeek}).snapshot != nullptr; }));
    CHECK(ToText(component->Render()).find("spend · by week") != std::string::npos);

    // A new panel over the same state opens on the kept period.
    SpendPanelView reopened(feed, &ui);
    reopened.OnShow();
    CHECK(reopened.period() == SpendPeriod::kWeek);
}

TEST_CASE("the spend panel scrolls its buckets toward older ones", "[cost_view][spend][panel][regression]") {
    // Review: buckets past the panel's height could never be seen.
    SpendApi api;
    nlohmann::json buckets = nlohmann::json::array();
    for (int day = 1; day <= 30; ++day) {
        buckets.push_back(Row("day-" + std::to_string(day), 1.0, true, 1));
    }
    api.SetReport("day", nlohmann::json{{"by", "day"}, {"buckets", buckets},
                                        {"total", Row("", 30.0, true, 30)}}
                             .dump());
    auto feed = std::make_shared<SpendFeed>(&api, kFastTiming);
    SpendPanelView view(feed, nullptr);
    view.OnTheme(Theme::Parse(R"({"name":"t","colors":{}})", ColorDepth::Truecolor));
    view.OnShow();
    ftxui::Component component = view.component();
    REQUIRE(WaitFor([&] { return feed->Get({SpendPeriod::kDay}).snapshot != nullptr; }));
    const auto draw = [&] {
        auto screen = ftxui::Screen::Create(ftxui::Dimension::Fixed(60), ftxui::Dimension::Fixed(10));
        ftxui::Render(screen, component->Render());
        return screen.ToString();
    };
    CHECK(draw().find("day-30 ") != std::string::npos);   // the newest first
    CHECK(draw().find("day-1 ") == std::string::npos);
    REQUIRE(component->OnEvent(ftxui::Event::End));
    const std::string oldest = draw();
    CHECK(oldest.find("day-1 ") != std::string::npos);
    CHECK(oldest.find("29 newer") != std::string::npos);
    REQUIRE(component->OnEvent(ftxui::Event::Tab));   // a new period starts at its newest
    REQUIRE(component->OnEvent(ftxui::Event::Tab));
    REQUIRE(component->OnEvent(ftxui::Event::Tab));
    REQUIRE(component->OnEvent(ftxui::Event::Tab));   // back to days
    CHECK(draw().find("newer") == std::string::npos);
}

TEST_CASE("the spend panel says when cost-tracker cannot answer", "[cost_view][spend][panel]") {
    SpendApi api;
    api.SetFail(true);
    auto feed = std::make_shared<SpendFeed>(&api, kFastTiming);
    SpendPanelView view(feed, nullptr);
    view.OnTheme(Theme::Parse(R"({"name":"t","colors":{}})", ColorDepth::Truecolor));
    ftxui::Component component = view.component();
    REQUIRE(WaitFor([&] {
        (void)component->Render();
        return feed->Get({SpendPeriod::kDay}).failed;
    }));
    CHECK(ToText(component->Render()).find("cost-tracker unavailable") != std::string::npos);

    // A report that lands later replaces the notice; a later failure keeps it, stale.
    api.SetFail(false);
    api.SetReport("day", DayReport());
    REQUIRE(WaitFor([&] {
        (void)component->Render();
        return feed->Get({SpendPeriod::kDay}).snapshot != nullptr;
    }));
    api.SetFail(true);
    REQUIRE(WaitFor([&] {
        (void)component->Render();
        return feed->Get({SpendPeriod::kDay}).stale;
    }));
    const std::string stale = ToText(component->Render());
    CHECK(stale.find("stale") != std::string::npos);
    CHECK(stale.find("2026-12-18 Fri") != std::string::npos);
}

TEST_CASE("the spend feed asks for this client's project when scoped to it, cached apart",
          "[cost_view][spend]") {
    SpendApi api;
    api.project_root = "/work/repo";
    api.SetReport("day", DayReport());
    api.SetReport("day@/work/repo", WeekReport());
    SpendFeed feed(&api, kFastTiming);
    CHECK(feed.project() == "/work/repo");

    const SpendKey project{SpendPeriod::kDay, SpendScope::kProject};
    REQUIRE(WaitFor([&] { return feed.Get(project).snapshot != nullptr; }));
    CHECK(feed.Get(project).snapshot->buckets.size() == 1);
    CHECK(api.Calls("day@/work/repo") == 1);
    CHECK(api.Calls("day") == 0);

    REQUIRE(WaitFor([&] { return feed.Get({SpendPeriod::kDay}).snapshot != nullptr; }));
    CHECK(feed.Get({SpendPeriod::kDay}).snapshot->buckets.size() == 3);
    CHECK(feed.Get(project).snapshot->buckets.size() == 1);
}

TEST_CASE("a project report is kept, stale, through a failure, like every-session's",
          "[cost_view][spend][feed]") {
    SpendApi api;
    api.project_root = "/work/repo";
    api.SetReport("day@/work/repo", WeekReport());
    SpendFeed feed(&api, kFastTiming);
    const SpendKey project{SpendPeriod::kDay, SpendScope::kProject};
    REQUIRE(WaitFor([&] { return feed.Get(project).snapshot != nullptr; }));

    api.SetFail(true);
    REQUIRE(WaitFor([&] {
        (void)feed.Get(project);
        return api.Calls("day@/work/repo") >= 2 && feed.Get(project).stale;
    }));
    const auto stale = feed.Get(project);
    REQUIRE(stale.snapshot != nullptr);
    CHECK(stale.snapshot->buckets.size() == 1);
    CHECK(stale.failed);

    api.SetFail(false);
    CHECK(WaitFor([&] { return !feed.Get(project).stale; }));
}

TEST_CASE("the spend model reads how many older sessions a project report could not place",
          "[cost_view][spend]") {
    auto body = nlohmann::json::parse(DayReport());
    body["unplaced_sessions"] = 2;
    const auto snapshot = ParseSpend(body.dump());
    REQUIRE(snapshot.has_value());
    CHECK(snapshot->unplaced_sessions == 2);
    CHECK(ParseSpend(DayReport())->unplaced_sessions == 0);   // absent: none
}

TEST_CASE("without a known project the project scope never fetches", "[cost_view][spend]") {
    SpendApi api;
    api.SetReport("day", DayReport());
    SpendFeed feed(&api, kFastTiming);
    CHECK(feed.project().empty());
    const auto view = feed.Get({SpendPeriod::kDay, SpendScope::kProject});
    // Unavailable, not failed: nothing is retried, so nothing falls due.
    CHECK(view.unavailable);
    CHECK_FALSE(view.failed);
    CHECK(view.due_in.count() == 0);
    CHECK(view.snapshot == nullptr);
    std::this_thread::sleep_for(50ms);   // a wrongly woken worker would have called by now
    CHECK(api.TotalCalls() == 0);
}

TEST_CASE("p flips the spend panel between every session and this project, kept",
          "[cost_view][spend][panel]") {
    SpendApi api;
    api.project_root = "/work/repo";
    api.SetReport("day", DayReport());
    api.SetReport("day@/work/repo", ProjectReport());
    api.SetReport("week@/work/repo", ProjectReport());
    StateUi ui;
    auto feed = std::make_shared<SpendFeed>(&api, kFastTiming);
    SpendPanelView view(feed, &ui);
    view.OnTheme(Theme::Parse(R"({"name":"t","colors":{}})", ColorDepth::Truecolor));
    view.OnShow();
    ftxui::Component component = view.component();
    CHECK(view.scope() == SpendScope::kAll);
    CHECK(ToText(component->Render()).find("p: project") != std::string::npos);

    REQUIRE(component->OnEvent(ftxui::Event::Character('p')));
    CHECK(view.scope() == SpendScope::kProject);
    CHECK(ui.state == nlohmann::json{{"period", "day"}, {"scope", "project"}});
    REQUIRE(WaitFor([&] {
        return feed->Get({SpendPeriod::kDay, SpendScope::kProject}).snapshot != nullptr;
    }));
    const std::string text = ToText(component->Render());
    CHECK(text.find("spend · project · by day") != std::string::npos);
    CHECK(text.find("/private/work/repo") != std::string::npos);   // the server's resolved echo
    CHECK(text.find("p: all") != std::string::npos);
    CHECK(text.find("2026-W51") != std::string::npos);   // the project's report, not every session's

    // Tab keeps the scope: the next period's PROJECT report.
    REQUIRE(component->OnEvent(ftxui::Event::Tab));
    REQUIRE(WaitFor([&] {
        (void)component->Render();
        return api.Calls("week@/work/repo") > 0;
    }));
    CHECK(api.Calls("week") == 0);

    SpendPanelView reopened(feed, &ui);
    reopened.OnShow();
    CHECK(reopened.scope() == SpendScope::kProject);

    // And back: every session, saved, no directory row.
    REQUIRE(component->OnEvent(ftxui::Event::Character('p')));
    CHECK(view.scope() == SpendScope::kAll);
    CHECK(ui.state == nlohmann::json{{"period", "week"}, {"scope", "all"}});
    const std::string all = ToText(component->Render());
    CHECK(all.find("spend · by week") != std::string::npos);
    CHECK(all.find("/work/repo") == std::string::npos);
}

TEST_CASE("p falls through, and a kept project scope is dropped, without a project",
          "[cost_view][spend][panel]") {
    SpendApi api;
    api.SetReport("day", DayReport());
    StateUi ui;
    ui.state = nlohmann::json{{"period", "day"}, {"scope", "project"}};
    auto feed = std::make_shared<SpendFeed>(&api, kFastTiming);
    SpendPanelView view(feed, &ui);
    view.OnShow();
    CHECK(view.scope() == SpendScope::kAll);
    ftxui::Component component = view.component();
    CHECK_FALSE(component->OnEvent(ftxui::Event::Character('p')));
    CHECK(view.scope() == SpendScope::kAll);
    CHECK(ToText(component->Render()).find("p: ") == std::string::npos);
}

TEST_CASE("a refresh asked while a report is out is not swallowed by its landing",
          "[cost_view][spend][feed][regression]") {
    SpendApi api;
    api.SetReport("day", DayReport());
    // Fresh for far longer than this test: only a refresh asks again.
    SpendFeed feed(&api, SpendFeed::Timing{10min, 20ms, 80ms});
    struct Release {
        SpendApi& api;
        ~Release() { api.Release(); }
    } release{api};
    api.Hold();
    (void)feed.Get({SpendPeriod::kDay});   // the fetch goes out, and is held
    REQUIRE(WaitFor([&] { return api.Entered() == 1; }));
    feed.Refresh();                        // the panel opens meanwhile
    api.Release();
    CHECK(WaitFor([&] {
        (void)feed.Get({SpendPeriod::kDay});
        return api.Calls("day") >= 2;
    }));
}

TEST_CASE("a project panel says when the report it got was not scoped",
          "[cost_view][spend][panel]") {
    SpendApi api;
    api.project_root = "/work/repo";
    api.SetReport("day@/work/repo", DayReport());   // no "project" echo
    StateUi ui;
    auto feed = std::make_shared<SpendFeed>(&api, kFastTiming);
    SpendPanelView view(feed, &ui);
    view.OnTheme(Theme::Parse(R"({"name":"t","colors":{}})", ColorDepth::Truecolor));
    view.OnShow();
    ftxui::Component component = view.component();
    REQUIRE(component->OnEvent(ftxui::Event::Character('p')));
    REQUIRE(WaitFor([&] {
        return feed->Get({SpendPeriod::kDay, SpendScope::kProject}).snapshot != nullptr;
    }));
    const std::string text = ToText(component->Render());
    CHECK(text.find("not scoped") != std::string::npos);
    CHECK(text.find("/work/repo") == std::string::npos);
}

TEST_CASE("a spend floor is cut down, never rounded up", "[cost_view][spend]") {
    CHECK(FormatSpendCost(SpendRow{"", 1.236, false, 2, 1}) == ">= $1.23");
    CHECK(FormatSpendCost(SpendRow{"", 0.29, false, 2, 1}) == ">= $0.29");
    CHECK(FormatSpendCost(SpendRow{"", 1.236, true, 2, 0}) == "$1.24");   // a known total rounds
}
