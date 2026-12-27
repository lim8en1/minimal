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

#include "ftxui_harness.hpp"
#include "memory_view.hpp"
#include "memory_view_model.hpp"
#include "minimal/client/sdk/json_fields.hpp"
#include "widget_kit_fixture.hpp"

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
                          {"body", "Not GitHub Actions.\nBuildkite since 2025.\n"},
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
    std::optional<std::vector<minimal::v1::SessionSummary>> ListChildren(const std::string&,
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
        frame = minimal_test::RenderFrame(component, 120, 30);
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
    minimal_test::SendEvent(component, ftxui::Event::Return);
    frame = FrameWith(component, "Buildkite since 2025.");
    CHECK(frame.find("/p/.minimal/memory/ci.md") != std::string::npos);
    auto* aware = dynamic_cast<minimal::client::EscapeAware*>(component.get());
    REQUIRE(aware != nullptr);
    CHECK(aware->WantsEscape());

    // d asks; n goes back to the entry; d, y deletes and the list refreshes.
    minimal_test::SendEvent(component, ftxui::Event::Character('d'));
    CHECK(minimal_test::RenderFrame(component, 120, 30).find("delete memory entry?") !=
          std::string::npos);
    minimal_test::SendEvent(component, ftxui::Event::Character('n'));
    CHECK(minimal_test::RenderFrame(component, 120, 30).find("Buildkite since 2025.") !=
          std::string::npos);
    minimal_test::SendEvent(component, ftxui::Event::Character('d'));
    minimal_test::SendEvent(component, ftxui::Event::Character('y'));
    const auto calls = api.WaitFor(4);  // list, get, delete, list
    REQUIRE(calls.size() >= 4);
    CHECK(calls[2] == R"(memory delete {"name":"ci","scope":"project","session_id":"s1","type":"fact"})");
    CHECK(FrameWith(component, "nothing saved").find("nothing saved") != std::string::npos);
    CHECK_FALSE(aware->WantsEscape());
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
    minimal_test::SendEvent(component, ftxui::Event::Character("zzz"));
    const auto frame = minimal_test::RenderFrame(component, 120, 30);
    CHECK(frame.find("(no entry matches)") != std::string::npos);
    CHECK(aware->WantsEscape());
    minimal_test::SendEvent(component, ftxui::Event::Escape);
    (void)minimal_test::RenderFrame(component, 120, 30);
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
