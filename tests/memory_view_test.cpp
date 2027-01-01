// memory-view: the endpoint answers decode, rows say what each entry is and
// costs, and the component lists, opens and deletes through a fake endpoint.

#include <catch2/catch_test_macros.hpp>

#include <atomic>
#include <chrono>
#include <cstdint>
#include <condition_variable>
#include <mutex>
#include <thread>

#include <nlohmann/json.hpp>

#include "minimal/testing/client/ftxui_harness.hpp"
#include "memory_view.hpp"
#include "memory_view_model.hpp"
#include "minimal/client/sdk/json_fields.hpp"
#include "widget_kit_fixture.hpp"
#include "minimal/v1/session_service.pb.h"

using namespace minimal::memory_view;
using namespace std::chrono_literals;
using nlohmann::json;

namespace {

const char* kListing = R"({
  "budget": {"used": 120, "total": 3000},
  "project_root": "/p", "project_trusted": true,
  "entries": [
    {"name": "ci", "type": "fact", "scope": "project", "pinned": false, "tokens": 12,
     "description": "CI runs on buildkite", "preview": "Not GitHub Actions."},
    {"name": "house-style", "type": "fact", "scope": "global", "pinned": true, "tokens": 90,
     "description": "how code is written", "preview": "Small diffs."},
    {"name": "bisect", "type": "skill", "scope": "project", "pinned": false, "tokens": 18,
     "description": "find a regression", "preview": "1. git bisect start"},
    {"name": "broken", "type": "fact", "scope": "project", "pinned": false, "tokens": 0,
     "description": "", "preview": "", "error": "missing frontmatter block"}
  ]})";

}  // namespace

TEST_CASE("memory-view: list and entry answers decode; other shapes do not", "[memory_view]") {
    const auto listing = ParseListing(kListing);
    REQUIRE(listing.has_value());
    CHECK(listing->used == 120);
    CHECK(listing->total == 3000);
    REQUIRE(listing->entries.size() == 4);
    CHECK(listing->entries[1].pinned);
    CHECK(listing->entries[3].error == "missing frontmatter block");
    CHECK_FALSE(ParseListing("[]").has_value());
    CHECK_FALSE(ParseListing("not json").has_value());

    const auto entry = ParseEntry(
        R"({"entry": {"name": "ci", "type": "fact", "scope": "project", "tokens": 12,
            "description": "d", "body": "full\ntext\n", "path": "/p/.minimal/memory/ci.md"}})");
    REQUIRE(entry.has_value());
    CHECK(entry->body == "full\ntext\n");
    CHECK_FALSE(ParseEntry(R"({"error": "no such entry"})").has_value());

    const auto key = KeyFromRowId(RowId(listing->entries[2]));
    REQUIRE(key.has_value());
    CHECK(key->name == "bisect");
    CHECK(key->type == "skill");
    CHECK(key->scope == "project");
    CHECK_FALSE(KeyFromRowId("no-slashes").has_value());
}

TEST_CASE("memory-view: a mistyped field reads as absent instead of throwing", "[memory_view]") {
    // json::value() threw type_error on a mistyped member, out of the feed's
    // worker and past the reset of its in-flight mark: the view stayed
    // "loading" for good.
    std::optional<Listing> listing;
    CHECK_NOTHROW(listing = ParseListing(
                      R"({"budget": {"used": "lots", "total": 3000}, "project_trusted": 1,
                          "entries": [{"name": "ci", "pinned": "yes", "tokens": "12",
                                       "type": 3}]})"));
    REQUIRE(listing.has_value());
    CHECK(listing->used == 0);
    CHECK(listing->total == 3000);
    CHECK_FALSE(listing->project_trusted);
    REQUIRE(listing->entries.size() == 1);
    CHECK_FALSE(listing->entries[0].pinned);
    CHECK(listing->entries[0].tokens == 0);
    CHECK(listing->entries[0].type == "fact");
    CHECK_NOTHROW(ParseEntry(R"({"entry": {"name": "ci", "body": 7}})"));
}

TEST_CASE("memory-view: rows show type, scope, pin, cost and preview, and filter", "[memory_view]") {
    const auto listing = *ParseListing(kListing);
    const auto rows = BuildRows(listing, "");
    REQUIRE(rows.size() == 4);
    CHECK(rows[0].label ==
          "fact   project    12 tok      ci -- CI runs on buildkite  · Not GitHub Actions.");
    CHECK(rows[1].label ==
          "fact   global     90 tok  pin house-style -- how code is written  · Small diffs.");
    CHECK(rows[2].label.rfind("skill  project", 0) == 0);
    CHECK(rows[3].label == "fact   project     0 tok      broken -- unreadable: missing frontmatter block");
    CHECK(rows[3].detail.empty());
    CHECK(BuildRows(listing, "Small diffs").empty());  // the filter skips previews

    CHECK(BuildRows(listing, "SKILL").size() == 1);
    CHECK(BuildRows(listing, "buildkite").size() == 1);
    CHECK(BuildRows(listing, "global").size() == 1);

    CHECK(ListTitle(listing) == "memory · 120 / 3000 tokens");
    Listing over = listing;
    over.used = 3100;
    CHECK(ListTitle(over) == "memory · 3100 / 3000 tokens (over budget)");
    CHECK(ListNote(listing).empty());
    Listing untrusted = listing;
    untrusted.project_trusted = false;
    untrusted.untrusted_entries = 3;
    CHECK(ListNote(untrusted) == "project not trusted: 3 entries not loaded (/trust-directory)");
    Listing sessionless;
    CHECK(ListNote(sessionless) == "no project: global entries only");
    // Entries past the server's scan cap are said, beside any other note.
    Listing capped = listing;
    capped.not_loaded = 4;
    CHECK(ListNote(capped) == "4 more not loaded (too many to read)");
    untrusted.not_loaded = 1;
    CHECK(ListNote(untrusted) == "project not trusted: 3 entries not loaded (/trust-directory) · "
                                 "1 more not loaded (too many to read)");
}

namespace {

class FakeApi final : public minimal::client::plugins::ClientApi {
public:
    std::optional<MessagePage> GetMessages(const std::string&, std::optional<std::int64_t>,
                                           int) override {
        return std::nullopt;
    }
    std::optional<std::string> PluginCall(const std::string& plugin, const std::string& method,
                                          const std::string& payload) override {
        std::lock_guard<std::mutex> lock(mtx_);
        calls_.push_back(plugin + " " + method + " " + payload);
        cv_.notify_all();
        if (unavailable) return std::nullopt;
        if (method == "list") return deleted_ ? R"({"entries": []})" : kListing;
        if (method == "get") {
            return json{{"entry",
                         {{"name", "ci"}, {"type", "fact"}, {"scope", "project"}, {"tokens", 12},
                          {"description", "CI runs on buildkite"},
                          {"body", body},
                          {"path", "/p/.minimal/memory/ci.md"}}}}
                .dump();
        }
        if (method == "delete") {
            deleted_ = true;
            return R"({"ok": true})";
        }
        return std::nullopt;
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
        const std::function<bool(const std::string&)>&) override {
        return minimal::client::SubscribeOutcome::kError;
    }

    std::atomic<bool> unavailable{false};   // every call answers nothing
    std::string body = "Not GitHub Actions.\nBuildkite since 2025.\n";   // set before the get

    std::vector<std::string> WaitFor(std::size_t count) {
        std::unique_lock<std::mutex> lock(mtx_);
        cv_.wait_for(lock, 5s, [&] { return calls_.size() >= count; });
        return calls_;
    }

private:
    std::mutex mtx_;
    std::condition_variable cv_;
    std::vector<std::string> calls_;
    bool deleted_ = false;
};

class FakeFocus final : public minimal::client::plugins::FocusProvider {
public:
    std::string FocusedSessionId() const override { return "s1"; }
    std::vector<minimal::client::plugins::TabInfo> Tabs() const override { return {}; }
};

class SwitchingFocus final : public minimal::client::plugins::FocusProvider {
public:
    std::string FocusedSessionId() const override { return session; }
    std::vector<minimal::client::plugins::TabInfo> Tabs() const override { return {}; }
    std::string session = "s1";
};

// Renders until `needle` shows (the feed answers on its own thread).
std::string FrameWith(const ftxui::Component& component, const std::string& needle) {
    std::string frame;
    for (int i = 0; i < 500; ++i) {
        frame = minimal::testing::RenderFrame(component, 120, 30);
        if (frame.find(needle) != std::string::npos) break;
        std::this_thread::sleep_for(5ms);
    }
    return frame;
}

}  // namespace

TEST_CASE("memory-view: the component lists, opens an entry and deletes after confirming",
          "[memory_view]") {
    FakeApi api;
    FakeFocus focus;
    minimal::client::Theme theme;
    auto feed = std::make_shared<MemoryFeed>(&api, &focus, nullptr);
    auto component = MemoryView::MakeComponent(feed, &minimal_test::CoreWidgetKit(), &theme, nullptr);
    feed->Refresh();

    std::string frame = FrameWith(component, "house-style");
    CHECK(frame.find("120 / 3000 tokens") != std::string::npos);
    CHECK(api.WaitFor(1)[0] == R"(memory list {"session_id":"s1"})");

    // Enter on the first row opens it; Escape steps back instead of closing.
    minimal::testing::SendEvent(component, ftxui::Event::Return);
    frame = FrameWith(component, "Buildkite since 2025.");
    CHECK(frame.find("/p/.minimal/memory/ci.md") != std::string::npos);
    auto* aware = dynamic_cast<minimal::client::EscapeAware*>(component.get());
    REQUIRE(aware != nullptr);
    CHECK(aware->WantsEscape());
    // The body is its lines: one line down leaves the first behind.
    CHECK(frame.find("Not GitHub Actions.") != std::string::npos);
    minimal::testing::SendEvent(component, ftxui::Event::ArrowDown);
    frame = minimal::testing::RenderFrame(component, 120, 30);
    CHECK(frame.find("Not GitHub Actions.") == std::string::npos);
    CHECK(frame.find("Buildkite since 2025.") != std::string::npos);

    // d asks; n goes back to the entry; d, y deletes and the list refreshes.
    minimal::testing::SendEvent(component, ftxui::Event::Character('d'));
    CHECK(minimal::testing::RenderFrame(component, 120, 30).find("delete memory entry?") !=
          std::string::npos);
    minimal::testing::SendEvent(component, ftxui::Event::Character('n'));
    CHECK(minimal::testing::RenderFrame(component, 120, 30).find("Buildkite since 2025.") !=
          std::string::npos);
    minimal::testing::SendEvent(component, ftxui::Event::Character('d'));
    minimal::testing::SendEvent(component, ftxui::Event::Character('y'));
    const auto calls = api.WaitFor(4);  // list, get, delete, list
    REQUIRE(calls.size() >= 4);
    CHECK(calls[2] == R"(memory delete {"name":"ci","scope":"project","session_id":"s1","type":"fact"})");
    CHECK(FrameWith(component, "nothing saved").find("nothing saved") != std::string::npos);
    CHECK_FALSE(aware->WantsEscape());
}

TEST_CASE("memory-view: a reopen starts at the list, not a confirmation left up",
          "[memory_view]") {
    FakeApi api;
    FakeFocus focus;
    minimal::client::Theme theme;
    auto feed = std::make_shared<MemoryFeed>(&api, &focus, nullptr);
    auto component = MemoryView::MakeComponent(feed, &minimal_test::CoreWidgetKit(), &theme, nullptr);
    feed->Refresh();
    FrameWith(component, "house-style");
    minimal::testing::SendEvent(component, ftxui::Event::Return);
    FrameWith(component, "Buildkite since 2025.");
    minimal::testing::SendEvent(component, ftxui::Event::Character('d'));
    REQUIRE(minimal::testing::RenderFrame(component, 120, 30).find("delete memory entry?") !=
            std::string::npos);
    feed->Refresh();   // the view closed and opened again (OnShow)
    const std::string frame = minimal::testing::RenderFrame(component, 120, 30);
    CHECK(frame.find("delete memory entry?") == std::string::npos);
    minimal::testing::SendEvent(component, ftxui::Event::Character('y'));   // no delete
    // One worker, in order: a delete 'y' sent would come before this list.
    feed->Refresh();
    const auto calls = api.WaitFor(4);
    REQUIRE(calls.size() >= 4);
    for (const auto& call : calls) CHECK(call.find("memory delete") == std::string::npos);
}

TEST_CASE("memory-view: a body line taller than the window scrolls a row at a time",
          "[memory_view]") {
    FakeApi api;
    std::string line;
    for (int i = 0; i < 400; ++i) {
        const std::string n = std::to_string(i);
        line += "w" + std::string(3 - n.size(), '0');
        line += n;
        line += ' ';
    }
    api.body = line;
    api.body += "\n\tindented\n";
    FakeFocus focus;
    minimal::client::Theme theme;
    auto feed = std::make_shared<MemoryFeed>(&api, &focus, nullptr);
    auto component = MemoryView::MakeComponent(feed, &minimal_test::CoreWidgetKit(), &theme, nullptr);
    feed->Refresh();
    FrameWith(component, "house-style");
    minimal::testing::SendEvent(component, ftxui::Event::Return);
    std::string frame = FrameWith(component, "w000");
    REQUIRE(frame.find("w000") != std::string::npos);
    REQUIRE(frame.find("w399") == std::string::npos);
    // Down walks the long line's rows: its tail comes into view before the
    // line after it takes the top.
    bool tail = false;
    for (int i = 0; i < 60 && !tail; ++i) {
        minimal::testing::SendEvent(component, ftxui::Event::ArrowDown);
        frame = minimal::testing::RenderFrame(component, 120, 30);
        tail = frame.find("w399") != std::string::npos;
    }
    INFO(frame);
    CHECK(tail);
    CHECK(frame.find("w000") == std::string::npos);
    // A tab in the body is expanded, not dropped (the line after, further down).
    bool indented = false;
    for (int i = 0; i < 60 && !indented; ++i) {
        indented = frame.find("    indented") != std::string::npos;
        minimal::testing::SendEvent(component, ftxui::Event::ArrowDown);
        frame = minimal::testing::RenderFrame(component, 120, 30);
    }
    CHECK(indented);
    // Up walks back to the line's first row.
    for (int i = 0; i < 200; ++i) minimal::testing::SendEvent(component, ftxui::Event::ArrowUp);
    CHECK(minimal::testing::RenderFrame(component, 120, 30).find("w000") != std::string::npos);
}

// A tab whose list fails must not show the previous tab's entries as its own.
TEST_CASE("memory-view: a failed list drops the previous session's listing",
          "[memory_view]") {
    FakeApi api;
    SwitchingFocus focus;
    MemoryFeed feed(&api, &focus, nullptr);
    const auto wait_for = [&](const auto& done) {
        for (int i = 0; i < 1000 && !done(); ++i) std::this_thread::sleep_for(5ms);
        return done();
    };
    feed.Refresh();
    REQUIRE(wait_for([&] { return feed.listing().has_value(); }));

    // The same session's list failing: no stale rows under the error.
    api.unavailable = true;
    feed.Refresh();
    REQUIRE(wait_for([&] { return feed.status() == "memory plugin unavailable"; }));
    CHECK_FALSE(feed.listing().has_value());

    // Another session: s1's rows are gone at once, not when s2's answer lands.
    api.unavailable = false;
    feed.Refresh();
    REQUIRE(wait_for([&] { return feed.listing().has_value(); }));
    focus.session = "s2";
    api.unavailable = true;
    feed.Refresh();
    CHECK_FALSE(feed.listing().has_value());
    REQUIRE(wait_for([&] { return feed.status() == "memory plugin unavailable"; }));
    CHECK_FALSE(feed.listing().has_value());
}

TEST_CASE("memory-view: Escape clears a typed filter first; a filter matching nothing says so",
          "[memory_view]") {
    FakeApi api;
    FakeFocus focus;
    minimal::client::Theme theme;
    auto feed = std::make_shared<MemoryFeed>(&api, &focus, nullptr);
    auto component = MemoryView::MakeComponent(feed, &minimal_test::CoreWidgetKit(), &theme, nullptr);
    feed->Refresh();
    REQUIRE(FrameWith(component, "house-style").find("house-style") != std::string::npos);
    auto* aware = dynamic_cast<minimal::client::EscapeAware*>(component.get());
    REQUIRE(aware != nullptr);
    CHECK_FALSE(aware->WantsEscape());
    minimal::testing::SendEvent(component, ftxui::Event::Character("zzz"));
    const auto frame = minimal::testing::RenderFrame(component, 120, 30);
    CHECK(frame.find("(no entry matches)") != std::string::npos);
    CHECK(aware->WantsEscape());
    minimal::testing::SendEvent(component, ftxui::Event::Escape);
    (void)minimal::testing::RenderFrame(component, 120, 30);
    CHECK_FALSE(aware->WantsEscape());
}

TEST_CASE("FieldOr: typed reads answer the fallback for anything else", "[memory_view][json_fields]") {
    using minimal::client::FieldOr;
    const auto doc = nlohmann::json::parse(
        R"({"s": "x", "b": true, "n": 5, "neg": -3, "big": 70000, "f": 1.5, "wrong": [1]})");
    CHECK(FieldOr(doc, "s", "fb") == "x");
    CHECK(FieldOr(doc, "n", "fb") == "fb");
    CHECK(FieldOr(doc, "b", false));
    CHECK_FALSE(FieldOr(doc, "s", false));
    CHECK(FieldOr(doc, "n", 0) == 5);
    CHECK(FieldOr(doc, "neg", 0) == -3);
    CHECK(FieldOr<unsigned>(doc, "neg", 7U) == 7U);         // negative into unsigned
    CHECK(FieldOr<unsigned>(nlohmann::json{{"v", 5}}, "v", 7U) == 5U);   // a signed 5 is in range
    CHECK(FieldOr<std::int16_t>(doc, "big", 1) == 1);       // out of range
    CHECK(FieldOr(doc, "f", 0) == 0);                        // not an integer
    CHECK(FieldOr(doc, "f", 0.0) == 1.5);
    CHECK(FieldOr(doc, "wrong", 9) == 9);
    CHECK(FieldOr(doc, "absent", 9) == 9);
    CHECK(FieldOr(nlohmann::json::array(), "s", "fb") == "fb");
}

namespace {

// Every call parks until the test releases it (by index), so a test sets the
// order answers land in. The list's project root and the entry's body name
// the session asked for, so whose answer is showing can be told.
class GatedApi final : public minimal::client::plugins::ClientApi {
public:
    std::optional<MessagePage> GetMessages(const std::string&, std::optional<std::int64_t>,
                                           int) override {
        return std::nullopt;
    }
    std::optional<std::string> PluginCall(const std::string&, const std::string& method,
                                          const std::string& payload) override {
        std::unique_lock<std::mutex> lock(mtx_);
        const std::size_t index = calls_.size();
        calls_.push_back(method);
        cv_.notify_all();
        cv_.wait_for(lock, 5s, [&] { return released_ > index; });
        const auto request = json::parse(payload);
        const std::string session = request.value("session_id", "");
        if (method == "list") {
            return json{{"project_root", "/" + session},
                        {"project_trusted", true},
                        {"entries", json::array({{{"name", "ci"}, {"type", "fact"},
                                                  {"scope", "project"}}})}}
                .dump();
        }
        if (method == "get") {
            if (get_error) return R"({"error": "no such entry"})";
            return json{{"entry",
                         {{"name", "ci"}, {"type", "fact"}, {"scope", "project"},
                          {"body", "body of " + session}, {"path", "/p/ci.md"}}}}
                .dump();
        }
        if (method == "delete") {
            // The first `failing_deletes` fail; the rest succeed.
            if (failing_deletes-- > 0) return R"({"ok": false, "error": "locked"})";
            return R"({"ok": true})";
        }
        return std::nullopt;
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
        const std::function<bool(const std::string&)>&) override {
        return minimal::client::SubscribeOutcome::kError;
    }

    void Release(std::size_t through) {
        std::lock_guard<std::mutex> lock(mtx_);
        released_ = std::max(released_, through + 1);
        cv_.notify_all();
    }
    // True once call `index` has been made (and so every earlier task done:
    // the feed's worker runs one task at a time, in order).
    bool WaitCalled(std::size_t index) {
        std::unique_lock<std::mutex> lock(mtx_);
        return cv_.wait_for(lock, 5s, [&] { return calls_.size() > index; });
    }

    std::atomic<bool> get_error{false};
    std::atomic<int> failing_deletes{1 << 20};   // every delete fails unless set

private:
    std::mutex mtx_;
    std::condition_variable cv_;
    std::vector<std::string> calls_;
    std::size_t released_ = 0;
};

// Records the feed's status at each repaint request: what a frame drawn for
// that request shows.
class StatusUi final : public minimal::client::plugins::HostUi {
public:
    void RequestRedraw() override {
        std::lock_guard<std::mutex> lock(mtx);
        if (feed != nullptr) painted.push_back(feed->status());
    }
    void ShowView(const std::string&) override {}
    void CloseView(const std::string&) override {}
    void SetPanelVisible(const std::string&, bool) override {}
    void FocusPanel(const std::string&) override {}
    std::vector<minimal::client::plugins::KeyBindingInfo> KeyBindings() const override {
        return {};
    }
    std::vector<minimal::client::CommandCatalogEntry> CommandCatalog() const override {
        return {};
    }
    std::vector<std::string> ThemeNames() const override { return {}; }

    std::mutex mtx;
    MemoryFeed* feed = nullptr;
    std::vector<std::string> painted;
};

template <typename Done>
bool WaitUntil(const Done& done) {
    for (int i = 0; i < 1000 && !done(); ++i) std::this_thread::sleep_for(5ms);
    return done();
}

}  // namespace

// The worker answers in order, so a list asked for s1 lands after the focus
// moved to s2: it must not paint s1's entries as s2's until s2's answer.
TEST_CASE("memory-view: a list answer for a session no longer focused is dropped",
          "[memory_view]") {
    GatedApi api;
    SwitchingFocus focus;
    MemoryFeed feed(&api, &focus, nullptr);
    feed.Refresh();  // call 0: s1's list, parked
    REQUIRE(api.WaitCalled(0));
    focus.session = "s2";
    feed.Refresh();  // call 1: s2's list, queued behind it
    api.Release(0);
    REQUIRE(api.WaitCalled(1));  // s1's answer has been handled
    CHECK_FALSE(feed.listing().has_value());
    api.Release(1);
    REQUIRE(WaitUntil([&] { return feed.listing().has_value(); }));
    CHECK(feed.listing()->project_root == "/s2");
}

TEST_CASE("memory-view: an entry answer for an older open is dropped", "[memory_view]") {
    GatedApi api;
    SwitchingFocus focus;
    MemoryFeed feed(&api, &focus, nullptr);
    const EntryKey key{"ci", "fact", "project"};
    feed.Refresh();  // call 0
    api.Release(0);
    feed.Open(key);  // call 1: s1's get, parked
    REQUIRE(api.WaitCalled(1));
    focus.session = "s2";
    feed.Refresh();  // call 2
    feed.Open(key);  // call 3: the same key, s2's project
    api.Release(1);
    REQUIRE(api.WaitCalled(2));  // s1's get answer has been handled
    CHECK_FALSE(feed.entry().has_value());
    CHECK(feed.entry_status().empty());
    api.Release(3);
    REQUIRE(WaitUntil([&] { return feed.entry().has_value(); }));
    CHECK(feed.entry()->body == "body of s2");
}

TEST_CASE("memory-view: a failed delete's reason is on the frame its refetch paints",
          "[memory_view]") {
    GatedApi api;
    FakeFocus focus;
    StatusUi ui;
    MemoryFeed feed(&api, &focus, &ui);
    {
        std::lock_guard<std::mutex> lock(ui.mtx);
        ui.feed = &feed;
    }
    api.Release(10);
    feed.Refresh();
    REQUIRE(WaitUntil([&] { return feed.listing().has_value(); }));
    feed.Delete({"ci", "fact", "project"});
    REQUIRE(api.WaitCalled(2));  // delete, then the refetch
    REQUIRE(WaitUntil([&] { return feed.status() == "delete failed: locked"; }));
    // No repaint follows the last one: it must already show the reason.
    REQUIRE(WaitUntil([&] {
        std::lock_guard<std::mutex> lock(ui.mtx);
        return ui.painted.size() >= 2;
    }));
    std::lock_guard<std::mutex> lock(ui.mtx);
    CHECK(ui.painted.back() == "delete failed: locked");
}

TEST_CASE("memory-view: an entry the endpoint refuses shows the endpoint's reason",
          "[memory_view]") {
    GatedApi api;
    FakeFocus focus;
    MemoryFeed feed(&api, &focus, nullptr);
    api.get_error = true;
    api.Release(10);
    feed.Refresh();
    feed.Open({"ci", "fact", "project"});
    REQUIRE(WaitUntil([&] { return !feed.entry_status().empty(); }));
    CHECK(feed.entry_status() == "could not open: no such entry");
    // The list's status is the list's: the entry's failure is not on it.
    CHECK(feed.status().empty());
}

TEST_CASE("memory-view: a list still loading claims no project facts", "[memory_view]") {
    GatedApi api;  // never released: the list stays in flight
    FakeFocus focus;
    minimal::client::Theme theme;
    auto feed = std::make_shared<MemoryFeed>(&api, &focus, nullptr);
    auto component =
        MemoryView::MakeComponent(feed, &minimal_test::CoreWidgetKit(), &theme, nullptr);
    feed->Refresh();
    REQUIRE(api.WaitCalled(0));
    const std::string frame = minimal::testing::RenderFrame(component, 120, 30);
    CHECK(frame.find("no project") == std::string::npos);
    api.Release(0);
}

TEST_CASE("memory-view: another session focused drops the entry and the get still out",
          "[memory_view]") {
    GatedApi api;
    SwitchingFocus focus;
    MemoryFeed feed(&api, &focus, nullptr);
    feed.Refresh();  // call 0
    api.Release(0);
    feed.Open({"ci", "fact", "project"});  // call 1: s1's get, parked
    REQUIRE(api.WaitCalled(1));
    focus.session = "s2";
    feed.Refresh();  // call 2: no open in s2
    api.Release(1);
    REQUIRE(api.WaitCalled(2));  // s1's get answer has been handled
    CHECK_FALSE(feed.entry().has_value());
    api.Release(2);
}

TEST_CASE("memory-view: a failed delete's reason survives a refresh that supersedes its refetch",
          "[memory_view]") {
    GatedApi api;
    FakeFocus focus;
    MemoryFeed feed(&api, &focus, nullptr);
    api.Release(0);
    feed.Refresh();                         // call 0
    REQUIRE(WaitUntil([&] { return feed.listing().has_value(); }));
    feed.Delete({"ci", "fact", "project"});  // call 1, parked
    REQUIRE(api.WaitCalled(1));
    feed.Refresh();                         // queued behind the delete and its refetch
    api.Release(10);
    REQUIRE(api.WaitCalled(3));             // delete, its refetch, the refresh's list
    CHECK(WaitUntil([&] { return feed.status() == "delete failed: locked"; }));
}

TEST_CASE("memory-view: a later delete that succeeds keeps an earlier one's failure",
          "[memory_view]") {
    GatedApi api;
    api.failing_deletes = 1;
    FakeFocus focus;
    MemoryFeed feed(&api, &focus, nullptr);
    api.Release(0);
    feed.Refresh();                          // call 0
    REQUIRE(WaitUntil([&] { return feed.listing().has_value(); }));
    feed.Delete({"ci", "fact", "project"});   // call 1 fails; call 2, its refetch, is superseded
    feed.Delete({"ci", "fact", "project"});   // call 3 succeeds; call 4 its refetch
    api.Release(10);
    REQUIRE(api.WaitCalled(4));
    CHECK(WaitUntil([&] { return feed.status() == "delete failed: locked"; }));
}
