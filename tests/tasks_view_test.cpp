// Tests for the tasks-view client plugin's testable halves: the pure wire
// model (tasks_model.hpp), the shared TasksFeed's stream-fed cache, and the
// panel and its finder on the kit's list widget (the real ui-kit). tasks_view_plugin.cpp (the extern "C" wiring)
// stays out, like every other bundled plugin.
//
// The feed runs a real worker thread against a scripted server; assertions
// on its state spin with a deadline rather than sleeping a fixed amount.

#include <algorithm>
#include <atomic>
#include <chrono>
#include <condition_variable>
#include <deque>
#include <map>
#include <mutex>
#include <string>
#include <string_view>
#include <thread>
#include <vector>

#include <catch2/catch_test_macros.hpp>

#include <ftxui/component/event.hpp>
#include <ftxui/dom/elements.hpp>
#include <ftxui/screen/screen.hpp>

#include <nlohmann/json.hpp>

#include "minimal/client/sdk/key_event_parser.hpp"
#include "minimal/client/sdk/theme.hpp"
#include "tasks_feed.hpp"
#include "tasks_list.hpp"
#include "tasks_model.hpp"
#include "tasks_panel_view.hpp"
#include "ui_kit.hpp"
#include "minimal/v1/session_service.pb.h"

using namespace std::chrono_literals;
using minimal::tasks_view::FormatElapsed;
using minimal::tasks_view::FormatSegmentText;
using minimal::tasks_view::ParseTasks;
using minimal::tasks_view::State;
using minimal::tasks_view::TasksFeed;
namespace plugins = minimal::client::plugins;

namespace {

std::string ToText(const ftxui::Element& element) {
    auto screen = ftxui::Screen::Create(ftxui::Dimension::Fixed(80), ftxui::Dimension::Fixed(12));
    ftxui::Render(screen, element);
    std::string text;
    for (int y = 0; y < screen.dimy(); ++y) {
        for (int x = 0; x < screen.dimx(); ++x) {
            // An untouched cell (a column's padding, a paragraph's word gap)
            // reads as empty: render it as the space the terminal shows.
            const auto& cell = screen.at(x, y);
            text += cell.empty() ? " " : cell;
        }
        text += "\n";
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

nlohmann::json TaskJson(const std::string& id, const std::string& state,
                        std::int64_t elapsed_ms = 0, const std::string& tool = "bash",
                        const std::string& label = "make test") {
    return {{"id", id},       {"tool_use_id", "call-" + id}, {"tool", tool}, {"label", label},
            {"pid", 7},       {"state", state},              {"elapsed_ms", elapsed_ms}};
}

// The tasks as a vector, not a json: `{TaskJson(...)}` with ONE element is a
// copy of the task under some compilers (AppleClang 17) and a one-element
// array under others -- a malformed push or list answer on macOS CI, where
// the single-task cases never filled.
std::string TasksPush(const std::string& session_id, const std::vector<nlohmann::json>& tasks) {
    return nlohmann::json{{"type", "tasks"}, {"session_id", session_id}, {"tasks", tasks}}.dump();
}

// A scripted tasks server: PluginSubscribe delivers queued pushes plus a
// heartbeat every 10 ms while idle, until EndStreamForGood (then it refuses);
// PluginCall answers "list" from a table.
class StreamApi final : public plugins::ClientApi {
public:
    std::optional<MessagePage> GetMessages(const std::string&, std::optional<std::int64_t>,
                                           int) override {
        return std::nullopt;
    }
    std::optional<std::string> PluginCall(const std::string& plugin, const std::string& method,
                                          const std::string& payload) override {
        std::lock_guard<std::mutex> lock(mtx_);
        last_plugin_ = plugin;
        if (method != "list") return std::nullopt;
        const auto body = nlohmann::json::parse(payload);
        auto sessions = nlohmann::json::array();
        for (const auto& [id, tasks] : lists_) {
            bool asked = false;
            for (const auto& wanted : body.at("session_ids")) asked = asked || wanted == id;
            if (asked) sessions.push_back({{"session_id", id}, {"tasks", tasks}});
        }
        return nlohmann::json{{"sessions", sessions}}.dump();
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
        const std::string& plugin, const std::string&, const std::string&,
        const std::function<bool(const std::string&)>& on_payload) override {
        std::unique_lock<std::mutex> lock(mtx_);
        last_plugin_ = plugin;
        for (;;) {
            cv_.wait_for(lock, 10ms, [this] { return end_ || !queue_.empty(); });
            if (end_) return minimal::client::SubscribeOutcome::kError;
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
    // The stream ends and stays down: a resubscribe is refused too (unlike
    // the one-shot EndStream of the checklist and cost feeds' stubs).
    void EndStreamForGood() {
        {
            std::lock_guard<std::mutex> lock(mtx_);
            end_ = true;
        }
        cv_.notify_all();
    }
    void SetList(const std::string& session_id, const std::vector<nlohmann::json>& tasks) {
        std::lock_guard<std::mutex> lock(mtx_);
        lists_[session_id] = tasks;   // TasksPush says why a vector
    }
    std::string LastPlugin() {
        std::lock_guard<std::mutex> lock(mtx_);
        return last_plugin_;
    }

private:
    std::mutex mtx_;
    std::condition_variable cv_;
    std::deque<std::string> queue_;
    bool end_ = false;
    std::string last_plugin_;
    std::map<std::string, nlohmann::json> lists_;
};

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

// Counts redraw-after requests (the panel's elapsed-time tick).
class StubUi final : public plugins::HostUi {
public:
    void RequestRedraw() override {}
    void RequestRedrawAfter(std::chrono::milliseconds) override { ++redraw_after; }
    void ShowView(const std::string&) override {}
    void CloseView(const std::string&) override {}
    void SetPanelVisible(const std::string&, bool) override {}
    void FocusPanel(const std::string&) override {}
    std::vector<plugins::KeyBindingInfo> KeyBindings() const override { return {}; }
    std::vector<minimal::client::CommandCatalogEntry> CommandCatalog() const override { return {}; }
    std::vector<std::string> ThemeNames() const override { return {}; }
    std::atomic<int> redraw_after{0};
};

// The feed reads the clock from its worker and the test thread: atomic.
struct ManualClock {
    std::atomic<std::int64_t> ms{0};
    TasksFeed::Clock fn() {
        return [this] { return std::chrono::steady_clock::time_point(std::chrono::milliseconds(ms.load())); };
    }
};

TasksFeed::Timing FastTiming(ManualClock* clock = nullptr) {
    TasksFeed::Timing timing{20ms, 100ms, 400ms};
    if (clock != nullptr) timing.now = clock->fn();
    return timing;
}

}  // namespace

// --- the pure model -------------------------------------------------------------

TEST_CASE("ParseTasks decodes the wire shape and rejects garbage", "[tasks_view]") {
    const auto body = nlohmann::json{
        {"tasks", {TaskJson("bg-1", "running", 1500), TaskJson("py-2", "timed_out", 0, "python_exec")}}};
    auto tasks = ParseTasks(body);
    REQUIRE(tasks.has_value());
    REQUIRE(tasks->size() == 2);
    CHECK((*tasks)[0].id == "bg-1");
    CHECK((*tasks)[0].state == State::Running);
    CHECK((*tasks)[0].elapsed_ms == 1500);
    CHECK((*tasks)[0].pid == 7);
    CHECK((*tasks)[0].label == "make test");
    CHECK((*tasks)[1].state == State::TimedOut);
    CHECK((*tasks)[1].tool == "python_exec");

    CHECK(ParseTasks(nlohmann::json::parse(R"({"tasks":[]})"))->empty());  // a real answer
    CHECK_FALSE(ParseTasks(nlohmann::json::parse(R"("x")")).has_value());
    CHECK_FALSE(ParseTasks(nlohmann::json::parse(R"({"no":1})")).has_value());
    CHECK_FALSE(ParseTasks(nlohmann::json::parse(R"({"tasks":[{"state":"running"}]})")).has_value());
}

TEST_CASE("elapsed time and the segment text format compactly", "[tasks_view]") {
    CHECK(FormatElapsed(0) == "0s");
    CHECK(FormatElapsed(42'900) == "42s");
    CHECK(FormatElapsed(187'000) == "3m07s");
    CHECK(FormatElapsed(3'720'000) == "1h02m");
    CHECK(FormatElapsed(-5) == "0s");

    auto tasks = *ParseTasks(nlohmann::json{
        {"tasks", {TaskJson("a", "running"), TaskJson("b", "running"), TaskJson("c", "completed")}}});
    CHECK(FormatSegmentText(tasks) == "bg 2");
    tasks.resize(0);
    CHECK(FormatSegmentText(tasks).empty());
    tasks = *ParseTasks(nlohmann::json{{"tasks", {TaskJson("c", "failed")}}});
    CHECK(FormatSegmentText(tasks).empty());  // only finished: nothing happening now
}

// --- the feed -------------------------------------------------------------------

TEST_CASE("the feed caches pushes and advances a running task's elapsed time", "[tasks_view]") {
    StreamApi api;
    ManualClock clock;
    clock.ms = 1'000'000;
    TasksFeed feed(&api, nullptr, FastTiming(&clock));

    api.Push(TasksPush("s1", {TaskJson("bg-1", "running", 2000), TaskJson("bg-0", "completed", 900)}));
    REQUIRE(WaitFor([&] { return feed.Session("s1").known; }));
    CHECK(api.LastPlugin() == "tasks");
    CHECK(feed.SegmentText("s1") == "bg 1");

    clock.ms += 5000;
    auto snapshot = feed.Session("s1");
    REQUIRE(snapshot.tasks.size() == 2);
    CHECK(snapshot.tasks[0].elapsed_ms == 7000);  // 2 s at the push + 5 s since
    CHECK(snapshot.tasks[1].elapsed_ms == 900);   // finished: frozen

    // An empty push is authoritative: no tasks left.
    api.Push(TasksPush("s1", {}));
    REQUIRE(WaitFor([&] { return feed.Session("s1").tasks.empty(); }));
    CHECK(feed.SegmentText("s1").empty());
}

TEST_CASE("the feed seeds open tabs with a list call and polls once the stream is lost",
          "[tasks_view]") {
    StreamApi api;
    api.SetList("s2", {TaskJson("bg-5", "running")});
    StubFocus focus;
    focus.Set("s2", {plugins::TabInfo{"t2", "s2", "tab two", "", ""}});
    TasksFeed feed(&api, &focus, FastTiming());

    REQUIRE(WaitFor([&] { return feed.Session("s2").tasks.size() == 1; }));
    CHECK_FALSE(feed.Session("s2").stale);

    // A change no push announces: while the stream is live it is never
    // asked for, and with the stream down for good no resubscribe seeds it
    // either -- only the fallback poll can see it. Made before the stream
    // goes: set after, a poll that ran first saw the old list, and the
    // resubscribe after the fallback period had no reason to ask again
    // (macOS CI).
    api.SetList("s2", {TaskJson("bg-5", "running"), TaskJson("bg-6", "running")});
    api.EndStreamForGood();
    REQUIRE(WaitFor([&] { return feed.Session("s2").tasks.size() == 2; }));
    // The tasks, not the segment: each refused resubscribe marks the entry
    // stale again until the next poll, so its text may carry the marker.
    const auto snapshot = feed.Session("s2");
    REQUIRE(snapshot.tasks.size() == 2);
    CHECK(snapshot.tasks[1].id == "bg-6");
}

// --- the panel and its finder (on the kit's list widget) --------------------------

namespace {

// keybindings.json as fresh: every declared action on its default.
class DefaultKeys final : public plugins::ActionKeys {
public:
    DefaultKeys() {
        for (const auto& action : minimal::tasks_view::TasksActions()) {
            bound_[action.id] = action.default_key;
        }
    }
    bool Matches(std::string_view action, const ftxui::Event& event) const override {
        const auto it = bound_.find(std::string(action));
        if (it == bound_.end()) return false;
        const auto events = minimal::client::ParseKeySpec(it->second);
        return std::find(events.begin(), events.end(), event) != events.end();
    }
    std::string KeyFor(std::string_view action) const override {
        const auto it = bound_.find(std::string(action));
        return it == bound_.end() ? std::string() : it->second;
    }

private:
    std::map<std::string, std::string> bound_;
};

// OpenSession focuses the session, as the host does.
class FocusingActions final : public plugins::HostActions {
public:
    explicit FocusingActions(StubFocus& focus) : focus_(focus) {}
    void InsertPrompt(const std::string&) override {}
    void SetTheme(const std::string&) override {}
    void ChooseAgent(const std::string&) override {}
    void ChooseModel(const std::string&) override {}
    void ChooseDefaultModel(const std::string&) override {}
    void ChooseDefaultAgent(const std::string&) override {}
    void SetSubagentModel(const std::string&) override {}
    void NewTab() override {}
    void OpenSession(const std::string& session_id, bool) override {
        focus_.Set(session_id, focus_.Tabs());
    }
    void SelectMember(const std::string&) override {}
    void SetClientPluginEnabled(const std::string&, bool,
                                std::function<void(const std::string&)>) override {}

private:
    StubFocus& focus_;
};

struct Views {
    minimal::client::ui_kit::UiKit kit;
    DefaultKeys keys;
    std::shared_ptr<minimal::tasks_view::TasksList> list;
    std::unique_ptr<minimal::tasks_view::TasksPanelView> panel;
    std::unique_ptr<minimal::tasks_view::TasksFinderView> finder;

    Views(std::shared_ptr<TasksFeed> feed, StubFocus& focus, StubUi& ui,
          std::chrono::milliseconds unavailable_after = minimal::tasks_view::kUnavailableAfter,
          plugins::HostActions* actions = nullptr) {
        list = std::make_shared<minimal::tasks_view::TasksList>(std::move(feed), &focus, &ui,
                                                                actions, unavailable_after);
        const minimal::tasks_view::TasksViewSeams seams{&focus, &ui, &kit, &keys, nullptr};
        panel = std::make_unique<minimal::tasks_view::TasksPanelView>(list, seams);
        finder = std::make_unique<minimal::tasks_view::TasksFinderView>(list, seams);
    }
};

ftxui::Event Key(const std::string& spec) { return minimal::client::ParseKeySpec(spec).at(0); }

}  // namespace

TEST_CASE("the panel lists the focused tab's tasks and ticks while one runs", "[tasks_view]") {
    StreamApi api;
    StubFocus focus;
    StubUi ui;
    focus.Set("s1", {plugins::TabInfo{"t1", "s1", "first", "", ""},
                     plugins::TabInfo{"t2", "s2", "second", "", ""}});
    auto feed = std::make_shared<TasksFeed>(&api, &focus, FastTiming());
    Views views(feed, focus, ui);
    CHECK(views.panel->spec().id == "tasks.panel");

    api.Push(TasksPush("s1", {TaskJson("bg-1", "running", 65'000, "bash", "npm run build"),
                              TaskJson("py-2", "failed", 3000, "python_exec", "train()")}));
    api.Push(TasksPush("s2", {TaskJson("bg-3", "completed")}));
    // The pushed tasks themselves, not just `known`: the first heartbeat's
    // seed can answer a session with the stub's empty list before its push
    // lands, and a render in between drew "second" with no tasks (CI flake).
    REQUIRE(WaitFor([&] {
        return feed->Session("s1").tasks.size() == 2 && feed->Session("s2").tasks.size() == 1;
    }));

    const auto panel = views.panel->component();
    auto text = ToText(panel->Render());
    CHECK(text.find("scope: this tab") != std::string::npos);
    CHECK(text.find("running 1m0") != std::string::npos);
    CHECK(text.find("npm run build") != std::string::npos);
    CHECK(text.find("failed 3s") != std::string::npos);
    CHECK(text.find("python_exec") != std::string::npos);
    CHECK(text.find("1 running, 1 finished") != std::string::npos);
    CHECK(ui.redraw_after > 0);

    // The scope, by its own key: every tab, one row each, unfolding to its
    // tasks.
    REQUIRE(panel->OnEvent(Key("ctrl+a")));
    text = ToText(panel->Render());
    CHECK(text.find("scope: all tabs") != std::string::npos);
    CHECK(text.find("first (this tab)  1 running  1 finished") != std::string::npos);
    CHECK(text.find("second  1 finished") != std::string::npos);
    CHECK(text.find("make test") == std::string::npos);
    REQUIRE(panel->OnEvent(ftxui::Event::ArrowDown));
    REQUIRE(panel->OnEvent(ftxui::Event::ArrowRight));
    text = ToText(panel->Render());
    CHECK(text.find("make test") != std::string::npos);
    CHECK(text.find("done 0s") != std::string::npos);
    // Tab + Space reach the same drop-down.
    REQUIRE(panel->OnEvent(ftxui::Event::Tab));
    REQUIRE(panel->OnEvent(ftxui::Event::Character(" ")));
    REQUIRE(panel->OnEvent(ftxui::Event::ArrowUp));
    REQUIRE(panel->OnEvent(ftxui::Event::Return));
    CHECK(ToText(panel->Render()).find("scope: this tab") != std::string::npos);
}

TEST_CASE("the tasks panel filters by state, its finder by text, each session its own",
          "[tasks_view]") {
    StreamApi api;
    StubFocus focus;
    StubUi ui;
    focus.Set("s1", {plugins::TabInfo{"t1", "s1", "first", "", ""},
                     plugins::TabInfo{"t2", "s2", "second", "", ""}});
    auto feed = std::make_shared<TasksFeed>(&api, &focus, FastTiming());
    Views views(feed, focus, ui);
    api.Push(TasksPush("s1", {TaskJson("bg-1", "running", 1000, "bash", "npm run build"),
                              TaskJson("py-2", "failed", 3000, "python_exec", "train()"),
                              TaskJson("bg-4", "completed", 500, "bash", "ls")}));
    api.Push(TasksPush("s2", {TaskJson("bg-3", "running", 0, "bash", "sleep 9")}));
    REQUIRE(WaitFor([&] {
        return feed->Session("s1").tasks.size() == 3 && feed->Session("s2").tasks.size() == 1;
    }));
    const auto panel = views.panel->component();
    const auto finder = views.finder->component();
    CHECK(views.finder->spec().placement == plugins::ViewPlacement::Modal);
    CHECK(views.finder->spec().default_keybinding.empty());

    // A chip by its key: the running ones go.
    REQUIRE(panel->OnEvent(Key("ctrl+r")));
    auto text = ToText(panel->Render());
    CHECK(text.find("[ ] running") != std::string::npos);
    CHECK(text.find("npm run build") == std::string::npos);
    CHECK(text.find("train()") != std::string::npos);

    // The finder takes the text; the panel shows what it is filtered by.
    REQUIRE(finder->OnEvent(ftxui::Event::Character("t")));
    REQUIRE(finder->OnEvent(ftxui::Event::Character("r")));
    text = ToText(finder->Render());
    CHECK(text.find("train()") != std::string::npos);
    CHECK(text.find(" ls ") == std::string::npos);
    text = ToText(panel->Render());
    CHECK(text.find("/ tr") != std::string::npos);
    CHECK(text.find("train()") != std::string::npos);
    // The finder's root keeps Escape from the modal host while it has text.
    const auto* aware = dynamic_cast<const minimal::client::EscapeAware*>(finder.get());
    REQUIRE(aware != nullptr);
    CHECK(aware->WantsEscape());

    // Another session: its own state, the defaults.
    focus.Set("s2", {plugins::TabInfo{"t1", "s1", "first", "", ""},
                     plugins::TabInfo{"t2", "s2", "second", "", ""}});
    text = ToText(panel->Render());
    CHECK(text.find("sleep 9") != std::string::npos);
    CHECK(text.find("[x] running") != std::string::npos);
    CHECK(text.find("/ tr") == std::string::npos);
    // Back: as it was left.
    focus.Set("s1", {plugins::TabInfo{"t1", "s1", "first", "", ""},
                     plugins::TabInfo{"t2", "s2", "second", "", ""}});
    text = ToText(panel->Render());
    CHECK(text.find("[ ] running") != std::string::npos);
    CHECK(text.find("/ tr") != std::string::npos);

    // No text field in the panel: a printable key is declined (the host
    // gives it to the prompt), and so is Escape.
    CHECK_FALSE(panel->OnEvent(ftxui::Event::Character("x")));
    CHECK_FALSE(panel->OnEvent(ftxui::Event::Escape));
}

TEST_CASE("the tasks views declare their keys: the list's and the filters'", "[tasks_view]") {
    StubFocus focus;
    StubUi ui;
    auto feed = std::make_shared<TasksFeed>(nullptr, &focus, FastTiming());
    Views views(feed, focus, ui);
    std::map<std::string, std::string> defaults;
    for (const auto& action : views.panel->spec().actions) defaults[action.id] = action.default_key;
    // The finder answers the same keys.
    CHECK(views.finder->spec().actions.size() == views.panel->spec().actions.size());
    CHECK(defaults.at("list.down") == "down");
    CHECK(defaults.at("list.find") == "/");
    CHECK(defaults.at("tasks.panel.running") == "ctrl+r");
    CHECK(defaults.at("tasks.panel.scope") == "ctrl+a");
    for (const auto& [id, key] : defaults) {
        // None of the prompt's word keys (macOS Option+arrow, alt+b/f).
        CHECK(key != "alt+left");
        CHECK(key != "alt+right");
        CHECK(key != "alt+b");
        CHECK(key != "alt+f");
        CHECK_FALSE(minimal::client::ParseKeySpec(key).empty());   // every default parses
    }
}

TEST_CASE("the panel says when the tab has no background tasks", "[tasks_view]") {
    StreamApi api;
    StubFocus focus;
    StubUi ui;
    focus.Set("s1", {plugins::TabInfo{"t1", "s1", "first", "", ""}});
    auto feed = std::make_shared<TasksFeed>(&api, &focus, FastTiming());
    Views views(feed, focus, ui);

    api.Push(TasksPush("s1", {}));
    REQUIRE(WaitFor([&] { return feed->Session("s1").known; }));
    const auto text = ToText(views.panel->component()->Render());
    CHECK(text.find("(no background tasks)") != std::string::npos);
    CHECK(ui.redraw_after == 0);  // nothing running, nothing to tick
}

TEST_CASE("the tasks panel says the server is not answering once fetching goes on too long",
          "[tasks_view]") {
    // "fetching…" forever could not be told from loading.
    StubFocus focus;
    StubUi ui;
    focus.Set("s1", {plugins::TabInfo{"t1", "s1", "first", "", ""}});
    // No api: nothing ever arrives, as with the server plugin disabled.
    auto feed = std::make_shared<TasksFeed>(nullptr, &focus, FastTiming());
    Views patient(feed, focus, ui);
    CHECK(ToText(patient.panel->component()->Render()).find("fetching") != std::string::npos);
    // The switch to "not answering" comes with no event: a frame is asked
    // for, and asked again on the next frame while "fetching" shows.
    const int asked = ui.redraw_after.load();
    CHECK(asked > 0);
    ToText(patient.panel->component()->Render());
    CHECK(ui.redraw_after.load() > asked);
    Views views(feed, focus, ui, std::chrono::milliseconds{0});
    const auto text = ToText(views.panel->component()->Render());
    CHECK(text.find("fetching") == std::string::npos);
    CHECK(text.find("no answer from") != std::string::npos);
}

TEST_CASE("a task whose label changes is redrawn with it", "[tasks_view][regression]") {
    StreamApi api;
    StubFocus focus;
    StubUi ui;
    focus.Set("s1", {plugins::TabInfo{"t1", "s1", "first", "", "", ""}});
    auto feed = std::make_shared<TasksFeed>(&api, &focus, FastTiming());
    Views views(feed, focus, ui);
    const auto panel = views.panel->component();
    api.Push(TasksPush("s1", {TaskJson("bg-1", "completed", 500, "bash", "first label")}));
    REQUIRE(WaitFor([&] { return ToText(panel->Render()).find("first label") != std::string::npos; }));
    api.Push(TasksPush("s1", {TaskJson("bg-1", "completed", 500, "bash", "second label")}));
    REQUIRE(WaitFor([&] {
        const auto tasks = feed->Session("s1").tasks;
        return !tasks.empty() && tasks[0].label == "second label";
    }));
    CHECK(ToText(panel->Render()).find("second label") != std::string::npos);
}

TEST_CASE("a task's label stays one row; two tabs of one session list it once",
          "[tasks_view][regression]") {
    StreamApi api;
    StubFocus focus;
    StubUi ui;
    focus.Set("s1", {plugins::TabInfo{"t1", "s1", "first", "", "", ""},
                     plugins::TabInfo{"t2", "s1", "first", "", "", ""}});
    auto feed = std::make_shared<TasksFeed>(&api, &focus, FastTiming());
    Views views(feed, focus, ui);
    const auto panel = views.panel->component();
    api.Push(TasksPush("s1", {TaskJson("bg-1", "completed", 500, "bash", "make\n\tcheck"),
                              TaskJson("bg-1", "completed", 500, "python_exec", "twin")}));
    REQUIRE(WaitFor([&] { return feed->Session("s1").tasks.size() == 2; }));
    auto text = ToText(panel->Render());
    INFO(text);
    CHECK(text.find("make  check") != std::string::npos);
    CHECK(text.find("twin") != std::string::npos);   // same id, another tool: its own row
    REQUIRE(panel->OnEvent(Key("ctrl+a")));
    text = ToText(panel->Render());
    std::size_t rows = 0;
    for (auto at = text.find("first"); at != std::string::npos; at = text.find("first", at + 1)) {
        ++rows;
    }
    CHECK(rows == 1);
}

TEST_CASE("a task of another tab chosen keeps the cursor once that tab is focused",
          "[tasks_view][regression]") {
    StreamApi api;
    StubFocus focus;
    StubUi ui;
    FocusingActions actions(focus);
    focus.Set("s1", {plugins::TabInfo{"t1", "s1", "first", "", "", ""},
                     plugins::TabInfo{"t2", "s2", "second", "", "", ""}});
    auto feed = std::make_shared<TasksFeed>(&api, &focus, FastTiming());
    Views views(feed, focus, ui, minimal::tasks_view::kUnavailableAfter, &actions);
    const auto panel = views.panel->component();
    api.Push(TasksPush("s1", {TaskJson("bg-1", "completed")}));
    api.Push(TasksPush("s2", {TaskJson("bg-2", "completed"), TaskJson("bg-3", "completed")}));
    REQUIRE(WaitFor([&] {
        return feed->Session("s1").tasks.size() == 1 && feed->Session("s2").tasks.size() == 2;
    }));
    REQUIRE(panel->OnEvent(Key("ctrl+a")));         // every tab
    (void)ToText(panel->Render());
    REQUIRE(panel->OnEvent(ftxui::Event::ArrowDown));   // "second"
    REQUIRE(panel->OnEvent(ftxui::Event::ArrowRight));  // its tasks
    (void)ToText(panel->Render());
    REQUIRE(panel->OnEvent(ftxui::Event::ArrowDown));   // bg-2
    REQUIRE(panel->OnEvent(ftxui::Event::ArrowDown));   // bg-3
    REQUIRE(panel->OnEvent(ftxui::Event::Return));
    REQUIRE(focus.FocusedSessionId() == "s2");
    (void)ToText(panel->Render());                     // follows the focus to s2
    const auto& model = *views.list->model();
    REQUIRE(model.Selected() >= 0);
    CHECK(model.Lines()[static_cast<std::size_t>(model.Selected())].row.id.find("bg-3") !=
          std::string::npos);
}

TEST_CASE("each unanswered tab waits its own time; switching between two restarts neither",
          "[tasks_view]") {
    StubFocus focus;
    StubUi ui;
    const std::vector<plugins::TabInfo> tabs{plugins::TabInfo{"t1", "s1", "first", "", "", ""},
                                             plugins::TabInfo{"t2", "s2", "second", "", "", ""}};
    focus.Set("s1", tabs);
    auto feed = std::make_shared<TasksFeed>(nullptr, &focus, FastTiming());
    Views views(feed, focus, ui, 250ms);
    const auto panel = views.panel->component();
    // The first frame starts s1's wait. Only the far side of the wait is
    // asserted: past 300 ms a 250 ms wait has always run out, however slow
    // the machine, where "still fetching" right here would race it.
    (void)ToText(panel->Render());
    std::this_thread::sleep_for(300ms);
    focus.Set("s2", tabs);
    (void)ToText(panel->Render());
    focus.Set("s1", tabs);
    // s1 has waited past its time: a visit to s2 did not start it again.
    CHECK(ToText(panel->Render()).find("no answer from") != std::string::npos);
}

TEST_CASE("all tabs with no answer yet says fetching, not that there are no tasks",
          "[tasks_view]") {
    StubFocus focus;
    StubUi ui;
    focus.Set("s1", {plugins::TabInfo{"t1", "s1", "first", "", "", ""}});
    auto feed = std::make_shared<TasksFeed>(nullptr, &focus, FastTiming());
    Views views(feed, focus, ui);
    const auto panel = views.panel->component();
    REQUIRE(panel->OnEvent(Key("ctrl+a")));   // every open tab
    const auto text = ToText(panel->Render());
    CHECK(text.find("fetching") != std::string::npos);
    CHECK(text.find("no open tabs") == std::string::npos);
}
