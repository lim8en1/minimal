// Tests for the checklist-view client plugin's testable halves: the pure
// wire model (checklist_model.hpp), the shared ChecklistFeed's stream-fed
// cache (compiled in directly, the bundled-plugin pattern), and the panel
// view's two surfaces. The extern "C" wiring in checklist_view_plugin.cpp
// stays out, like every other bundled plugin.
//
// The feed runs a real worker thread against a scripted server; every
// assertion on its state spins with a deadline rather than sleeping a fixed
// amount.

#include <atomic>
#include <chrono>
#include <condition_variable>
#include <deque>
#include <map>
#include <mutex>
#include <optional>
#include <set>
#include <string>
#include <thread>
#include <vector>

#include <catch2/catch_test_macros.hpp>

#include <ftxui/component/event.hpp>
#include <ftxui/dom/elements.hpp>
#include <ftxui/screen/screen.hpp>

#include <nlohmann/json.hpp>

#include "checklist_feed.hpp"
#include "checklist_model.hpp"
#include "checklist_panel_view.hpp"
#include "minimal/client/sdk/theme.hpp"
#include "minimal/v1/session_service.pb.h"

using namespace std::chrono_literals;
using minimal::checklist_view::ChecklistFeed;
using minimal::checklist_view::ChecklistPanelView;
using minimal::checklist_view::CountOf;
using minimal::checklist_view::FormatSegmentText;
using minimal::checklist_view::Item;
using minimal::checklist_view::ParseItems;
using minimal::client::ColorDepth;
using minimal::client::Theme;
namespace plugins = minimal::client::plugins;

namespace {

constexpr int kScreenWidth = 40;

// The rendered panel as plain rows -- cell by cell, so column positions are
// real (the screen's ToString interleaves escape codes).
std::vector<std::string> ToRows(const ftxui::Element& element) {
    auto screen = ftxui::Screen::Create(ftxui::Dimension::Fixed(kScreenWidth),
                                        ftxui::Dimension::Fixed(24));
    ftxui::Render(screen, element);
    std::vector<std::string> rows;
    for (int y = 0; y < screen.dimy(); ++y) {
        std::string row;
        for (int x = 0; x < screen.dimx(); ++x) row += screen.at(x, y);
        rows.push_back(std::move(row));
    }
    return rows;
}

std::string ToText(const ftxui::Element& element) {
    std::string text;
    for (const auto& row : ToRows(element)) text += row + "\n";
    return text;
}

// The display column `needle` starts at in its row, or -1. Byte offsets are
// not columns once a multi-byte glyph precedes the needle, so count code
// points (every glyph here is one cell wide).
int ColumnOf(const std::vector<std::string>& rows, const std::string& needle) {
    for (const auto& row : rows) {
        const auto at = row.find(needle);
        if (at == std::string::npos) continue;
        int column = 0;
        for (std::size_t i = 0; i < at; ++i) {
            if ((static_cast<unsigned char>(row[i]) & 0xC0) != 0x80) ++column;
        }
        return column;
    }
    return -1;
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

nlohmann::json ItemJson(int id, const std::string& text, const std::string& status) {
    return {{"id", id}, {"text", text}, {"status", status}};
}

std::string ChecklistPush(const std::string& session_id, nlohmann::json items) {
    return nlohmann::json{{"type", "checklist"}, {"session_id", session_id}, {"items", items}}
        .dump();
}

const nlohmann::json kThree = nlohmann::json::array({ItemJson(1, "first", "completed"),
                                                     ItemJson(2, "second", "in_progress"),
                                                     ItemJson(3, "third", "pending")});

// A scripted checklist server: PluginSubscribe delivers queued pushes, and a
// heartbeat every 10 ms while idle (the server hub's contract, which is what
// lets the subscriber stop). PluginCall answers "list" from a per-session
// table, honoring the session_ids filter unless told to act like an older
// server that ignores it.
class StreamApi final : public plugins::ClientApi {
public:
    std::optional<MessagePage> GetMessages(const std::string&, std::optional<std::int64_t>,
                                           int) override {
        return std::nullopt;
    }

    std::optional<std::string> PluginCall(const std::string& plugin, const std::string& method,
                                          const std::string& payload) override {
        std::unique_lock<std::mutex> lock(mtx_);
        ++list_calls_;
        last_plugin_ = plugin;
        last_payload_ = payload;
        cv_.wait(lock, [this] { return !hold_; });   // a call that takes its time
        if (fail_ || method != "list") return std::nullopt;
        const auto body = nlohmann::json::parse(payload);
        auto checklists = nlohmann::json::array();
        for (const auto& [id, items] : lists_) {
            bool asked = ignore_filter_ || !body.contains("session_ids");
            if (!asked) {
                for (const auto& wanted : body.at("session_ids")) asked = asked || wanted == id;
            }
            if (asked) checklists.push_back({{"session_id", id}, {"items", items}});
        }
        return nlohmann::json{{"checklists", checklists}}.dump();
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
        const std::string&, const std::string& method, const std::string&,
        const std::function<bool(const std::string&)>& on_payload) override {
        std::unique_lock<std::mutex> lock(mtx_);
        ++subscribes_;
        last_stream_method_ = method;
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
    void SetRefuse(bool value) {
        std::lock_guard<std::mutex> lock(mtx_);
        refuse_ = value;
    }
    void SetFail(bool value) {
        std::lock_guard<std::mutex> lock(mtx_);
        fail_ = value;
    }
    void SetIgnoreFilter(bool value) {
        std::lock_guard<std::mutex> lock(mtx_);
        ignore_filter_ = value;
    }
    void SetHold(bool value) {
        {
            std::lock_guard<std::mutex> lock(mtx_);
            hold_ = value;
        }
        cv_.notify_all();
    }
    void SetList(const std::string& session_id, nlohmann::json items) {
        std::lock_guard<std::mutex> lock(mtx_);
        lists_[session_id] = std::move(items);
    }
    int ListCalls() {
        std::lock_guard<std::mutex> lock(mtx_);
        return list_calls_;
    }
    int Subscribes() {
        std::lock_guard<std::mutex> lock(mtx_);
        return subscribes_;
    }
    std::string LastPayload() {
        std::lock_guard<std::mutex> lock(mtx_);
        return last_payload_;
    }
    std::string LastPlugin() {
        std::lock_guard<std::mutex> lock(mtx_);
        return last_plugin_;
    }
    std::string LastStreamMethod() {
        std::lock_guard<std::mutex> lock(mtx_);
        return last_stream_method_;
    }

private:
    std::mutex mtx_;
    std::condition_variable cv_;
    std::deque<std::string> queue_;
    bool end_ = false;
    bool refuse_ = false;
    bool fail_ = false;
    bool ignore_filter_ = false;
    bool hold_ = false;
    int subscribes_ = 0;
    int list_calls_ = 0;
    std::string last_plugin_;
    std::string last_payload_;
    std::string last_stream_method_;
    std::map<std::string, nlohmann::json> lists_;
};

// The feed reads Tabs() from its worker while a test changes them: guarded.
class StubFocus final : public plugins::FocusProvider {
public:
    std::string FocusedSessionId() const override {
        std::lock_guard<std::mutex> lock(mtx_);
        return focused_;
    }
    std::vector<plugins::TabInfo> Tabs() const override {
        std::lock_guard<std::mutex> lock(mtx_);
        return tabs_;
    }
    void Set(std::string focused, std::vector<plugins::TabInfo> tabs) {
        std::lock_guard<std::mutex> lock(mtx_);
        focused_ = std::move(focused);
        tabs_ = std::move(tabs);
    }

private:
    mutable std::mutex mtx_;
    std::string focused_;
    std::vector<plugins::TabInfo> tabs_;
};

const ChecklistFeed::Timing kFastTiming{20ms, 100ms, 400ms};

// The get/list wire shape for the model tests.
const char* kGetTwo = R"({"session_id":"s1","items":[
    {"id":1,"text":"first","status":"completed"},
    {"id":2,"text":"second","status":"in_progress"},
    {"id":3,"text":"third","status":"pending"}]})";

}  // namespace

// --- the pure model -------------------------------------------------------------

TEST_CASE("ParseItems decodes the get/list shape and rejects garbage", "[checklist_view]") {
    auto items = ParseItems(nlohmann::json::parse(kGetTwo));
    REQUIRE(items.has_value());
    REQUIRE(items->size() == 3);
    CHECK((*items)[0].status == minimal::checklist_view::Status::Completed);
    CHECK((*items)[1].status == minimal::checklist_view::Status::InProgress);
    CHECK((*items)[2].status == minimal::checklist_view::Status::Pending);

    // An EMPTY list is a real answer (op=set, items: [] clears the list) --
    // distinct from malformed, which is nullopt.
    CHECK(ParseItems(nlohmann::json::parse(R"({"items":[]})")).has_value());
    CHECK(ParseItems(nlohmann::json::parse(R"({"items":[]})"))->empty());
    CHECK_FALSE(ParseItems(nlohmann::json::parse(R"("not an object")")).has_value());
    CHECK_FALSE(ParseItems(nlohmann::json::parse(R"({"no_items":true})")).has_value());
    CHECK_FALSE(
        ParseItems(nlohmann::json::parse(R"({"items":[{"status":"completed"}]})")).has_value());
}

TEST_CASE("counts and the segment text track the three statuses", "[checklist_view]") {
    const auto items = *ParseItems(nlohmann::json::parse(kGetTwo));
    const auto counts = CountOf(items);
    CHECK(counts.done == 1);
    CHECK(counts.total == 3);
    CHECK(counts.active == 1);

    CHECK(FormatSegmentText(items) == "todo 1/3 (1 active)");
    // The unfilled-segment rule: empty renders as nothing, not "0/0".
    CHECK(FormatSegmentText({}).empty());
}

// --- the shared feed -------------------------------------------------------------

TEST_CASE("pushes fill a per-session cache; a switch to a cached session renders at once",
          "[checklist_view][feed]") {
    StreamApi api;
    ChecklistFeed feed(&api, nullptr, kFastTiming);
    api.Push(ChecklistPush("s1", kThree));
    api.Push(ChecklistPush("s2", nlohmann::json::array({ItemJson(1, "other", "pending")})));

    REQUIRE(WaitFor([&] { return feed.SegmentText("s1") == "todo 1/3 (1 active)"; }));
    REQUIRE(WaitFor([&] { return feed.Session("s2").known; }));
    // The switch is served from the cache in the same call -- no fetch gap.
    CHECK(feed.SegmentText("s2") == "todo 0/1");
    CHECK(api.LastStreamMethod() == "changes");
}

TEST_CASE("the shared feed subscribes only once a session is read", "[checklist_view][feed]") {
    // Regression (cold start): plugin load started the worker and its
    // stream, whether or not a {todo} segment or the panel was ever shown.
    StreamApi api;
    ChecklistFeed feed(&api, nullptr, kFastTiming);
    CHECK(feed.SegmentText("").empty());   // the empty app's frame
    std::this_thread::sleep_for(50ms);
    CHECK(api.Subscribes() == 0);

    api.Push(ChecklistPush("s1", kThree));
    CHECK(WaitFor([&] { return feed.Session("s1").known; }));
    CHECK(api.Subscribes() >= 1);
}

TEST_CASE("an empty push clears the session: a real state, not a failure",
          "[checklist_view][feed]") {
    StreamApi api;
    ChecklistFeed feed(&api, nullptr, kFastTiming);
    api.Push(ChecklistPush("s1", kThree));
    REQUIRE(WaitFor([&] { return !feed.SegmentText("s1").empty(); }));

    api.Push(ChecklistPush("s1", nlohmann::json::array()));
    REQUIRE(WaitFor([&] { return feed.Session("s1").items.empty(); }));
    CHECK(feed.Session("s1").known);
    CHECK_FALSE(feed.Session("s1").stale);
    CHECK(feed.SegmentText("s1").empty());   // the unfilled-segment rule
}

TEST_CASE("unseen open tabs are seeded with one filtered list call",
          "[checklist_view][feed]") {
    StreamApi api;
    api.SetList("s1", kThree);
    api.SetList("closed", kThree);   // stored, but no open tab: never asked for
    StubFocus focus;
    focus.Set("s1", {{"t1", "s1", "one"}, {"t2", "s2", "two"}, {"t3", "", "sessionless"}});
    ChecklistFeed feed(&api, &focus, kFastTiming);

    REQUIRE(WaitFor([&] { return feed.Session("s1").known && feed.Session("s2").known; }));
    CHECK(feed.Session("s1").items.size() == 3);
    CHECK(feed.Session("s2").items.empty());   // no stored list: known and empty
    CHECK(api.LastPlugin() == "checklist");
    CHECK(nlohmann::json::parse(api.LastPayload()).at("session_ids") ==
          nlohmann::json::array({"s1", "s2"}));
    // Seeded once; heartbeats after that do not re-ask.
    std::this_thread::sleep_for(100ms);
    CHECK(api.ListCalls() == 1);
    CHECK_FALSE(feed.Session("closed").known);
}

TEST_CASE("a dead stream marks lists stale, polls, and resubscribes", "[checklist_view][feed]") {
    StreamApi api;
    ChecklistFeed feed(&api, nullptr, kFastTiming);
    api.Push(ChecklistPush("s1", kThree));
    REQUIRE(WaitFor([&] { return feed.SegmentText("s1") == "todo 1/3 (1 active)"; }));

    // The server goes away and its calls fail too: last-known, marked.
    api.SetFail(true);
    api.EndStream();
    REQUIRE(WaitFor([&] { return feed.SegmentText("s1") == "todo 1/3 (1 active) (stale)"; }));
    CHECK(feed.Session("s1").stale);

    // The fallback poll recovers the list (and clears the mark)...
    api.SetList("s1", nlohmann::json::array({ItemJson(1, "first", "completed")}));
    api.SetFail(false);
    CHECK(WaitFor([&] { return feed.SegmentText("s1") == "todo 1/1"; }));
    // ...and the stream is retried once the fallback period is over.
    CHECK(WaitFor([&] { return api.Subscribes() >= 2; }));
}

TEST_CASE("an older server without the stream still fills through polling",
          "[checklist_view][feed]") {
    StreamApi api;
    api.SetRefuse(true);
    api.SetIgnoreFilter(true);   // and answers every session it has
    api.SetList("s1", kThree);
    api.SetList("elsewhere", kThree);
    ChecklistFeed feed(&api, nullptr, kFastTiming);
    CHECK(WaitFor([&] { return feed.SegmentText("s1") == "todo 1/3 (1 active)"; }));
    CHECK_FALSE(feed.Session("elsewhere").known);   // filtered client-side
}

TEST_CASE("a server that keeps refusing the stream is retried with backoff",
          "[checklist_view][feed]") {
    StreamApi api;
    api.SetRefuse(true);
    ChecklistFeed feed(&api, nullptr, kFastTiming);
    (void)feed.Session("s1");   // starts the worker
    // Fallback periods 100, 200, 400, 400 ms: after ~0.75 s the fixed period
    // would have subscribed 8 times, the backoff about 3.
    std::this_thread::sleep_for(750ms);
    CHECK(api.Subscribes() <= 4);
    CHECK(api.Subscribes() >= 2);
}

TEST_CASE("closed tabs are evicted on a heartbeat", "[checklist_view][feed]") {
    StreamApi api;
    StubFocus focus;
    focus.Set("s1", {{"t1", "s1", "one"}});
    ChecklistFeed feed(&api, &focus, kFastTiming);
    api.Push(ChecklistPush("s2", kThree));   // not an open tab
    api.Push(ChecklistPush("s1", kThree));
    REQUIRE(WaitFor([&] { return feed.Session("s1").known; }));
    std::this_thread::sleep_for(100ms);      // several heartbeats
    CHECK_FALSE(feed.Session("s2").known);
}

TEST_CASE("a null api degrades to a quiet feed; teardown stays bounded",
          "[checklist_view][feed]") {
    SECTION("no api at all") {
        ChecklistFeed feed(nullptr, nullptr, kFastTiming);
        CHECK(feed.SegmentText("s1").empty());
        CHECK_FALSE(feed.Session("s1").known);
    }
    SECTION("teardown is bounded by the stream's heartbeat") {
        StreamApi api;
        const auto start = std::chrono::steady_clock::now();
        {
            ChecklistFeed feed(&api, nullptr, kFastTiming);
            (void)feed.Session("s1");   // starts the worker
            REQUIRE(WaitFor([&] { return api.Subscribes() == 1; }));
        }
        CHECK(std::chrono::steady_clock::now() - start < 1s);
    }
}

// --- the panel view ----------------------------------------------------------------

TEST_CASE("the panel renders the focused surface, and Tab flips to the summary",
          "[checklist_view][panel]") {
    StreamApi api;
    StubFocus focus;
    focus.Set("s1", {{"t1", "s1", "first tab"},
                     {"t2", "s2", "second tab"},
                     {"t3", "s3", "idle tab"}});
    api.SetList("s1", kThree);
    api.SetList("s2", nlohmann::json::array({ItemJson(1, "other", "in_progress")}));

    auto theme = Theme::Parse(R"({"name":"t","colors":{}})", ColorDepth::Truecolor);
    auto feed = std::make_shared<ChecklistFeed>(&api, &focus, kFastTiming);
    ChecklistPanelView view(feed, &focus, nullptr);
    view.OnTheme(theme);
    ftxui::Component component = view.component();

    // Focused surface: the current tab's items with a footer count, every
    // item's text in the same column whatever its status glyph.
    REQUIRE(WaitFor([&] { return feed->Session("s1").known && feed->Session("s3").known; }));
    const auto focused_rows = ToRows(component->Render());
    const std::string focused_text = ToText(component->Render());
    CHECK(focused_text.find("this tab") != std::string::npos);
    CHECK(focused_text.find("1/3 done") != std::string::npos);
    CHECK(ColumnOf(focused_rows, "first") == 4);
    CHECK(ColumnOf(focused_rows, "second") == 4);
    CHECK(ColumnOf(focused_rows, "third") == 4);

    // Tab flips to the summary: one line per open tab WITH tasks, display
    // names from the focus seam, the focused one marked.
    REQUIRE(component->OnEvent(ftxui::Event::Tab));
    const std::string summary_text = ToText(component->Render());
    CHECK(summary_text.find("all tabs") != std::string::npos);
    CHECK(summary_text.find("▸ first tab") != std::string::npos);
    CHECK(summary_text.find("second tab  0/1  1 active") != std::string::npos);
    CHECK(summary_text.find("idle tab") == std::string::npos);   // no tasks: not "0/0"

    // Tab flips back.
    REQUIRE(component->OnEvent(ftxui::Event::Tab));
    CHECK(ToText(component->Render()).find("this tab") != std::string::npos);
}

TEST_CASE("the side view's summary keeps its counts in the 30-column column",
          "[checklist_view][panel][side]") {
    // The view lives in the side column now (ViewPlacement::Side): a long
    // tab name gives way, the counts it is there for stay.
    StreamApi api;
    StubFocus focus;
    focus.Set("s1", {{"t1", "s1", "a tab whose name is far too long for the column"}});
    api.SetList("s1", nlohmann::json::array({ItemJson(1, "other", "in_progress")}));
    auto theme = Theme::Parse(R"({"name":"t","colors":{}})", ColorDepth::Truecolor);
    auto feed = std::make_shared<ChecklistFeed>(&api, &focus, kFastTiming);
    ChecklistPanelView view(feed, &focus, nullptr);
    view.OnTheme(theme);
    CHECK(view.spec().placement == plugins::ViewPlacement::Side);
    ftxui::Component component = view.component();
    REQUIRE(WaitFor([&] { return feed->Session("s1").known; }));
    REQUIRE(component->OnEvent(ftxui::Event::Tab));

    auto screen = ftxui::Screen::Create(ftxui::Dimension::Fixed(30), ftxui::Dimension::Fixed(10));
    ftxui::Render(screen, component->Render());
    const std::string text = screen.ToString();
    CHECK(text.find("all tabs") != std::string::npos);
    CHECK(text.find("0/1  1 active") != std::string::npos);
    CHECK(text.find("a tab whose") != std::string::npos);
}

TEST_CASE("the panel degrades: unfetched, stale, empty and sessionless states",
          "[checklist_view][panel]") {
    StreamApi api;
    StubFocus focus;
    focus.Set("s1", {});
    api.SetFail(true);   // the seed cannot land yet

    auto theme = Theme::Parse(R"({"name":"t","colors":{}})", ColorDepth::Truecolor);
    auto feed = std::make_shared<ChecklistFeed>(&api, &focus, kFastTiming);
    ChecklistPanelView view(feed, &focus, nullptr);
    view.OnTheme(theme);
    ftxui::Component component = view.component();

    // Before anything is known: "fetching", never a blank or a crash.
    (void)feed->SegmentText("s1");   // the segment's focus hint
    CHECK(ToText(component->Render()).find("fetching") != std::string::npos);

    // A well-formed EMPTY list is "(no tasks)".
    api.Push(ChecklistPush("s1", nlohmann::json::array()));
    REQUIRE(WaitFor([&] { return feed->Session("s1").known; }));
    CHECK(ToText(component->Render()).find("no tasks") != std::string::npos);

    // A lost stream keeps what was known and says so.
    api.Push(ChecklistPush("s1", kThree));
    REQUIRE(WaitFor([&] { return feed->Session("s1").items.size() == 3; }));
    api.EndStream();
    REQUIRE(WaitFor([&] { return feed->Session("s1").stale; }));
    const std::string stale_text = ToText(component->Render());
    CHECK(stale_text.find("stale") != std::string::npos);
    CHECK(stale_text.find("first") != std::string::npos);

    // A sessionless tab says so rather than "fetching" forever.
    focus.Set("", {});
    CHECK(ToText(component->Render()).find("no session") != std::string::npos);
}

TEST_CASE("the panel says the server is not answering once fetching has gone on too long",
          "[checklist_view][panel]") {
    // "fetching…" forever could not be told from loading.
    StreamApi api;
    StubFocus focus;
    focus.Set("s1", {});
    api.SetFail(true);
    auto theme = Theme::Parse(R"({"name":"t","colors":{}})", ColorDepth::Truecolor);
    auto feed = std::make_shared<ChecklistFeed>(&api, &focus, kFastTiming);
    ChecklistPanelView view(feed, &focus, nullptr, std::chrono::milliseconds{0});
    view.OnTheme(theme);
    const std::string text = ToText(view.component()->Render());
    CHECK(text.find("fetching") == std::string::npos);
    CHECK(text.find("checklist") != std::string::npos);   // the cells skip paragraph gaps
}

TEST_CASE("while it says fetching, the panel asks for the frame that will say it is not",
          "[checklist_view][panel]") {
    // Nothing else changes when the bound passes: on an idle screen the
    // panel read "fetching…" until an unrelated redraw.
    class RedrawUi final : public plugins::HostUi {
    public:
        void RequestRedraw() override {}
        void RequestRedrawAfter(std::chrono::milliseconds delay) override { asked.push_back(delay); }
        void ShowView(const std::string&) override {}
        void CloseView(const std::string&) override {}
        void SetPanelVisible(const std::string&, bool) override {}
        void FocusPanel(const std::string&) override {}
        std::vector<plugins::KeyBindingInfo> KeyBindings() const override { return {}; }
        std::vector<minimal::client::CommandCatalogEntry> CommandCatalog() const override {
            return {};
        }
        std::vector<std::string> ThemeNames() const override { return {}; }
        std::vector<std::chrono::milliseconds> asked;
    } ui;
    StreamApi api;
    StubFocus focus;
    focus.Set("s1", {});
    api.SetFail(true);
    auto theme = Theme::Parse(R"({"name":"t","colors":{}})", ColorDepth::Truecolor);
    auto feed = std::make_shared<ChecklistFeed>(&api, &focus, kFastTiming);
    ChecklistPanelView view(feed, &focus, &ui, std::chrono::hours(1));
    view.OnTheme(theme);
    CHECK(ToText(view.component()->Render()).find("fetching") != std::string::npos);
    REQUIRE_FALSE(ui.asked.empty());
    CHECK(ui.asked.back() > std::chrono::minutes(59));
    CHECK(ui.asked.back() <= std::chrono::hours(1));
}

TEST_CASE("the checklist panel times each unanswered tab apart: a visit elsewhere restarts nothing",
          "[checklist_view][panel]") {
    StreamApi api;
    StubFocus focus;
    api.SetFail(true);   // nothing ever answers
    focus.Set("s1", {{"t1", "s1", "first", "", "", ""}, {"t2", "s2", "second", "", "", ""}});
    auto theme = Theme::Parse(R"({"name":"t","colors":{}})", ColorDepth::Truecolor);
    auto feed = std::make_shared<ChecklistFeed>(&api, &focus, kFastTiming);
    ChecklistPanelView view(feed, &focus, nullptr, std::chrono::milliseconds{250});
    view.OnTheme(theme);
    ftxui::Component component = view.component();
    // The first frame starts s1's wait. Only the far side of the wait is
    // asserted: past 300 ms a 250 ms wait has always run out, however slow
    // the machine, where "still fetching" right here would race it.
    (void)ToText(component->Render());
    std::this_thread::sleep_for(std::chrono::milliseconds{300});
    focus.Set("s2", {{"t1", "s1", "first", "", "", ""}, {"t2", "s2", "second", "", "", ""}});
    (void)ToText(component->Render());
    focus.Set("s1", {{"t1", "s1", "first", "", "", ""}, {"t2", "s2", "second", "", "", ""}});
    // s1 has waited past its time: a visit to s2 did not start it again.
    const std::string text = ToText(component->Render());
    CHECK(text.find("fetching") == std::string::npos);
    CHECK(text.find("checklist") != std::string::npos);
}

namespace {

class CountingUi final : public plugins::HostUi {
public:
    void RequestRedraw() override { ++redraws; }
    void RequestRedrawAfter(std::chrono::milliseconds) override {}
    void ShowView(const std::string&) override {}
    void CloseView(const std::string&) override {}
    void SetPanelVisible(const std::string&, bool) override {}
    void FocusPanel(const std::string&) override {}
    std::vector<plugins::KeyBindingInfo> KeyBindings() const override { return {}; }
    std::vector<minimal::client::CommandCatalogEntry> CommandCatalog() const override {
        return {};
    }
    std::vector<std::string> ThemeNames() const override { return {}; }
    std::atomic<int> redraws{0};
};

}  // namespace

TEST_CASE("a heartbeat that changes nothing asks for no frame", "[checklist_view][feed]") {
    StreamApi api;
    CountingUi ui;
    ChecklistFeed feed(&api, nullptr, kFastTiming);
    feed.SetHostUi(&ui);
    api.Push(ChecklistPush("s1", kThree));
    REQUIRE(WaitFor([&] { return feed.Session("s1").known && ui.redraws.load() > 0; }));
    const int after_push = ui.redraws.load();
    std::this_thread::sleep_for(100ms);   // ten heartbeats
    CHECK(ui.redraws.load() == after_push);
}

TEST_CASE("a lost stream draws its stale marks before the first poll answers",
          "[checklist_view][feed]") {
    // The marks were drawn only by the poll after them, which blocks for up
    // to its call's deadline: until then the old items read as current.
    StreamApi api;
    CountingUi ui;
    ChecklistFeed feed(&api, nullptr, kFastTiming);
    feed.SetHostUi(&ui);
    feed.SetFocus("s1");
    api.Push(ChecklistPush("s1", kThree));
    REQUIRE(WaitFor([&] { return feed.Session("s1").known && ui.redraws.load() > 0; }));
    api.SetHold(true);   // every call from here waits
    const int before = ui.redraws.load();
    api.EndStream();
    CHECK(WaitFor([&] { return feed.Session("s1").stale && ui.redraws.load() > before; }));
    api.SetHold(false);
}

TEST_CASE("a feed whose parser throws skips that payload and keeps running",
          "[checklist_view][feed]") {
    StreamApi api;
    plugins::SessionFeed<int>::Wire wire;
    wire.plugin = "checklist";
    wire.push_type = "checklist";
    wire.list_key = "checklists";
    wire.log_name = "test-feed";
    wire.parse = [](const nlohmann::json& payload) -> std::optional<std::vector<int>> {
        // .get<int>() on a string throws: a parser that trusts the wire.
        return std::vector<int>{payload.at("items").get<int>()};
    };
    plugins::SessionFeed<int> feed(&api, nullptr, wire, {20ms, 100ms, 400ms});
    (void)feed.Session("s1");   // starts the worker
    api.Push(R"({"type":"checklist","session_id":"s1","items":"not a number"})");
    api.Push(R"({"type":"checklist","session_id":"s1","items":7})");
    REQUIRE(WaitFor([&] { return feed.Session("s1").known; }));
    CHECK(feed.Session("s1").items == std::vector<int>{7});
}

TEST_CASE("the panel scrolls a list taller than itself, its banner and count in view",
          "[checklist_view][panel][regression]") {
    // Review: no key scrolled, and the stale banner sat inside the scrolled
    // rows, pushed out of view by a long list. (The host frames the whole
    // panel: there a long list still pushes the count below the fold.)
    StreamApi api;
    StubFocus focus;
    focus.Set("s1", {{"t1", "s1", "first tab"}});
    nlohmann::json items = nlohmann::json::array();
    for (int k = 1; k <= 40; ++k) items.push_back(ItemJson(k, "item-" + std::to_string(k), "pending"));
    api.SetList("s1", items);
    auto theme = Theme::Parse(R"({"name":"t","colors":{}})", ColorDepth::Truecolor);
    auto feed = std::make_shared<ChecklistFeed>(&api, &focus, kFastTiming);
    ChecklistPanelView view(feed, &focus, nullptr);
    view.OnTheme(theme);
    ftxui::Component component = view.component();
    REQUIRE(WaitFor([&] { return feed->Session("s1").items.size() == 40; }));
    const auto draw = [&] {
        auto screen = ftxui::Screen::Create(ftxui::Dimension::Fixed(30), ftxui::Dimension::Fixed(12));
        ftxui::Render(screen, component->Render());
        return screen.ToString();
    };
    const std::string top = draw();
    CHECK(top.find("item-1 ") != std::string::npos);
    CHECK(top.find("0/40 done") != std::string::npos);   // the count, below the rows

    REQUIRE(component->OnEvent(ftxui::Event::End));   // list.last
    const std::string bottom = draw();
    CHECK(bottom.find("item-40") != std::string::npos);
    CHECK(bottom.find("39 above") != std::string::npos);
    CHECK(bottom.find("0/40 done") != std::string::npos);
    REQUIRE(component->OnEvent(ftxui::Event::ArrowUp));
    CHECK(draw().find("item-39") != std::string::npos);
    REQUIRE(component->OnEvent(ftxui::Event::Home));   // back to the top
    CHECK(draw().find("item-1 ") != std::string::npos);
}

TEST_CASE("a scroll key while following starts from the item in progress, not the top",
          "[checklist_view][panel][regression]") {
    StreamApi api;
    StubFocus focus;
    focus.Set("s1", {{"t1", "s1", "first tab"}});
    nlohmann::json items = nlohmann::json::array();
    for (int k = 1; k <= 40; ++k) {
        items.push_back(ItemJson(k, "item-" + std::to_string(k), k == 30 ? "in_progress" : "pending"));
    }
    api.SetList("s1", items);
    auto theme = Theme::Parse(R"({"name":"t","colors":{}})", ColorDepth::Truecolor);
    auto feed = std::make_shared<ChecklistFeed>(&api, &focus, kFastTiming);
    ChecklistPanelView view(feed, &focus, nullptr);
    view.OnTheme(theme);
    ftxui::Component component = view.component();
    REQUIRE(WaitFor([&] { return feed->Session("s1").items.size() == 40; }));
    const auto draw = [&] {
        auto screen = ftxui::Screen::Create(ftxui::Dimension::Fixed(30), ftxui::Dimension::Fixed(12));
        ftxui::Render(screen, component->Render());
        return screen.ToString();
    };
    (void)draw();   // following item-30
    REQUIRE(component->OnEvent(ftxui::Event::ArrowDown));
    const std::string frame = draw();
    INFO(frame);
    CHECK(frame.find("item-31") != std::string::npos);
    CHECK(frame.find("item-1 ") == std::string::npos);
}

TEST_CASE("the summary says fetching, not \"no tabs with tasks\", before the tabs answered",
          "[checklist_view][panel][regression]") {
    StreamApi api;
    StubFocus focus;
    focus.Set("s1", {{"t1", "s1", "first tab"}});
    api.SetFail(true);   // nothing lands
    auto theme = Theme::Parse(R"({"name":"t","colors":{}})", ColorDepth::Truecolor);
    auto feed = std::make_shared<ChecklistFeed>(&api, &focus, kFastTiming);
    ChecklistPanelView view(feed, &focus, nullptr);
    view.OnTheme(theme);
    ftxui::Component component = view.component();
    REQUIRE(component->OnEvent(ftxui::Event::Tab));
    const std::string text = ToText(component->Render());
    CHECK(text.find("fetching") != std::string::npos);
    CHECK(text.find("no open tabs with tasks") == std::string::npos);
}
