// session-view (plugins/client/session-view): the session and subagent
// pickers, over a fake host and server.

#include <catch2/catch_test_macros.hpp>

#include <algorithm>
#include <chrono>
#include <condition_variable>
#include <mutex>
#include <string>
#include <thread>
#include <vector>

#include "minimal/testing/client/ftxui_harness.hpp"
#include "minimal/client/sdk/policy.hpp"
#include "session_view.hpp"
#include "widget_kit_fixture.hpp"
#include "minimal/v1/session_service.pb.h"

using namespace minimal;
using namespace std::chrono_literals;

namespace {

// Newer than every session FakeHost stores: such a group's row is the first
// after "+ new session".
constexpr std::int64_t kFreshGroup = 1'000'000;

v1::SessionSummary Session(std::string id, std::string name, std::int64_t updated, bool live = false,
                           std::string parent = {}) {
    v1::SessionSummary s;
    s.set_session_id(std::move(id));
    s.set_name(std::move(name));
    s.set_updated_at_unix_ms(updated);
    s.set_is_live(live);
    // A launcher named here makes the row its child session.
    if (!parent.empty()) s.set_depth(1);
    s.set_launched_by_session_id(std::move(parent));
    return s;
}

class FakeHost final : public client::plugins::HostUi,
                       public client::plugins::HostActions,
                       public client::plugins::ClientApi,
                       public client::plugins::FocusProvider {
public:
    FakeHost() {
        // More than one page, newest first.
        for (int i = 0; i < client::kSessionListPageSize + 5; ++i) {
            stored.push_back(Session("s" + std::to_string(i), "session " + std::to_string(i),
                                     100000 - i, /*live=*/i == 1));
        }
    }

    void RequestRedraw() override {}
    void ShowView(const std::string& id) override { Record("show " + id); }
    void CloseView(const std::string& id) override { Record("close " + id); }
    void SetPanelVisible(const std::string&, bool) override {}
    void FocusPanel(const std::string&) override {}
    std::vector<client::plugins::KeyBindingInfo> KeyBindings() const override { return {}; }
    std::vector<client::CommandCatalogEntry> CommandCatalog() const override { return {}; }
    std::vector<std::string> ThemeNames() const override { return {}; }

    void InsertPrompt(const std::string&) override {}
    void SetTheme(const std::string&) override {}
    void ChooseAgent(const std::string&) override {}
    void ChooseModel(const std::string&) override {}
    void ChooseDefaultModel(const std::string&) override {}
    void ChooseDefaultAgent(const std::string&) override {}
    void SetSubagentModel(const std::string&) override {}
    void NewTab() override { Record("new"); }
    void OpenSession(const std::string& id, bool live) override {
        Record("open " + id + (live ? " live" : ""));
    }
    void SetClientPluginEnabled(const std::string&, bool,
                                std::function<void(const std::string&)>) override {}
    void SelectMember(const std::string& id) override { Record("member " + id); }

    std::optional<MessagePage> GetMessages(const std::string&, std::optional<std::int64_t>,
                                           int) override {
        return std::nullopt;
    }
    std::optional<std::string> PluginCall(const std::string&, const std::string&,
                                          const std::string&) override {
        return std::nullopt;
    }
    std::optional<v1::ListModelsResponse> ListModels(bool, std::string*) override {
        return std::nullopt;
    }
    std::optional<v1::ListAgentPresetsResponse> ListAgentPresets(std::string*) override {
        return std::nullopt;
    }
    std::optional<v1::ListSessionsResponse> ListSessions(const SessionQuery& query,
                                                         std::string*) override {
        if (!query.group_id.empty()) {
            // A member fetch held until the test lets it answer.
            std::unique_lock<std::mutex> gate(gate_mtx_);
            gate_cv_.wait(gate, [this] { return gate_open_; });
        }
        std::lock_guard<std::mutex> lock(mtx_);
        queries.push_back(query);
        v1::ListSessionsResponse response;
        // A server in miniature: the filters before the page is cut, and
        // next_cursor when more match.
        const auto& source =
            !query.group_id.empty() ? members : (query.children_of.empty() ? stored : children);
        const auto matches = [&](const v1::SessionSummary& s) {
            if (!query.children_of.empty() && s.launched_by_session_id() != query.children_of) {
                return false;
            }
            if (query.live_states.empty()) return true;
            return std::find(query.live_states.begin(), query.live_states.end(),
                             s.live_state()) != query.live_states.end();
        };
        const int limit = query.limit > 0 ? query.limit : client::kSessionListPageSize;
        // The server's keyset: (updated_at DESC, id ASC) -- a row tied with
        // the cursor on updated_at is past it only by a later id. `source`
        // is held in that order.
        const auto past_cursor = [&](const v1::SessionSummary& s) {
            if (!query.before_updated_at) return true;
            if (s.updated_at_unix_ms() != *query.before_updated_at) {
                return s.updated_at_unix_ms() < *query.before_updated_at;
            }
            return query.before_id && s.session_id() > *query.before_id;
        };
        for (const auto& s : source) {
            if (!past_cursor(s)) continue;
            if (!matches(s)) continue;
            if (response.sessions_size() == limit) {
                const auto& last = response.sessions(limit - 1);
                response.mutable_next_cursor()->set_updated_at_unix_ms(last.updated_at_unix_ms());
                response.mutable_next_cursor()->set_session_id(last.session_id());
                break;
            }
            *response.add_sessions() = s;
        }
        // A broken server: every later page names the cursor it was asked
        // with as its next one.
        if (repeat_cursor && query.before_updated_at && query.before_id) {
            response.mutable_next_cursor()->set_updated_at_unix_ms(*query.before_updated_at);
            response.mutable_next_cursor()->set_session_id(*query.before_id);
        }
        return response;
    }
    bool repeat_cursor = false;
    std::optional<v1::ListGroupsResponse> ListGroups(bool, std::string* error) override {
        if (fail_groups) {
            if (error != nullptr) *error = "groups are down";
            return std::nullopt;
        }
        v1::ListGroupsResponse response;
        for (const auto& group : groups) *response.add_groups() = group;
        return response;
    }
    std::optional<v1::ListRetentionClassesResponse> RetentionClasses(std::string*) override {
        v1::ListRetentionClassesResponse response;
        for (const auto& [name, seconds] :
             std::vector<std::pair<std::string, std::int64_t>>{{"keep", -1}, {"runs", 604800}}) {
            auto* entry = response.add_classes();
            entry->set_name(name);
            entry->set_seconds(seconds);
        }
        return response;
    }
    std::optional<v1::SessionSummary> SetSessionRetention(const std::string& id,
                                                          const std::string& cls,
                                                          std::string*) override {
        Record("retention " + id + " " + cls);
        return v1::SessionSummary{};
    }
    bool SetGroupRetention(const std::string& id, const std::string& cls, std::string*) override {
        Record("group retention " + id + " " + cls);
        return true;
    }
    bool DeleteSession(const std::string& id, std::string* error) override {
        std::lock_guard<std::mutex> lock(mtx_);
        if (refuse_delete) {
            if (error != nullptr) *error = "the session is running";
            return false;
        }
        std::erase_if(stored, [&](const v1::SessionSummary& s) { return s.session_id() == id; });
        log_.push_back("delete " + id);
        return true;
    }
    client::SubscribeOutcome PluginSubscribe(const std::string&, const std::string&,
                                             const std::string&,
                                             const std::function<bool(const std::string&)>&) override {
        return client::SubscribeOutcome::kError;
    }

    std::string FocusedSessionId() const override { return focused; }
    std::vector<client::plugins::TabInfo> Tabs() const override { return {}; }

    void Record(std::string entry) {
        std::lock_guard<std::mutex> lock(mtx_);
        log_.push_back(std::move(entry));
    }
    std::vector<std::string> log() {
        std::lock_guard<std::mutex> lock(mtx_);
        return log_;
    }
    session_view::Seams seams() {
        return {this, this, &minimal_test::CoreWidgetKit(), this, this, target};
    }

    std::vector<v1::SessionSummary> stored;
    std::vector<v1::SessionSummary> children;
    std::vector<v1::GroupSummary> groups;
    std::vector<v1::SessionSummary> members;
    std::shared_ptr<session_view::ChildrenTarget> target =
        std::make_shared<session_view::ChildrenTarget>();
    std::vector<SessionQuery> queries;
    std::string focused = "parent-1";
    bool refuse_delete = false;
    bool fail_groups = false;

    std::size_t QueryCount() {
        std::lock_guard<std::mutex> lock(mtx_);
        return queries.size();
    }
    // The member fetches asked so far.
    std::vector<SessionQuery> GroupQueries() {
        std::lock_guard<std::mutex> lock(mtx_);
        std::vector<SessionQuery> out;
        for (const auto& query : queries) {
            if (!query.group_id.empty()) out.push_back(query);
        }
        return out;
    }
    void HoldMembers() {
        std::lock_guard<std::mutex> lock(gate_mtx_);
        gate_open_ = false;
    }
    void ReleaseMembers() {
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
    std::mutex mtx_;
    std::vector<std::string> log_;
};

client::Theme TestTheme() {
    return client::Theme::Parse(R"({"name":"test","colors":{}})", client::ColorDepth::Truecolor);
}

template <typename Pred>
bool Eventually(Pred pred) {
    for (int i = 0; i < 500; ++i) {
        if (pred()) return true;
        std::this_thread::sleep_for(10ms);
    }
    return pred();
}

}  // namespace

TEST_CASE("the sessions view: this project's first page, a new-session row, open by liveness",
          "[session_view]") {
    FakeHost host;
    session_view::SessionsView view(host.seams());
    view.OnTheme(TestTheme());
    auto component = view.component();
    view.OnShow();
    const auto frame = [&] { return minimal::testing::RenderFrame(component, 100, 40); };
    REQUIRE(Eventually([&] { return frame().find("session 0") != std::string::npos; }));
    CHECK(frame().find("more below") != std::string::npos);
    CHECK(frame().find("this project") != std::string::npos);
    REQUIRE_FALSE(host.queries.empty());
    CHECK_FALSE(host.queries[0].include_all_dirs);
    CHECK(host.queries[0].limit == client::kSessionListPageSize);

    minimal::testing::SendEvent(component, ftxui::Event::Return);  // "+ new session"
    CHECK(host.log() == std::vector<std::string>{"new", "close sessions"});
    minimal::testing::SendEvent(component, ftxui::Event::ArrowDown);
    minimal::testing::SendEvent(component, ftxui::Event::ArrowDown);  // session 1: live
    minimal::testing::SendEvent(component, ftxui::Event::Return);
    CHECK(host.log().back() == "close sessions");
    CHECK(host.log()[host.log().size() - 2] == "open s1 live");
}

TEST_CASE("the sessions view: arrow-down past the last row loads the next page by cursor",
          "[session_view]") {
    FakeHost host;
    session_view::SessionsView view(host.seams());
    view.OnTheme(TestTheme());
    auto component = view.component();
    view.OnShow();
    const auto frame = [&] { return minimal::testing::RenderFrame(component, 100, 40); };
    REQUIRE(Eventually([&] { return frame().find("more below") != std::string::npos; }));
    for (int i = 0; i < client::kSessionListPageSize + 1; ++i) {
        minimal::testing::SendEvent(component, ftxui::Event::ArrowDown);
    }
    minimal::testing::SendEvent(component, ftxui::Event::ArrowDown);  // past the end: load more
    REQUIRE(Eventually([&] { return frame().find("more below") == std::string::npos; }));
    REQUIRE(host.queries.size() == 2);
    REQUIRE(host.queries[1].before_id.has_value());
    CHECK(*host.queries[1].before_id ==
          "s" + std::to_string(client::kSessionListPageSize - 1));  // the server's next_cursor
}

TEST_CASE("the sessions view: past a group on the last row, the next page loads",
          "[session_view][groups][regression]") {
    // Groups come with the first page and sort among the sessions by their
    // last activity: one older than the whole first page is its last row
    // until the page it belongs to is loaded.
    FakeHost host;
    v1::GroupSummary group;
    group.set_group_id("01STALE");
    group.set_name("old-sweep");
    group.set_member_count(1);
    group.set_last_activity_unix_ms(100000 - client::kSessionListPageSize - 2);
    host.groups.push_back(group);
    session_view::SessionsView view(host.seams());
    view.OnTheme(TestTheme());
    auto component = view.component();
    view.OnShow();
    const auto frame = [&] { return minimal::testing::RenderFrame(component, 100, 40); };
    REQUIRE(Eventually([&] { return frame().find("more below") != std::string::npos; }));
    // The first page, then the group: its row is the last.
    for (int i = 0; i < client::kSessionListPageSize + 1; ++i) {
        minimal::testing::SendEvent(component, ftxui::Event::ArrowDown);
    }
    (void)frame();
    minimal::testing::SendEvent(component, ftxui::Event::ArrowDown);  // past the end: load more
    REQUIRE(Eventually([&] { return frame().find("more below") == std::string::npos; }));
    REQUIRE(host.QueryCount() == 2);
    REQUIRE(host.queries[1].before_id.has_value());
    CHECK(*host.queries[1].before_id == "s" + std::to_string(client::kSessionListPageSize - 1));
    // The server's cursor, not the displayed last row (the group).
    REQUIRE(host.queries[1].before_updated_at.has_value());
    CHECK(*host.queries[1].before_updated_at == 100000 - (client::kSessionListPageSize - 1));
    // The cursor stayed on the group row...
    minimal::testing::SendEvent(component, ftxui::Event::CtrlK);
    REQUIRE(Eventually([&] { return frame().find("keep group: old-sweep") != std::string::npos; }));
    minimal::testing::SendEvent(component, ftxui::Event::Escape);
    REQUIRE(Eventually([&] { return frame().find("keep group:") == std::string::npos; }));
    // ...which moved in among the new page's sessions: ahead of the one it
    // ties with, not after the last.
    minimal::testing::SendEvent(component, ftxui::Event::ArrowDown);
    (void)frame();
    minimal::testing::SendEvent(component, ftxui::Event::CtrlK);
    CHECK(Eventually([&] {
        return frame().find("keep session: session " +
                            std::to_string(client::kSessionListPageSize + 2)) != std::string::npos;
    }));
}

TEST_CASE("the sessions view: a next_cursor that does not move on ends the listing",
          "[session_view][regression]") {
    FakeHost host;
    host.repeat_cursor = true;
    session_view::SessionsView view(host.seams());
    view.OnTheme(TestTheme());
    auto component = view.component();
    view.OnShow();
    const auto frame = [&] { return minimal::testing::RenderFrame(component, 100, 40); };
    REQUIRE(Eventually([&] { return frame().find("more below") != std::string::npos; }));
    for (int i = 0; i < client::kSessionListPageSize + 1; ++i) {
        minimal::testing::SendEvent(component, ftxui::Event::ArrowDown);
    }
    minimal::testing::SendEvent(component, ftxui::Event::ArrowDown);  // past the end: load more
    REQUIRE(Eventually([&] { return frame().find("more below") == std::string::npos; }));
    // The repeated cursor was not taken: past the end again asks nothing.
    for (int i = 0; i < 3 * client::kSessionListPageSize; ++i) {
        minimal::testing::SendEvent(component, ftxui::Event::ArrowDown);
    }
    (void)frame();
    CHECK(host.queries.size() == 2);
}

TEST_CASE("the sessions view: Escape with a typed filter clears it, the picker stays",
          "[session_view][regression]") {
    FakeHost host;
    session_view::SessionsView view(host.seams());
    view.OnTheme(TestTheme());
    auto component = view.component();
    const auto* aware = dynamic_cast<const client::EscapeAware*>(component.get());
    REQUIRE(aware != nullptr);
    view.OnShow();
    const auto frame = [&] { return minimal::testing::RenderFrame(component, 100, 40); };
    REQUIRE(Eventually([&] { return frame().find("session 0") != std::string::npos; }));
    CHECK_FALSE(aware->WantsEscape());   // nothing typed: the host's Escape closes
    minimal::testing::SendEvent(component, ftxui::Event::Character('1'));
    (void)frame();
    CHECK(aware->WantsEscape());         // the view's: the menu clears the filter
    minimal::testing::SendEvent(component, ftxui::Event::Escape);
    (void)frame();
    CHECK_FALSE(aware->WantsEscape());
}

TEST_CASE("the sessions view: ctrl+d asks first; Escape or n cancels, y deletes and refetches",
          "[session_view]") {
    FakeHost host;
    session_view::SessionsView view(host.seams());
    view.OnTheme(TestTheme());
    auto component = view.component();
    const auto* aware = dynamic_cast<const client::EscapeAware*>(component.get());
    REQUIRE(aware != nullptr);
    view.OnShow();
    const auto frame = [&] { return minimal::testing::RenderFrame(component, 100, 40); };
    REQUIRE(Eventually([&] { return frame().find("session 0") != std::string::npos; }));
    minimal::testing::SendEvent(component, ftxui::Event::ArrowDown);  // session 0
    (void)frame();  // a frame between keys, as a terminal has: the cursor is remembered
    minimal::testing::SendEvent(component, ftxui::Event::CtrlD);
    CHECK(frame().find("delete session?") != std::string::npos);
    CHECK(aware->WantsEscape());  // Escape is the confirmation's "cancel", not "close"
    minimal::testing::SendEvent(component, ftxui::Event::Escape);
    CHECK(frame().find("resume a session") != std::string::npos);
    CHECK_FALSE(aware->WantsEscape());

    minimal::testing::SendEvent(component, ftxui::Event::CtrlD);
    CHECK(frame().find("type to filter") == std::string::npos);  // a question, not a picker
    minimal::testing::SendEvent(component, ftxui::Event::Character('n'));
    CHECK(frame().find("resume a session") != std::string::npos);

    minimal::testing::SendEvent(component, ftxui::Event::CtrlD);
    (void)frame();
    // Enter answers nothing: one keystroke must not delete permanently.
    minimal::testing::SendEvent(component, ftxui::Event::Return);
    CHECK(frame().find("delete session?") != std::string::npos);
    CHECK((host.log().empty() || host.log().back() != "delete s0"));
    minimal::testing::SendEvent(component, ftxui::Event::Character('y'));
    REQUIRE(Eventually([&] {
        const auto log = host.log();
        return !log.empty() && log.back() == "delete s0";
    }));
    REQUIRE(Eventually([&] {
        const std::string shown = frame();
        return shown.find("session 1") != std::string::npos &&
               shown.find("session 0 ") == std::string::npos;
    }));
}

// The list is not empty after a failed delete (the new-session row and the
// rest): the error must still show, or the session just silently remains.
TEST_CASE("the sessions view: a failed delete says so above a non-empty list",
          "[session_view]") {
    FakeHost host;
    host.refuse_delete = true;
    session_view::SessionsView view(host.seams());
    view.OnTheme(TestTheme());
    auto component = view.component();
    view.OnShow();
    const auto frame = [&] { return minimal::testing::RenderFrame(component, 100, 40); };
    REQUIRE(Eventually([&] { return frame().find("session 0") != std::string::npos; }));
    minimal::testing::SendEvent(component, ftxui::Event::ArrowDown);  // session 0
    (void)frame();
    minimal::testing::SendEvent(component, ftxui::Event::CtrlD);
    (void)frame();
    minimal::testing::SendEvent(component, ftxui::Event::Character('y'));
    CHECK(Eventually([&] {
        return frame().find("delete failed: the session is running") != std::string::npos;
    }));
    CHECK(frame().find("session 0") != std::string::npos);
}

TEST_CASE("the subagents view: the focused session's children, ended ones behind ctrl+a",
          "[session_view]") {
    // The server filters: the first ask is for the active children only,
    // ctrl+a asks again without the live-state filter.
    FakeHost host;
    auto running = Session("c1", "running child", 5, true, "parent-1");
    running.set_live_state(v1::SESSION_LIVE_STATE_RUNNING);
    host.children = {running, Session("c2", "ended child", 4, false, "parent-1")};
    host.children[1].set_live_state(v1::SESSION_LIVE_STATE_NOT_LIVE);
    session_view::SubagentsView view(host.seams());
    view.OnTheme(TestTheme());
    auto component = view.component();
    view.OnShow();
    const auto frame = [&] { return minimal::testing::RenderFrame(component, 100, 30); };
    REQUIRE(Eventually([&] { return frame().find("running child") != std::string::npos; }));
    CHECK(frame().find("ended child") == std::string::npos);
    REQUIRE(host.queries.size() == 1);
    CHECK(host.queries[0].children_of == "parent-1");
    CHECK(host.queries[0].live_states ==
          std::vector<v1::SessionLiveState>{v1::SESSION_LIVE_STATE_IDLE,
                                            v1::SESSION_LIVE_STATE_RUNNING,
                                            v1::SESSION_LIVE_STATE_WAITING});
    minimal::testing::SendEvent(component, ftxui::Event::CtrlA);
    REQUIRE(Eventually([&] { return frame().find("ended child") != std::string::npos; }));
    CHECK(host.queries.back().live_states.empty());
    minimal::testing::SendEvent(component, ftxui::Event::Return);
    CHECK(host.log() ==
          std::vector<std::string>{"member c1", "close subagents"});
}

TEST_CASE("the subagents view: arrow-down past the last child loads the next page",
          "[session_view]") {
    // A wide parent: more children than a page, paged by the server's cursor
    // rather than fetched whole.
    FakeHost host;
    for (int i = 0; i < client::kSessionListPageSize + 3; ++i) {
        auto child = Session("c" + std::to_string(i), "child " + std::to_string(i), 1000 - i,
                             true, "parent-1");
        child.set_live_state(v1::SESSION_LIVE_STATE_RUNNING);
        host.children.push_back(child);
    }
    session_view::SubagentsView view(host.seams());
    view.OnTheme(TestTheme());
    auto component = view.component();
    view.OnShow();
    const auto frame = [&] { return minimal::testing::RenderFrame(component, 100, 40); };
    REQUIRE(Eventually([&] { return frame().find("more below") != std::string::npos; }));
    for (int i = 0; i < client::kSessionListPageSize; ++i) {
        minimal::testing::SendEvent(component, ftxui::Event::ArrowDown);
        (void)frame();
    }
    minimal::testing::SendEvent(component, ftxui::Event::ArrowDown);  // past the end: load more
    REQUIRE(Eventually([&] { return frame().find("more below") == std::string::npos; }));
    REQUIRE(host.queries.size() == 2);
    REQUIRE(host.queries[1].before_id.has_value());
    CHECK(*host.queries[1].before_id == "c" + std::to_string(client::kSessionListPageSize - 1));
    CHECK(host.queries[1].children_of == "parent-1");
}

TEST_CASE("the sessions view: a bare 'd' filters, tab sorts, ctrl+a asks for every project",
          "[session_view][regression]") {
    FakeHost host;
    session_view::SessionsView view(host.seams());
    view.OnTheme(TestTheme());
    auto component = view.component();
    view.OnShow();
    const auto frame = [&] { return minimal::testing::RenderFrame(component, 100, 40); };
    REQUIRE(Eventually([&] { return frame().find("session 0") != std::string::npos; }));

    // T8: delete moved to ctrl+d; a bare character types into the filter.
    minimal::testing::SendEvent(component, ftxui::Event::Character("d"));
    CHECK(frame().find("delete session?") == std::string::npos);
    CHECK(frame().find("/ d") != std::string::npos);
    minimal::testing::SendEvent(component, ftxui::Event::Backspace);

    CHECK(frame().find("sort: recent") != std::string::npos);
    minimal::testing::SendEvent(component, ftxui::Event::Tab);
    CHECK(frame().find("sort: name") != std::string::npos);

    minimal::testing::SendEvent(component, ftxui::Event::CtrlA);
    REQUIRE(Eventually([&] { return host.queries.size() == 2; }));
    CHECK(host.queries[1].include_all_dirs);
    CHECK_FALSE(host.queries[1].before_id.has_value());  // a fresh first page
    REQUIRE(Eventually([&] { return frame().find("all dirs") != std::string::npos; }));

    // A local filter hiding rows is not the server having more pages.
    minimal::testing::SendEvent(component, ftxui::Event::Character("z"));
    for (int i = 0; i < 3; ++i) minimal::testing::SendEvent(component, ftxui::Event::ArrowDown);
    std::this_thread::sleep_for(50ms);
    CHECK(host.queries.size() == 2);
}

TEST_CASE("the sessions view: ctrl+d on a live session says why instead of asking",
          "[session_view]") {
    // The server refuses to delete a live session -- after the confirmation.
    FakeHost host;
    session_view::SessionsView view(host.seams());
    view.OnTheme(TestTheme());
    auto component = view.component();
    view.OnShow();
    const auto frame = [&] { return minimal::testing::RenderFrame(component, 120, 40); };
    REQUIRE(Eventually([&] { return frame().find("session 1") != std::string::npos; }));
    minimal::testing::SendEvent(component, ftxui::Event::ArrowDown);   // session 0
    (void)frame();
    minimal::testing::SendEvent(component, ftxui::Event::ArrowDown);   // session 1, live
    (void)frame();
    minimal::testing::SendEvent(component, ftxui::Event::CtrlD);
    const std::string shown = frame();
    CHECK(shown.find("delete session?") == std::string::npos);
    CHECK(shown.find("cannot be deleted") != std::string::npos);
}

TEST_CASE("the sessions view: under a filter the load-more hint says to clear it",
          "[session_view]") {
    // Arrow-down loads the next page only unfiltered.
    FakeHost host;
    session_view::SessionsView view(host.seams());
    view.OnTheme(TestTheme());
    auto component = view.component();
    view.OnShow();
    const auto frame = [&] { return minimal::testing::RenderFrame(component, 160, 40); };
    REQUIRE(Eventually([&] { return frame().find("more below") != std::string::npos; }));
    minimal::testing::SendEvent(component, ftxui::Event::Character("session"));
    const std::string shown = frame();
    CHECK(shown.find("more below") == std::string::npos);
    CHECK(shown.find("clear the filter to load") != std::string::npos);
}


TEST_CASE("the sessions view: the top level only, a group unfolding to its members",
          "[session_view][groups]") {
    FakeHost host;
    v1::GroupSummary group;
    group.set_group_id("01GROUP");
    group.set_name("review-main");
    group.set_member_count(2);
    group.set_status("running");
    group.set_last_activity_unix_ms(kFreshGroup);  // above every stored session
    host.groups.push_back(group);
    host.members = {Session("m1", "planner", 50), Session("m2", "node", 40)};
    session_view::SessionsView view(host.seams());
    view.OnTheme(TestTheme());
    auto component = view.component();
    view.OnShow();
    const auto frame = [&] { return minimal::testing::RenderFrame(component, 120, 40); };
    REQUIRE(Eventually([&] { return frame().find("review-main · 2 sessions") != std::string::npos; }));
    REQUIRE_FALSE(host.queries.empty());
    CHECK(host.queries[0].roots_only);
    minimal::testing::SendEvent(component, ftxui::Event::ArrowDown);  // the group row
    (void)frame();  // a terminal renders between keys: the menu remembers the row
    minimal::testing::SendEvent(component, ftxui::Event::Return);     // unfolds, stays open
    REQUIRE(Eventually([&] { return frame().find("planner") != std::string::npos; }));
    CHECK(host.queries.back().group_id == "01GROUP");
    const auto log = host.log();
    CHECK(std::find(log.begin(), log.end(), "close sessions") == log.end());
    // The cursor stayed on the group row through the rebuild.
    minimal::testing::SendEvent(component, ftxui::Event::ArrowLeft);  // folds again
    REQUIRE(Eventually([&] { return frame().find("planner") == std::string::npos; }));
}

TEST_CASE("the sessions view: ctrl+k picks a class; → opens a row's children",
          "[session_view][retention]") {
    FakeHost host;
    host.stored.front().set_child_count(2);
    session_view::SessionsView view(host.seams());
    view.OnTheme(TestTheme());
    auto component = view.component();
    view.OnShow();
    const auto frame = [&] { return minimal::testing::RenderFrame(component, 120, 40); };
    REQUIRE(Eventually([&] { return frame().find("session 0") != std::string::npos; }));
    minimal::testing::SendEvent(component, ftxui::Event::ArrowDown);  // session 0 (+2)
    (void)frame();
    minimal::testing::SendEvent(component, ftxui::Event::ArrowRight);
    CHECK(host.log().back() == "show subagents");
    {
        std::lock_guard<std::mutex> lock(host.target->mtx);
        CHECK(host.target->session_id == "s0");
    }

    minimal::testing::SendEvent(component, ftxui::Event::CtrlK);
    REQUIRE(Eventually([&] { return frame().find("keep session: session 0") != std::string::npos; }));
    REQUIRE(Eventually([&] { return frame().find("runs") != std::string::npos; }));
    minimal::testing::SendEvent(component, ftxui::Event::ArrowDown);  // runs
    (void)frame();
    minimal::testing::SendEvent(component, ftxui::Event::Return);
    CHECK(Eventually([&] {
        const auto log = host.log();
        return std::find(log.begin(), log.end(), "retention s0 runs") != log.end();
    }));
}

TEST_CASE("the sessions view: a load-more while a group's members are out keeps their answer",
          "[session_view][groups][regression]") {
    FakeHost host;
    v1::GroupSummary group;
    group.set_group_id("01GROUP");
    group.set_name("review-main");
    group.set_member_count(2);
    group.set_last_activity_unix_ms(kFreshGroup);  // above every stored session
    host.groups.push_back(group);
    host.members = {Session("m1", "planner", 50), Session("m2", "node", 40)};
    host.HoldMembers();
    session_view::SessionsView view(host.seams());
    // Declared after the view: released before its worker is joined.
    struct Release {
        FakeHost& host;
        ~Release() { host.ReleaseMembers(); }
    } release{host};
    view.OnTheme(TestTheme());
    auto component = view.component();
    view.OnShow();
    const auto frame = [&] { return minimal::testing::RenderFrame(component, 120, 40); };
    REQUIRE(Eventually([&] { return frame().find("more below") != std::string::npos; }));
    minimal::testing::SendEvent(component, ftxui::Event::ArrowDown);  // the group row
    (void)frame();
    minimal::testing::SendEvent(component, ftxui::Event::Return);     // unfolds: its fetch is held
    (void)frame();
    // Down to the last loaded row and past it: the next page is asked for
    // (the extra presses find it already out).
    for (int i = 0; i < client::kSessionListPageSize + 5; ++i) {
        minimal::testing::SendEvent(component, ftxui::Event::ArrowDown);
    }
    (void)frame();
    host.ReleaseMembers();
    // Both answers in (the next page's five rows), then back up to the group.
    REQUIRE(Eventually([&] { return host.QueryCount() == 3; }));
    for (int i = 0; i < client::kSessionListPageSize + 20; ++i) {
        minimal::testing::SendEvent(component, ftxui::Event::ArrowUp);
    }
    CHECK(Eventually([&] { return frame().find("planner") != std::string::npos; }));
}

TEST_CASE("the sessions view: an unfolded group lists every member, page by page",
          "[session_view][groups]") {
    FakeHost host;
    v1::GroupSummary group;
    group.set_group_id("01GROUP");
    group.set_name("sweep");
    const int count = client::kSessionListPageSize + 3;
    group.set_member_count(count);
    group.set_last_activity_unix_ms(kFreshGroup);  // above every stored session
    host.groups.push_back(group);
    host.stored.resize(3);
    for (int i = 0; i < count; ++i) {
        host.members.push_back(Session("m" + std::to_string(i), "member " + std::to_string(i),
                                       5000 - i));
    }
    session_view::SessionsView view(host.seams());
    view.OnTheme(TestTheme());
    auto component = view.component();
    view.OnShow();
    const auto frame = [&] { return minimal::testing::RenderFrame(component, 120, 40); };
    REQUIRE(Eventually([&] { return frame().find("sweep") != std::string::npos; }));
    minimal::testing::SendEvent(component, ftxui::Event::ArrowDown);
    (void)frame();
    minimal::testing::SendEvent(component, ftxui::Event::Return);
    REQUIRE(Eventually([&] { return frame().find("member 0") != std::string::npos; }));
    // The second page asked from the first's next_cursor, and nothing more.
    const auto asked = host.GroupQueries();
    REQUIRE(asked.size() == 2);
    CHECK(asked[0].limit == client::kSessionListPageSize);
    REQUIRE(asked[1].before_id.has_value());
    CHECK(*asked[1].before_id == "m" + std::to_string(client::kSessionListPageSize - 1));
}

TEST_CASE("the sessions view: a failed group listing is said, not a silent gap",
          "[session_view][groups]") {
    FakeHost host;
    v1::GroupSummary group;
    group.set_group_id("01GROUP");
    group.set_name("review-main");
    group.set_member_count(2);
    group.set_last_activity_unix_ms(kFreshGroup);  // above every stored session
    host.groups.push_back(group);
    session_view::SessionsView view(host.seams());
    view.OnTheme(TestTheme());
    auto component = view.component();
    view.OnShow();
    const auto frame = [&] { return minimal::testing::RenderFrame(component, 120, 40); };
    REQUIRE(Eventually([&] { return frame().find("review-main") != std::string::npos; }));
    // The host has groups; its next listing of them fails (the worker is
    // idle: the answer above is drawn).
    host.fail_groups = true;
    view.OnShow();
    CHECK(Eventually([&] { return frame().find("groups are down") != std::string::npos; }));
}

TEST_CASE("the sessions view: a host that never lists groups shows the plain list, no error",
          "[session_view][groups][regression]") {
    // SDK contract: a defaulted (unavailable) ListGroups degrades to the
    // plain list -- not a permanent error line on every open.
    FakeHost host;
    host.stored = {Session("s1", "alpha", 50)};
    host.fail_groups = true;
    session_view::SessionsView view(host.seams());
    view.OnTheme(TestTheme());
    auto component = view.component();
    view.OnShow();
    const auto frame = [&] { return minimal::testing::RenderFrame(component, 120, 40); };
    REQUIRE(Eventually([&] { return frame().find("alpha") != std::string::npos; }));
    CHECK(frame().find("groups are down") == std::string::npos);
}

TEST_CASE("the sessions view: ctrl+d on a group with live members says why instead of asking",
          "[session_view][groups]") {
    FakeHost host;
    v1::GroupSummary group;
    group.set_group_id("01GROUP");
    group.set_name("review-main");
    group.set_member_count(2);
    group.set_live_count(1);
    group.set_last_activity_unix_ms(kFreshGroup);  // above every stored session
    host.groups.push_back(group);
    session_view::SessionsView view(host.seams());
    view.OnTheme(TestTheme());
    auto component = view.component();
    view.OnShow();
    const auto frame = [&] { return minimal::testing::RenderFrame(component, 120, 40); };
    REQUIRE(Eventually([&] { return frame().find("review-main") != std::string::npos; }));
    minimal::testing::SendEvent(component, ftxui::Event::ArrowDown);  // the group row
    (void)frame();
    minimal::testing::SendEvent(component, ftxui::Event::CtrlD);
    const std::string shown = frame();
    CHECK(shown.find("cannot be deleted") != std::string::npos);
}
