// session-status (plugins/client/session-status): the status bar's usual
// segments, from the focused tab's state.

#include <catch2/catch_test_macros.hpp>

#include <map>
#include <string>
#include <vector>

#include "minimal/client/sdk/policy.hpp"
#include "minimal/client/sdk/utf8.hpp"
#include "session_status.hpp"

namespace plugins = minimal::client::plugins;

namespace {

// Each segment's value for one tab state, by id.
std::map<std::string, plugins::StatusValue> Render(const plugins::TabStatus& tab) {
    std::map<std::string, plugins::StatusValue> out;
    for (const auto& segment : minimal::session_status::MakeSegments()) {
        out[std::string(segment->id())] = segment->Render(tab);
    }
    return out;
}

}  // namespace

TEST_CASE("FormatTokenUsage is compact but never wrong", "[session_status]") {
    using minimal::session_status::FormatTokenUsage;
    CHECK(FormatTokenUsage(551, 262144) == "551/262k · 0%");
    CHECK(FormatTokenUsage(62000, 200000) == "62k/200k · 31%");
    CHECK(FormatTokenUsage(4250, 0) == "4.2k tok");
    CHECK(FormatTokenUsage(2000, 8000) == "2k/8k · 25%");
    CHECK(FormatTokenUsage(1'500'000, 2'000'000) == "1.5M/2M · 75%");
    // An estimate is marked as one (a compaction's after-figure, a proxy
    // that reports no usage): bytes/4 is not a measurement.
    CHECK(FormatTokenUsage(15000, 1'000'000, /*estimated=*/true) == "~15k/1M · 1%");
    CHECK(FormatTokenUsage(4250, 0, /*estimated=*/true) == "~4.2k tok");
}

TEST_CASE("PermissionModeSegmentValue shows the queued mode with the pending marker",
          "[session_status][run_mode]") {
    using minimal::session_status::PermissionModeSegmentValue;

    // Nothing queued: the applied wire truth alone.
    CHECK(PermissionModeSegmentValue("normal", "", true) == "normal");
    CHECK(PermissionModeSegmentValue("bypass", "", true) == "bypass");
    // Applied but unknown (metadata never arrived): still renders.
    CHECK(PermissionModeSegmentValue("", "", true) == "");

    // Queued shift+tab: the desired value with the marker, matching the
    // {model}/{agent} pending convention. Covers the metadata-never-arrived
    // case too (empty applied, desired set).
    CHECK(PermissionModeSegmentValue("normal", "bypass", true) == "→ bypass");
    CHECK(PermissionModeSegmentValue("", "allow-only", true) == "→ allow-only");

    // Already applied (the confirming metadata landed): the marker goes.
    CHECK(PermissionModeSegmentValue("bypass", "bypass", true) == "bypass");

    // A sessionless tab applies nothing -- no pending state to show.
    CHECK(PermissionModeSegmentValue("", "bypass", false) == "");
}

TEST_CASE("WithHiddenRowsSuffix composes the live-view cut notice, never overriding",
          "[session_status][live_segments]") {
    using minimal::session_status::WithHiddenRowsSuffix;

    // Riding a state word: appended with the same " · " literal the bar
    // renders between segments.
    CHECK(WithHiddenRowsSuffix("working") == "working · earlier rows hidden");
    CHECK(WithHiddenRowsSuffix("cancelling…") == "cancelling… · earlier rows hidden");
    // An empty activity stands alone with the notice (unknown-segment rule
    // would otherwise drop it, and a latched cut is never silent).
    CHECK(WithHiddenRowsSuffix("") == "earlier rows hidden");
    // Idempotent: a value already suffixed (a provider segment returned the
    // composed form) is not double-appended.
    CHECK(WithHiddenRowsSuffix("working · earlier rows hidden") ==
          "working · earlier rows hidden");
}

TEST_CASE("the segments render the focused tab, staged choices pending, tinted by role",
          "[session_status]") {
    plugins::TabStatus tab;
    CHECK(Render(tab).at("session").text.empty());  // no tab: nothing but the version
    CHECK_FALSE(Render(tab).at("version").text.empty());

    tab.focused = true;
    CHECK(Render(tab).at("session").text == "new session");  // sessionless, unnamed
    tab.desired_model = "main/beta";
    CHECK(Render(tab).at("model").text == "main/beta");  // sessionless: no marker

    tab.session_id = "s1";
    tab.display_name = "fix the bug";
    tab.model = "main/alpha";
    tab.agent_preset = "build";
    CHECK(Render(tab).at("model").text == "→ main/beta");  // staged, not yet confirmed
    CHECK(Render(tab).at("agent").text == "build");

    tab.tokens_used = 190000;
    tab.context_window = 200000;
    CHECK(Render(tab).at("tokens").text == "190k/200k · 95%");
    CHECK(Render(tab).at("tokens").role == "error");
    tab.tokens_used = 165000;
    CHECK(Render(tab).at("tokens").role == "attention");

    tab.permission_mode = "normal";
    tab.desired_permission_mode = "bypass";
    CHECK(Render(tab).at("permission_mode").text == "→ bypass");
    CHECK(Render(tab).at("permission_mode").role == "error");  // red before it is true

    tab.state = "working";
    tab.running_tool = "bash";
    // Led by an animated spinner frame (one glyph and a space), so only the
    // tail is stable.
    const std::string working = Render(tab).at("activity").text;
    CHECK(working.size() > std::string(" running bash…").size());
    CHECK(working.ends_with(" running bash…"));
    CHECK(Render(tab).at("activity").role == "working");
    tab.cancel_requested = true;
    tab.live_view_truncated = true;
    CHECK(Render(tab).at("activity").text == "cancelling… · earlier rows hidden");

    tab.paused = true;
    CHECK(Render(tab).at("paused").text == "paused");
}

TEST_CASE("an ended session says so; an idle one stays quiet", "[session_status]") {
    plugins::TabStatus tab;
    tab.focused = true;
    tab.session_id = "s1";
    tab.state = "idle";
    CHECK(Render(tab).at("activity").text.empty());
    tab.state = "done";
    CHECK(Render(tab).at("activity").text == "ended");
    CHECK(Render(tab).at("activity").role == "system_message");
}

TEST_CASE("only names may be cut; the live state outranks the reference detail",
          "[session_status]") {
    std::map<std::string, const plugins::StatusSegment*> by_id;
    const auto segments = minimal::session_status::MakeSegments();
    for (const auto& segment : segments) by_id[std::string(segment->id())] = segment.get();
    for (const auto& [id, segment] : by_id) {
        INFO(id);
        CHECK((segment->max_columns() > 0) == (id == "session" || id == "member"));
    }
    CHECK(by_id.at("permission_mode")->priority() > by_id.at("activity")->priority());
    CHECK(by_id.at("activity")->priority() > by_id.at("tokens")->priority());
    CHECK(by_id.at("session")->priority() < minimal::client::kPluginStatusSegmentPriority);
    CHECK(by_id.at("version")->priority() < by_id.at("session")->priority());
}

TEST_CASE("the retention segment names a class that expires, and nothing for keep",
          "[session_status][retention]") {
    plugins::TabStatus tab;
    tab.focused = true;
    CHECK(Render(tab).at("retention").text.empty());  // not announced yet
    tab.retention_class = "keep";
    tab.retention_seconds = -1;
    CHECK(Render(tab).at("retention").text.empty());
    tab.retention_class = "runs";
    tab.retention_seconds = 7 * 24 * 3600;
    CHECK(Render(tab).at("retention").text == "runs · 7d");
    tab.retention_class = "default";
    tab.retention_seconds = 30 * 24 * 3600;
    CHECK(Render(tab).at("retention").text == "default · 30d");
    tab.retention_class = "scratch";
    tab.retention_seconds = 0;
    CHECK(Render(tab).at("retention").text == "scratch · at end");
    tab.retention_class = "nightly";
    tab.retention_unknown = true;
    tab.retention_seconds = -1;
    CHECK(Render(tab).at("retention").text == "nightly · ?");
    CHECK(Render(tab).at("retention").role == "attention");
}

TEST_CASE("the members segment says what the rest of the unit is doing, once it has members",
          "[session_status][unit]") {
    plugins::TabStatus tab;
    tab.focused = true;
    tab.unit_counts.total = 1;
    CHECK(Render(tab).at("members").text.empty());   // a unit of one
    tab.unit_counts = {.total = 5, .running = 2, .waiting = 1, .failed = 1};
    const auto members = Render(tab).at("members");
    CHECK(members.text == "5 in unit · 2 running · 1 waiting · 1 failed");
    CHECK(members.role == "attention");   // someone waits on the user
    tab.unit_counts.waiting = 0;
    CHECK(Render(tab).at("members").role == "error");
    tab.unit_counts = {.total = 3, .running = 0, .waiting = 0, .failed = 0};
    CHECK(Render(tab).at("members").text == "3 in unit");
    CHECK(Render(tab).at("members").role.empty());
}

TEST_CASE("the member segment says which sessions the shown member sits under",
          "[session_status][unit]") {
    plugins::TabStatus tab;
    tab.focused = true;
    tab.member_path = {{"s-root", "auth-refactor"}};
    CHECK(Render(tab).at("member").text.empty());   // the root: the tab names it
    tab.member_path = {{"s-root", ""}, {"s-abcdefghij", "explore-api"}, {"s-c", "grep-callers"}};
    // The member's own name is {session}'s; an unnamed unit reads as the tab
    // and the tree name it, not by its id.
    // (The root gives way inside the segment's 24 columns: the launcher stays.)
    CHECK(Render(tab).at("member").text == "in new se… › explore-api");
    tab.member_path = {{"s-root", "auth-refactor"}, {"s-abcdefghij", ""}, {"s-c", "grep-callers"}};
    CHECK(Render(tab).at("member").text == "in auth-refa… › s-abcdef");   // a member: its id
    // {session} for an unnamed member below the top: as the breadcrumb
    // names it, never the unit's "new session".
    tab.display_name.clear();
    CHECK(Render(tab).at("session").text == "grep-callers");
    tab.member_path.back().title.clear();
    CHECK(Render(tab).at("session").text == "s-c");
    tab.member_path = {{"s-root", ""}};
    CHECK(Render(tab).at("session").text == "new session");
    // Deeper: the root and the launcher, the rest elided.
    tab.member_path = {{"r", "root"}, {"a", "a"}, {"b", "b"}, {"c", "launcher"}, {"d", "shown"}};
    CHECK(Render(tab).at("member").text == "in root › … › launcher");
    // A long root gives way to the launcher, which the cap used to cut.
    tab.member_path = {{"r", "a-very-long-unit-name"}, {"a", "a"}, {"c", "explore"}, {"d", "x"}};
    const std::string member = Render(tab).at("member").text;
    INFO(member);
    CHECK(member.find("› … › explore") != std::string::npos);
    CHECK(member.rfind("in a-very", 0) == 0);
    CHECK(minimal::client::Utf8ColumnWidth(member) <= minimal::client::kStatusSessionColumnCap);
    // A title of only controls is unnamed, as the tab reads it.
    tab.member_path = {{"r", "\x1b\n"}, {"c", "explore"}, {"d", "x"}};
    CHECK(Render(tab).at("member").text == "in new session › explore");
}

TEST_CASE("the name segments keep the bar one row: a server-given name drops its controls",
          "[session_status][unit]") {
    plugins::TabStatus tab;
    tab.focused = true;
    tab.session_id = "s1";
    tab.display_name = "fix\nthe\x1b bug";
    CHECK(Render(tab).at("session").text == "fixthe bug");
    tab.display_name = "\n";  // nothing printable left: still a name
    CHECK(Render(tab).at("session").text == "new session");

    tab.member_path = {{"s-root", "root\nname"}, {"s-b", "launch\ter"}, {"s-c", "shown"}};
    CHECK(Render(tab).at("member").text == "in rootname › launcher");
}

TEST_CASE("the permission mode is tinted by the mode it shows", "[session_status][run_mode]") {
    plugins::TabStatus tab;
    tab.focused = true;
    // Sessionless: the applied mode shows, so a staged bypass does not tint it.
    tab.permission_mode = "normal";
    tab.desired_permission_mode = "bypass";
    CHECK(Render(tab).at("permission_mode").text == "normal");
    CHECK(Render(tab).at("permission_mode").role.empty());
    tab.permission_mode = "bypass";
    tab.desired_permission_mode = "normal";
    CHECK(Render(tab).at("permission_mode").text == "bypass");
    CHECK(Render(tab).at("permission_mode").role == "error");
}

namespace {

// The host's model-catalog read, as the presence stream would leave it.
class CatalogUi final : public plugins::HostUi {
public:
    void RequestRedraw() override {}
    void ShowView(const std::string&) override {}
    void CloseView(const std::string&) override {}
    void SetPanelVisible(const std::string&, bool) override {}
    void FocusPanel(const std::string&) override {}
    std::vector<plugins::KeyBindingInfo> KeyBindings() const override { return {}; }
    std::vector<minimal::client::CommandCatalogEntry> CommandCatalog() const override { return {}; }
    std::vector<std::string> ThemeNames() const override { return {}; }
    plugins::ModelCatalogStatus ModelCatalog() const override { return status; }

    plugins::ModelCatalogStatus status;
};

}  // namespace

TEST_CASE("the model-metadata segment shows while the server fetches, and clears after",
          "[session_status][fluid_metadata]") {
    CatalogUi ui;
    const auto segments = minimal::session_status::MakeSegments(&ui);
    const plugins::StatusSegment* segment = nullptr;
    for (const auto& candidate : segments) {
        if (candidate->id() == "model_metadata") segment = candidate.get();
    }
    REQUIRE(segment != nullptr);
    // Placed right of the split, and gives way before the session's state.
    REQUIRE(segment->placement().has_value());
    CHECK(segment->placement()->side == plugins::StatusPlacement::Side::kRight);
    CHECK(segment->priority() < minimal::client::kPluginStatusSegmentPriority);

    // The server's state, not the tab's: shown whichever tab is focused,
    // none included.
    plugins::TabStatus tab;
    CHECK(segment->Render(tab).text.empty());
    ui.status.fetches = {"metadata-modelsdev: catalog download"};
    CHECK(segment->Render(tab).text == "fetching model metadata");
    CHECK(segment->Render(tab).role == "muted");
    tab.focused = true;
    CHECK(segment->Render(tab).text == "fetching model metadata");
    ui.status.fetches.clear();
    ui.status.generation = 3;  // the fetch landed and changed the list
    CHECK(segment->Render(tab).text.empty());

    // Without the host's read (`minimal status-bar`), nothing.
    for (const auto& candidate : minimal::session_status::MakeSegments()) {
        if (candidate->id() == "model_metadata") CHECK(candidate->Render(tab).text.empty());
    }
}
