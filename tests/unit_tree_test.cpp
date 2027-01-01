// session-view's member tree and finder (plugins/client/session-view,
// unit_tree*.hpp): the store paged per node, live rows first and the live
// set overlaid, finished branches folded, the filters as server queries, the
// finder's text scan, the panel's own keys and what it hands back to the
// prompt, opening on its own at a unit's second session, and the cost column
// fetched a page at a time.

#include <catch2/catch_test_macros.hpp>

#include <algorithm>
#include <chrono>
#include <limits>
#include <map>
#include <memory>
#include <mutex>
#include <string>
#include <string_view>
#include <thread>
#include <vector>

#include <ftxui/component/event.hpp>
#include <ftxui/dom/elements.hpp>
#include <ftxui/screen/screen.hpp>
#include <nlohmann/json.hpp>

#include "minimal/client/sdk/key_event_parser.hpp"
#include "minimal/client/sdk/list_model.hpp"
#include "minimal/client/ui_policy.hpp"
#include "minimal/client/view/frame_renderer.hpp"
#include "minimal/v1/session_service.pb.h"
#include "../plugins/client/session-view/policy.hpp"
#include "unit_tree.hpp"
#include "unit_tree_view.hpp"
#include "widget_kit_fixture.hpp"

using namespace std::chrono_literals;
namespace v1 = minimal::v1;
namespace client = minimal::client;
using minimal::client::ListModel;
using minimal::client::ListRow;
namespace plugins = minimal::client::plugins;
namespace sv = minimal::session_view;

namespace {

using Kind = ListModel::Line::Kind;

v1::SessionSummary Summary(const std::string& id, const std::string& launcher, std::int64_t updated,
                           v1::SessionLiveState live, const std::string& root = "root",
                           int depth = 1) {
    v1::SessionSummary s;
    s.set_session_id(id);
    s.set_name(id);
    s.set_agent_preset("explore");
    s.set_updated_at_unix_ms(updated);
    s.set_created_at_unix_ms(updated);   // a test that tells them apart sets its own
    s.set_launched_by_session_id(launcher);
    s.set_root_session_id(root);
    s.set_depth(depth);
    s.set_live_state(live);
    s.set_is_live(live != v1::SESSION_LIVE_STATE_NOT_LIVE);
    if (live == v1::SESSION_LIVE_STATE_NOT_LIVE || live == v1::SESSION_LIVE_STATE_ENDED) {
        s.mutable_outcome()->set_stop_reason("end_turn");
    }
    return s;
}

plugins::UnitMember Member(const std::string& id, const std::string& launcher,
                           const std::string& state, int level = 1) {
    plugins::UnitMember m;
    m.session_id = id;
    m.launched_by = launcher;
    m.state = state;
    m.level = level;
    return m;
}

v1::SessionOutcome OutcomeOf(const v1::SessionSummary& s) {
    if (!s.outcome().failure().empty()) return v1::SESSION_OUTCOME_FAILED;
    if (s.outcome().stop_reason() == "end_turn") return v1::SESSION_OUTCOME_DONE;
    if (s.outcome().stop_reason().empty()) return v1::SESSION_OUTCOME_NONE;
    return v1::SESSION_OUTCOME_CUT_OFF;
}

// The server in miniature, the host around it, and the focused tab's unit.
class FakeHost final : public plugins::HostUi,
                       public plugins::HostActions,
                       public plugins::ClientApi {
public:
    // --- HostUi
    void RequestRedraw() override {}
    void ShowView(const std::string& id) override { Record("show " + id); }
    void CloseView(const std::string& id) override { Record("close " + id); }
    void SetPanelVisible(const std::string& id, bool visible) override {
        Record(std::string(visible ? "visible " : "hidden ") + id);
    }
    void FocusPanel(const std::string& id) override { Record("focus " + id); }
    std::vector<plugins::KeyBindingInfo> KeyBindings() const override { return {}; }
    std::vector<client::CommandCatalogEntry> CommandCatalog() const override { return {}; }
    std::vector<std::string> ThemeNames() const override { return {}; }
    int PanelRows() const override { return 20; }
    std::shared_ptr<const plugins::TabActivitySnapshot> Activity() const override {
        std::lock_guard<std::mutex> lock(mtx_);
        return activity_;
    }

    // --- HostActions
    void InsertPrompt(const std::string&) override {}
    void SetTheme(const std::string&) override {}
    void ChooseAgent(const std::string&) override {}
    void ChooseModel(const std::string&) override {}
    void ChooseDefaultModel(const std::string&) override {}
    void ChooseDefaultAgent(const std::string&) override {}
    void SetSubagentModel(const std::string&) override {}
    void NewTab() override {}
    void OpenSession(const std::string&, bool) override {}
    void SelectMember(const std::string& id) override { Record("member " + id); }
    void PopOut(const std::string& id) override { Record("pop " + id); }
    void StopMember(const std::string& id) override { Record("stop " + id); }
    void TerminateMember(const std::string& id) override { Record("end " + id); }
    void SetClientPluginEnabled(const std::string&, bool,
                                std::function<void(const std::string&)>) override {}

    // --- ClientApi
    std::optional<MessagePage> GetMessages(const std::string&, std::optional<std::int64_t>,
                                           int) override {
        return std::nullopt;
    }
    // The cost-tracker's totals_many, when `cost_tracker` is on: `costs`
    // answers the ids it knows.
    std::optional<std::string> PluginCall(const std::string& plugin, const std::string& method,
                                          const std::string& payload) override {
        std::lock_guard<std::mutex> lock(mtx_);
        plugin_calls.push_back(plugin + " " + method + " " + payload);
        if (!cost_tracker || plugin != "cost-tracker" || method != "totals_many") {
            return std::nullopt;
        }
        if (cost_calls_left == 0) return std::nullopt;
        if (cost_calls_left > 0) --cost_calls_left;
        nlohmann::json totals = nlohmann::json::object();
        const auto request = nlohmann::json::parse(payload);
        for (const auto& id : request.at("session_ids")) {
            const auto it = costs.find(id.get<std::string>());
            if (it != costs.end()) totals[it->first] = it->second;
        }
        return nlohmann::json{{"totals", std::move(totals)}}.dump();
    }
    std::optional<v1::ListModelsResponse> ListModels(bool, std::string*) override {
        return std::nullopt;
    }
    std::optional<v1::ListAgentPresetsResponse> ListAgentPresets(std::string* error) override {
        {
            std::lock_guard<std::mutex> lock(mtx_);
            ++preset_asks;
            if (preset_failures > 0) {
                --preset_failures;
                if (error != nullptr) *error = "not yet";
                return std::nullopt;
            }
        }
        v1::ListAgentPresetsResponse response;
        response.add_presets()->set_name("explore");
        auto* build = response.add_presets();
        build->set_name("build");
        build->set_display_name("Builder");
        return response;
    }
    bool DeleteSession(const std::string&, std::string*) override { return false; }
    client::SubscribeOutcome PluginSubscribe(const std::string&, const std::string&,
                                             const std::string&,
                                             const std::function<bool(const std::string&)>&) override {
        return client::SubscribeOutcome::kError;
    }
    std::optional<v1::ListSessionsResponse> ListSessions(const SessionQuery& query,
                                                         std::string* error) override {
        std::lock_guard<std::mutex> lock(mtx_);
        queries.push_back(query);
        if (fail) {
            if (error != nullptr) *error = "boom";
            return std::nullopt;
        }
        std::vector<v1::SessionSummary> rows = store;
        // (updated_at DESC, id ASC), as the server keys its pages.
        std::sort(rows.begin(), rows.end(), [](const auto& a, const auto& b) {
            if (a.updated_at_unix_ms() != b.updated_at_unix_ms()) {
                return a.updated_at_unix_ms() > b.updated_at_unix_ms();
            }
            return a.session_id() < b.session_id();
        });
        const auto any_of = [](const auto& list, const auto& value) {
            return list.empty() || std::find(list.begin(), list.end(), value) != list.end();
        };
        v1::ListSessionsResponse response;
        const int limit = query.limit > 0 ? query.limit : 200;
        for (const auto& s : rows) {
            if (!query.children_of.empty() && s.launched_by_session_id() != query.children_of) continue;
            if (!query.root_session_id.empty() && s.session_id() != query.root_session_id &&
                s.root_session_id() != query.root_session_id) {
                continue;
            }
            if (!query.group_id.empty() && (s.group_id() != query.group_id || s.depth() != 0)) continue;
            if (!any_of(query.live_states, s.live_state())) continue;
            if (!any_of(query.outcomes, OutcomeOf(s))) continue;
            if (!any_of(query.agent_presets, s.agent_preset())) continue;
            if (query.before_updated_at) {
                const bool past = s.updated_at_unix_ms() < *query.before_updated_at ||
                                  (s.updated_at_unix_ms() == *query.before_updated_at &&
                                   s.session_id() > *query.before_id);
                if (!past) continue;
            }
            if (response.sessions_size() == limit) {
                const auto& last = response.sessions(limit - 1);
                response.mutable_next_cursor()->set_updated_at_unix_ms(last.updated_at_unix_ms());
                response.mutable_next_cursor()->set_session_id(last.session_id());
                break;
            }
            *response.add_sessions() = s;
        }
        // A broken server: a next_cursor behind every row, on every page.
        if (backward_cursor) {
            response.mutable_next_cursor()->set_updated_at_unix_ms(1'000'000);
            response.mutable_next_cursor()->set_session_id("zzz");
        }
        return response;
    }

    // --- the test's side
    void SetUnit(std::string kind, std::string unit_id, std::vector<plugins::UnitMember> members,
                 std::string shown = "root", std::string display_name = "the unit") {
        auto snapshot = std::make_shared<plugins::TabActivitySnapshot>();
        {
            std::lock_guard<std::mutex> lock(mtx_);
            snapshot->version = activity_ != nullptr ? activity_->version + 1 : 1;
        }
        plugins::TabActivity tab;
        tab.tab_id = "t1";
        tab.focused = true;
        tab.unit_kind = std::move(kind);
        tab.unit_id = std::move(unit_id);
        tab.display_name = std::move(display_name);
        tab.session_id = std::move(shown);
        tab.unit_members = std::move(members);
        snapshot->tabs.push_back(std::move(tab));
        plugins::TabActivity other;
        other.tab_id = "t2";
        other.unit_id = "elsewhere";
        snapshot->tabs.push_back(std::move(other));
        std::lock_guard<std::mutex> lock(mtx_);
        activity_ = std::move(snapshot);
    }
    void SetMembers(const std::string& tab_id, int members) {
        auto snapshot = std::make_shared<plugins::TabActivitySnapshot>(*Activity());
        ++snapshot->version;
        for (auto& tab : snapshot->tabs) {
            if (tab.tab_id == tab_id) tab.members = members;
        }
        std::lock_guard<std::mutex> lock(mtx_);
        activity_ = std::move(snapshot);
    }
    void Focus(const std::string& tab_id) {
        auto snapshot = std::make_shared<plugins::TabActivitySnapshot>(*Activity());
        ++snapshot->version;
        for (auto& tab : snapshot->tabs) tab.focused = tab.tab_id == tab_id;
        std::lock_guard<std::mutex> lock(mtx_);
        activity_ = std::move(snapshot);
    }
    std::vector<SessionQuery> TakeQueries() {
        std::lock_guard<std::mutex> lock(mtx_);
        return std::exchange(queries, {});
    }
    void Record(std::string entry) {
        std::lock_guard<std::mutex> lock(mtx_);
        log.push_back(std::move(entry));
    }
    std::vector<std::string> Log() {
        std::lock_guard<std::mutex> lock(mtx_);
        return log;
    }

    std::vector<std::string> TakePluginCalls() {
        std::lock_guard<std::mutex> lock(mtx_);
        return std::exchange(plugin_calls, {});
    }

    std::vector<v1::SessionSummary> store;
    std::vector<SessionQuery> queries;
    std::vector<std::string> plugin_calls;
    bool cost_tracker = false;
    int cost_calls_left = -1;   // -1: every call answered
    std::map<std::string, nlohmann::json> costs;
    std::vector<std::string> log;
    bool fail = false;
    bool backward_cursor = false;
    int preset_failures = 0;
    int preset_asks = 0;

private:
    mutable std::mutex mtx_;
    std::shared_ptr<const plugins::TabActivitySnapshot> activity_ =
        std::make_shared<plugins::TabActivitySnapshot>();
};

// A unit: root, with two live runs (one waiting), a finished one with a
// child of its own, and stored history past one page.
void SeedUnit(FakeHost& host) {
    host.store = {
        Summary("root", "", 100, v1::SESSION_LIVE_STATE_IDLE, "", 0),
        Summary("runner", "root", 50, v1::SESSION_LIVE_STATE_RUNNING),
        Summary("asker", "root", 40, v1::SESSION_LIVE_STATE_WAITING),
        Summary("old-1", "root", 90, v1::SESSION_LIVE_STATE_NOT_LIVE),
        Summary("old-2", "root", 80, v1::SESSION_LIVE_STATE_NOT_LIVE),
        Summary("old-3", "root", 70, v1::SESSION_LIVE_STATE_NOT_LIVE),
        Summary("grandkid", "runner", 45, v1::SESSION_LIVE_STATE_RUNNING, "root", 2),
        Summary("old-kid", "old-1", 85, v1::SESSION_LIVE_STATE_NOT_LIVE, "root", 2),
    };
    for (auto& s : host.store) {
        if (s.session_id() == "runner") s.set_child_count(1);
        if (s.session_id() == "old-1") s.set_child_count(1);
        if (s.session_id() == "asker") s.set_pending_prompt_kind("permission");
    }
    host.SetUnit("session", "root",
                 {Member("root", "", "idle", 0), Member("runner", "root", "running"),
                  Member("asker", "root", "waiting"), Member("grandkid", "runner", "running", 2)});
}

ListModel::Options Inline(std::vector<client::ListFilter> filters, int page_size) {
    ListModel::Options options;
    options.filters = std::move(filters);
    options.page_size = page_size;
    return options;
}

std::vector<std::string> Ids(const ListModel& model) {
    std::vector<std::string> ids;
    for (const auto& line : model.Lines()) {
        const std::string indent(static_cast<std::size_t>(line.depth) * 2, ' ');
        switch (line.kind) {
            case Kind::Row: ids.push_back(indent + line.row.id); break;
            case Kind::More: ids.push_back(indent + "<more>"); break;
            case Kind::Loading: ids.push_back(indent + "<loading>"); break;
            case Kind::Error: ids.push_back(indent + "<error " + line.error + ">"); break;
        }
    }
    return ids;
}

bool Has(const std::vector<std::string>& ids, const std::string& id) {
    return std::find(ids.begin(), ids.end(), id) != ids.end();
}

// keybindings.json as the host resolves it: every declared default.
class DefaultKeys final : public plugins::ActionKeys {
public:
    DefaultKeys() {
        for (const auto& action : sv::TreeActions()) bound_[action.id] = action.default_key;
    }
    bool Matches(std::string_view action, const ftxui::Event& event) const override {
        const auto it = bound_.find(std::string(action));
        if (it == bound_.end()) return false;
        const auto events = client::ParseKeySpec(it->second);
        return std::find(events.begin(), events.end(), event) != events.end();
    }
    std::string KeyFor(std::string_view action) const override {
        const auto it = bound_.find(std::string(action));
        return it == bound_.end() ? std::string() : it->second;
    }

private:
    std::map<std::string, std::string> bound_;
};

std::shared_ptr<sv::MemberSource> SourceFor(FakeHost& host, sv::MemberSource::Mode mode) {
    auto source = std::make_shared<sv::MemberSource>(&host, mode);
    source->SetScope(sv::FocusedScope(*host.Activity()));
    return source;
}

client::Theme TestTheme() {
    return client::Theme::Parse(R"({"name":"test","colors":{}})", client::ColorDepth::Truecolor);
}

ftxui::Event Key(const std::string& spec) { return client::ParseKeySpec(spec).at(0); }

template <typename Pred>
bool Eventually(Pred pred) {
    for (int i = 0; i < 500; ++i) {
        if (pred()) return true;
        std::this_thread::sleep_for(5ms);
    }
    return pred();
}

// The frame's cells as plain text (no styling escapes).
std::string Text(const ftxui::Component& component, int width = 60) {
    auto screen = ftxui::Screen::Create(ftxui::Dimension::Fixed(width), ftxui::Dimension::Fixed(24));
    ftxui::Render(screen, component->Render());
    std::string text;
    for (int y = 0; y < screen.dimy(); ++y) {
        for (int x = 0; x < screen.dimx(); ++x) {
            const auto& cell = screen.at(x, y);
            text += cell.empty() ? " " : cell;
        }
        text += "\n";
    }
    return text;
}

}  // namespace

TEST_CASE("unit tree: the root on top, its runs paged under it live-first, lazy children",
          "[unit_tree]") {
    FakeHost host;
    SeedUnit(host);
    auto source = SourceFor(host, sv::MemberSource::Mode::Tree);
    ListModel model(source, Inline(sv::TreeFilters(), 2));
    model.Pump();
    model.Viewport(3);
    // The root, open; under it the waiting run, the running one (open: a
    // live run under it), then the stored ones a page at a time. The
    // finished run with history under it stays closed -- nothing fetched.
    CHECK(Ids(model) == std::vector<std::string>{"root", "  asker", "  runner", "    grandkid",
                                                 "  old-1", "  old-2", "  <more>"});
    auto queries = host.TakeQueries();
    REQUIRE(queries.size() == 4);
    // The live ones in one query, whatever the page size...
    CHECK(queries[0].children_of == "root");
    CHECK(queries[0].live_states.size() == 4);
    CHECK(queries[0].outcomes.empty());
    // ...then a page of the stored ones...
    CHECK(queries[1].children_of == "root");
    CHECK(queries[1].live_states == std::vector<v1::SessionLiveState>{v1::SESSION_LIVE_STATE_NOT_LIVE});
    CHECK(queries[1].limit == 2);
    CHECK_FALSE(queries[1].before_updated_at.has_value());
    // ...and the open run's children the same way.
    CHECK(queries[2].children_of == "runner");
    CHECK(queries[3].children_of == "runner");

    // The "more" in view: the next stored page, past the cursor.
    model.Viewport(20);
    queries = host.TakeQueries();
    REQUIRE(queries.size() == 1);
    CHECK(queries[0].before_updated_at == 80);
    CHECK(queries[0].before_id == "old-2");
    CHECK(queries[0].live_states == std::vector<v1::SessionLiveState>{v1::SESSION_LIVE_STATE_NOT_LIVE});
    CHECK(Ids(model).back() == "  old-3");

    // A finished run unfolds on demand, its children fetched then.
    REQUIRE(model.SelectId("old-1"));
    model.Unfold();
    model.Pump();
    CHECK(Has(Ids(model), "    old-kid"));
    queries = host.TakeQueries();
    REQUIRE_FALSE(queries.empty());
    CHECK(queries[0].children_of == "old-1");
}

TEST_CASE("unit tree: live siblings of a rank list newest launched first, not by last activity",
          "[unit_tree]") {
    // The listing orders by last activity: running siblings reshuffled with
    // every message, and member.next/previous could not follow them.
    FakeHost host;
    auto first = Summary("first", "root", 90, v1::SESSION_LIVE_STATE_RUNNING);
    first.set_created_at_unix_ms(10);   // launched first, busiest since
    auto second = Summary("second", "root", 60, v1::SESSION_LIVE_STATE_RUNNING);
    second.set_created_at_unix_ms(20);
    auto third = Summary("third", "root", 70, v1::SESSION_LIVE_STATE_RUNNING);
    third.set_created_at_unix_ms(30);
    host.store = {Summary("root", "", 100, v1::SESSION_LIVE_STATE_IDLE, "", 0), first, second,
                  third};
    host.SetUnit("session", "root",
                 {Member("root", "", "idle", 0), Member("first", "root", "running", 1),
                  Member("second", "root", "running", 1), Member("third", "root", "running", 1)});
    auto source = SourceFor(host, sv::MemberSource::Mode::Tree);
    ListModel model(source, Inline(sv::TreeFilters(), 10));
    model.Pump();
    CHECK(Ids(model) == std::vector<std::string>{"root", "  third", "  second", "  first"});
}

TEST_CASE("unit tree: the live set overlays each row and reorders it; a finished branch folds",
          "[unit_tree]") {
    FakeHost host;
    SeedUnit(host);
    auto source = SourceFor(host, sv::MemberSource::Mode::Tree);
    ListModel model(source, Inline(sv::TreeFilters(), 10));
    model.Pump();
    REQUIRE(Ids(model)[1] == "  asker");

    // The watch says the running one now waits, the waiting one runs: the
    // store has not caught up, the rows follow the watch.
    host.SetUnit("session", "root",
                 {Member("root", "", "idle", 0), Member("runner", "root", "waiting"),
                  Member("asker", "root", "running"), Member("grandkid", "runner", "running", 2)});
    source->SetScope(sv::FocusedScope(*host.Activity()));
    model.Pump();
    CHECK(Ids(model)[1] == "  runner");
    const auto* runner = client::ListItem<sv::MemberItem>(model.Lines()[1].row);
    REQUIRE(runner != nullptr);
    CHECK(runner->live == sv::MemberLive::kWaiting);
    CHECK(Ids(model)[3] == "  asker");

    // Everything under the runner ends: its branch folds by itself.
    host.SetUnit("session", "root",
                 {Member("root", "", "idle", 0), Member("runner", "root", "waiting"),
                  Member("asker", "root", "running"), Member("grandkid", "runner", "done", 2)});
    source->SetScope(sv::FocusedScope(*host.Activity()));
    model.Pump();
    CHECK_FALSE(Has(Ids(model), "    grandkid"));

    // The user's own fold wins: unfolded, it stays open whatever the live
    // set says; the live root, folded, stays closed.
    REQUIRE(model.SelectId("runner"));
    model.Unfold();
    model.Pump();
    CHECK(Has(Ids(model), "    grandkid"));
    REQUIRE(model.SelectId("root"));
    model.Fold();
    host.SetUnit("session", "root",
                 {Member("root", "", "running", 0), Member("runner", "root", "running"),
                  Member("asker", "root", "running"), Member("grandkid", "runner", "running", 2)});
    source->SetScope(sv::FocusedScope(*host.Activity()));
    model.Pump();
    CHECK(Ids(model) == std::vector<std::string>{"root"});
}

TEST_CASE("unit tree: open nodes are the launchers of what is live", "[unit_tree]") {
    sv::UnitScope scope;
    scope.members = {Member("root", "", "idle", 0), Member("a", "root", "done"),
                     Member("b", "a", "running", 2), Member("c", "root", "gone"),
                     Member("d", "c", "done", 2)};
    CHECK(sv::OpenNodes(scope) == std::set<std::string>{"root", "a"});
    CHECK(sv::LiveRank(sv::MemberLive::kWaiting) < sv::LiveRank(sv::MemberLive::kRunning));
    CHECK(sv::LiveRank(sv::MemberLive::kRunning) < sv::LiveRank(sv::MemberLive::kIdle));
    CHECK(sv::LiveRank(sv::MemberLive::kIdle) < sv::LiveRank(sv::MemberLive::kDone));
    CHECK(sv::LiveRank(sv::MemberLive::kDone) < sv::LiveRank(sv::MemberLive::kStored));
}

TEST_CASE("unit tree: the filters are queries -- the boxes to states and outcomes, the preset",
          "[unit_tree]") {
    auto filter = client::DefaultFilterState(sv::FinderFilters());
    CHECK(sv::IsTree(filter));
    auto plan = sv::PlanFor(filter);
    CHECK(plan.live.size() == 4);
    CHECK(plan.stored);
    CHECK(plan.outcomes.empty());
    CHECK(plan.presets.empty());

    // Only failed: stored failures, and the open finished ones (sorted out
    // by their outcome after the query).
    filter.toggles[sv::kWaitingToggle] = false;
    filter.toggles[sv::kRunningToggle] = false;
    filter.toggles[sv::kDoneToggle] = false;
    CHECK_FALSE(sv::IsTree(filter));
    plan = sv::PlanFor(filter);
    CHECK(plan.live == std::vector<v1::SessionLiveState>{v1::SESSION_LIVE_STATE_ENDED});
    CHECK(plan.outcomes == std::vector<v1::SessionOutcome>{v1::SESSION_OUTCOME_FAILED});
    // Only needs-you: no stored page at all.
    filter.toggles[sv::kWaitingToggle] = true;
    filter.toggles[sv::kFailedToggle] = false;
    plan = sv::PlanFor(filter);
    CHECK(plan.live == std::vector<v1::SessionLiveState>{v1::SESSION_LIVE_STATE_WAITING});
    CHECK_FALSE(plan.stored);
    // A preset.
    filter = client::DefaultFilterState(sv::FinderFilters());
    filter.choices[sv::kPresetFilter] = "explore";
    CHECK_FALSE(sv::IsTree(filter));
    CHECK(sv::PlanFor(filter).presets == std::vector<std::string>{"explore"});

    // Which box a row answers to.
    sv::MemberItem item;
    item.live = sv::MemberLive::kIdle;
    CHECK(std::string(sv::ToggleOf(item)) == sv::kRunningToggle);
    item.live = sv::MemberLive::kDone;
    item.outcome = sv::MemberOutcome::kFailed;
    CHECK(std::string(sv::ToggleOf(item)) == sv::kFailedToggle);
    item.live = sv::MemberLive::kStored;
    item.outcome = sv::MemberOutcome::kCutOff;
    CHECK(std::string(sv::ToggleOf(item)) == sv::kDoneToggle);

    // The cursor round-trips; garbage starts over.
    v1::SessionCursor cursor;
    cursor.set_updated_at_unix_ms(42);
    cursor.set_session_id("a:b");
    const auto decoded = sv::DecodeCursor(sv::EncodeCursor(cursor));
    REQUIRE(decoded.has_value());
    CHECK(decoded->updated_at_unix_ms() == 42);
    CHECK(decoded->session_id() == "a:b");
    CHECK_FALSE(sv::DecodeCursor("x:y").has_value());
    CHECK_FALSE(sv::DecodeCursor("").has_value());
}

TEST_CASE("unit tree: filtered, the unit lists flat -- a waiting grandchild is not hidden",
          "[unit_tree]") {
    FakeHost host;
    SeedUnit(host);
    host.store.push_back(Summary("deep-ask", "grandkid", 44, v1::SESSION_LIVE_STATE_WAITING, "root", 3));
    auto source = SourceFor(host, sv::MemberSource::Mode::Tree);
    ListModel model(source, Inline(sv::TreeFilters(), 10));
    model.Pump();
    host.TakeQueries();

    // Needs-you only.
    model.SetToggle(sv::kRunningToggle, false);
    model.SetToggle(sv::kFailedToggle, false);
    model.SetToggle(sv::kDoneToggle, false);
    model.Pump();
    // Newest first among equals: the deeper one asked later.
    CHECK(Ids(model) == std::vector<std::string>{"deep-ask", "asker"});
    auto queries = host.TakeQueries();
    REQUIRE_FALSE(queries.empty());
    const auto& last = queries.back();
    CHECK(last.root_session_id == "root");
    CHECK(last.children_of.empty());
    CHECK(last.live_states == std::vector<v1::SessionLiveState>{v1::SESSION_LIVE_STATE_WAITING});

    // Every box again, and a preset: the unit's runs of that preset.
    model.SetToggle(sv::kRunningToggle, true);
    model.SetToggle(sv::kFailedToggle, true);
    model.SetToggle(sv::kDoneToggle, true);
    model.SetChoices(sv::kPresetFilter, {{sv::kAnyPreset, "any"}, {"explore", "explore"}});
    model.SetChoice(sv::kPresetFilter, "explore");
    model.Pump();
    queries = host.TakeQueries();
    REQUIRE_FALSE(queries.empty());
    CHECK(queries.back().agent_presets == std::vector<std::string>{"explore"});
    // The root itself is listed among the rest, marked as the unit's own.
    CHECK(Has(Ids(model), "root"));
    // Back to "any": the tree again.
    model.SetChoice(sv::kPresetFilter, sv::kAnyPreset);
    model.Pump();
    CHECK(Ids(model).front() == "root");
    CHECK(Ids(model)[1] == "  asker");
}

TEST_CASE("unit tree: a group's members top the tree; no session is a note", "[unit_tree]") {
    FakeHost host;
    auto a = Summary("m-a", "", 10, v1::SESSION_LIVE_STATE_NOT_LIVE, "", 0);
    a.set_group_id("g1");
    auto b = Summary("m-b", "", 20, v1::SESSION_LIVE_STATE_RUNNING, "", 0);
    b.set_group_id("g1");
    host.store = {a, b};
    host.SetUnit("group", "g1", {Member("m-b", "", "running", 0)}, "m-b");
    auto source = SourceFor(host, sv::MemberSource::Mode::Tree);
    ListModel model(source, Inline(sv::TreeFilters(), 10));
    model.Pump();
    CHECK(Ids(model) == std::vector<std::string>{"m-b", "m-a"});
    CHECK(host.TakeQueries().front().group_id == "g1");

    host.SetUnit("", "", {});
    auto none = SourceFor(host, sv::MemberSource::Mode::Tree);
    ListModel empty(none, Inline(sv::TreeFilters(), 10));
    empty.Pump();
    REQUIRE(empty.Lines().size() == 1);
    CHECK_FALSE(empty.Lines()[0].row.selectable);
    const auto* note = client::ListItem<sv::MemberItem>(empty.Lines()[0].row);
    REQUIRE(note != nullptr);
    CHECK(note->note == "(no session yet)");
    CHECK(host.TakeQueries().empty());
}

TEST_CASE("member finder: text scans stored pages for a page of matches, and stops at a bound",
          "[unit_tree]") {
    FakeHost host;
    SeedUnit(host);
    for (int i = 0; i < 30; ++i) {
        host.store.push_back(Summary("noise-" + std::to_string(i), "root", 30 - i,
                                     v1::SESSION_LIVE_STATE_NOT_LIVE));
    }
    host.store.push_back(Summary("fix-tests", "root", 0, v1::SESSION_LIVE_STATE_NOT_LIVE));
    auto source = SourceFor(host, sv::MemberSource::Mode::Finder);
    ListModel model(source, Inline(sv::FinderFilters(), 4));
    model.Pump();
    host.TakeQueries();

    model.SetText("FIX");
    model.Pump();
    // Case-insensitive, by title, preset or id. Five pages of noise and no
    // match: the answer is "more", not a walk through the whole history.
    CHECK(Ids(model) == std::vector<std::string>{"<more>"});
    const auto queries = host.TakeQueries();
    CHECK(queries.size() == 1 + 5);
    CHECK(queries.back().before_updated_at.has_value());
    // In view, the "more" goes on from there, to the match.
    model.Viewport(10);
    CHECK(Ids(model) == std::vector<std::string>{"fix-tests"});
    // A preset matches too.
    model.SetText("expl");
    model.Pump();
    CHECK(Ids(model).size() > 4);

    // A page of matches is the end of the scan: no page past it is asked.
    host.TakeQueries();
    model.SetText("old");
    model.Pump();
    const auto old = host.TakeQueries();
    CHECK(old.size() == 1 + 1);   // the live query, one stored page
    CHECK(Ids(model) == std::vector<std::string>{"old-1", "old-kid", "old-2", "old-3", "<more>"});
}

TEST_CASE("member finder: Enter shows the run and closes; it opens with no text",
          "[unit_tree]") {
    FakeHost host;
    SeedUnit(host);
    auto tree = std::make_shared<sv::UnitTree>(&host, &host, &host);
    sv::UnitTreeSeams seams{&host, &host,
                            &minimal_test::CoreWidgetKit(), nullptr};
    sv::MemberFinderView finder(tree, seams);
    finder.OnTheme(TestTheme());
    CHECK(finder.spec().id == sv::kFinderViewId);
    CHECK(finder.spec().placement == plugins::ViewPlacement::Modal);
    CHECK(finder.spec().default_keybinding == "alt+/");
    const auto component = finder.component();
    finder.OnShow();
    REQUIRE(Eventually([&] { return Text(component, 100).find("asker") != std::string::npos; }));

    for (const char c : std::string("ask")) {
        REQUIRE(component->OnEvent(ftxui::Event::Character(std::string(1, c))));
    }
    REQUIRE(Eventually([&] {
        const auto text = Text(component, 100);
        return text.find("asker") != std::string::npos && text.find("runner") == std::string::npos;
    }));
    CHECK(Text(component, 100).find("waiting (permission)") != std::string::npos);
    REQUIRE(component->OnEvent(ftxui::Event::Return));
    const auto log = host.Log();
    CHECK(std::find(log.begin(), log.end(), "member asker") != log.end());
    CHECK(std::find(log.begin(), log.end(), "close unit.find") != log.end());
    // The tree's cursor followed the jump.
    CHECK(tree->tree()->Memory().selected_id == "asker");

    // Opened again: a fresh search.
    finder.OnShow();
    CHECK(tree->finder()->Filter().text.empty());
}

TEST_CASE("unit tree panel: navigation only -- its verbs on the cursor's run, the rest declined",
          "[unit_tree]") {
    FakeHost host;
    SeedUnit(host);
    auto tree = std::make_shared<sv::UnitTree>(&host, &host, &host);
    sv::UnitTreeSeams seams{&host, &host,
                            &minimal_test::CoreWidgetKit(), nullptr};
    const DefaultKeys keys;
    seams.keys = &keys;
    sv::UnitTreeView view(tree, seams);
    view.OnTheme(TestTheme());
    CHECK(view.spec().id == sv::kTreeViewId);
    CHECK(view.spec().placement == plugins::ViewPlacement::Side);
    CHECK(view.spec().default_keybinding == "alt+s");
    const auto panel = view.component();
    REQUIRE(Eventually([&] { return Text(panel, 30).find("asker") != std::string::npos; }));
    auto text = Text(panel, 30);
    INFO(text);
    // The compact header of controls, the waiting one first with its "!".
    CHECK(text.find("✓you ✓run ✓fail ✓done any▾") != std::string::npos);
    CHECK(text.find("! asker") != std::string::npos);
    CHECK(text.find("1 waiting · 2 running") != std::string::npos);
    CHECK(text.find("the unit ◂") != std::string::npos);   // the chat's own member

    // Enter shows the cursor's member.
    REQUIRE(panel->OnEvent(ftxui::Event::ArrowDown));
    REQUIRE(panel->OnEvent(ftxui::Event::Return));
    CHECK(host.Log().back() == "member asker");
    // Its verbs: pop out, stop; ending it asks first.
    REQUIRE(panel->OnEvent(Key("alt+w")));
    CHECK(host.Log().back() == "pop asker");
    REQUIRE(panel->OnEvent(Key("ctrl+x")));
    CHECK(host.Log().back() == "stop asker");
    REQUIRE(panel->OnEvent(Key("ctrl+alt+x")));
    CHECK(host.Log().back() == "stop asker");
    CHECK(Text(panel, 60).find("ctrl+alt+x again: end asker") != std::string::npos);
    // Escape answers no, and only that: the next press asks again.
    REQUIRE(panel->OnEvent(ftxui::Event::Escape));
    REQUIRE(panel->OnEvent(Key("ctrl+alt+x")));
    CHECK(host.Log().back() == "stop asker");
    // Another key in between answers no too.
    REQUIRE(panel->OnEvent(ftxui::Event::ArrowDown));
    REQUIRE(panel->OnEvent(ftxui::Event::ArrowUp));
    REQUIRE(panel->OnEvent(Key("ctrl+alt+x")));
    CHECK(host.Log().back() == "stop asker");
    REQUIRE(panel->OnEvent(Key("ctrl+alt+x")));
    CHECK(host.Log().back() == "end asker");
    // A wheel tick between the presses keeps the question (only a click
    // answers no).
    REQUIRE(panel->OnEvent(Key("ctrl+alt+x")));
    ftxui::Mouse wheel;
    wheel.button = ftxui::Mouse::WheelDown;
    wheel.motion = ftxui::Mouse::Pressed;
    panel->OnEvent(ftxui::Event::Mouse("", wheel));
    CHECK(Text(panel, 60).find("ctrl+alt+x again") != std::string::npos);
    REQUIRE(panel->OnEvent(ftxui::Event::Escape));
    // The root: no pop-out of the tab's own session.
    REQUIRE(panel->OnEvent(ftxui::Event::ArrowUp));
    REQUIRE(panel->OnEvent(Key("alt+w")));
    CHECK(host.Log().back() == "end asker");

    // A box by its own key; `/` opens the finder.
    REQUIRE(panel->OnEvent(Key("ctrl+a")));
    CHECK_FALSE(tree->tree()->Filter().IsOn(sv::kWaitingToggle));
    REQUIRE(panel->OnEvent(ftxui::Event::Character("/")));
    CHECK(host.Log().back() == "show unit.find");

    // No text field: a printable key, and Escape, go back to the host (which
    // hands them, and the keyboard, to the prompt).
    CHECK_FALSE(panel->OnEvent(ftxui::Event::Character("x")));
    CHECK_FALSE(panel->OnEvent(ftxui::Event::Escape));
}

TEST_CASE("unit tree panel: a run another client started is not stopped from here",
          "[unit_tree]") {
    FakeHost host;
    SeedUnit(host);
    auto run = Summary("bash-run", "root", 60, v1::SESSION_LIVE_STATE_RUNNING, "", 0);
    host.store.push_back(run);
    auto tree = std::make_shared<sv::UnitTree>(&host, &host, &host);
    sv::UnitTreeSeams seams{&host, &host,
                            &minimal_test::CoreWidgetKit(), nullptr};
    sv::UnitTreeView view(tree, seams);
    view.OnTheme(TestTheme());
    const auto panel = view.component();
    REQUIRE(Eventually([&] { return Text(panel, 40).find("run bash-run") != std::string::npos; }));
    REQUIRE(tree->tree()->SelectId("bash-run"));
    REQUIRE(panel->OnEvent(Key("ctrl+x")));
    REQUIRE(panel->OnEvent(Key("ctrl+alt+x")));
    REQUIRE(panel->OnEvent(Key("ctrl+alt+x")));
    for (const auto& entry : host.Log()) CHECK(entry.find("bash-run") == std::string::npos);
    CHECK(Text(panel, 60).find("its own client stops a run") != std::string::npos);
}

TEST_CASE("unit tree: opens on its own at a unit's second session, once per tab, unfocused",
          "[unit_tree]") {
    FakeHost host;
    host.SetUnit("session", "root", {Member("root", "", "idle", 0)});
    sv::UnitTreeAutoOpen observer(&host);
    plugins::TabInfo t1{"t1", "root", "", "", "", ""};
    plugins::TabInfo t2{"t2", "elsewhere", "", "", "", ""};

    observer.OnUnitMembers(t1, 1);
    CHECK(host.Log().empty());
    observer.OnUnitMembers(t1, 2);
    CHECK(host.Log() == std::vector<std::string>{"visible unit.tree"});   // never takes the keyboard
    observer.OnUnitMembers(t1, 3);
    CHECK(host.Log().size() == 1);   // closed by the user since: stays closed

    // A tab that grew in the background: when the focus reaches it.
    observer.OnUnitMembers(t2, 2);
    CHECK(host.Log().size() == 1);
    host.Focus("t2");
    observer.OnFocusChanged(t2);
    CHECK(host.Log().size() == 2);
    observer.OnFocusChanged(t1);
    observer.OnFocusChanged(t2);
    CHECK(host.Log().size() == 2);

    // A tab that grows and shrinks back before it is looked at: nothing.
    plugins::TabInfo t3{"t3", "third", "", "", "", ""};
    observer.OnUnitMembers(t3, 2);
    observer.OnUnitMembers(t3, 1);
    observer.OnFocusChanged(t3);
    CHECK(host.Log().size() == 2);
    // A closed tab is forgotten: its id, reused, opens it again.
    host.Focus("t1");
    observer.OnTabClosed(t1);
    observer.OnUnitMembers(t1, 2);
    CHECK(host.Log().size() == 3);
}

TEST_CASE("unit tree: closes when the tab it opened for goes and the focus lands on no unit",
          "[unit_tree]") {
    // /detach-session on the unit: its tab goes, a sessionless one takes the
    // focus, and the tree stayed open over it saying only that it has none.
    FakeHost host;
    host.SetUnit("session", "root", {Member("root", "", "idle", 0)});
    sv::UnitTreeAutoOpen observer(&host);
    plugins::TabInfo t1{"t1", "root", "", "", "", ""};
    plugins::TabInfo t2{"t2", "", "", "", "", ""};
    observer.OnFocusChanged(t1);
    observer.OnUnitMembers(t1, 2);
    REQUIRE(host.Log() == std::vector<std::string>{"visible unit.tree"});

    host.Focus("t2");   // t2: no members (FakeHost's second tab)
    observer.OnTabClosed(t1);
    CHECK(host.Log() == std::vector<std::string>{"visible unit.tree", "hidden unit.tree"});
    observer.OnFocusChanged(t2);
    CHECK(host.Log().size() == 2);

    // A tab it never opened for closes nothing: the user may have opened the
    // tree there.
    observer.OnTabClosed(plugins::TabInfo{"t9", "x", "", "", "", ""});
    CHECK(host.Log().size() == 2);

    // The focus landing on a unit of members: the tree has rows there.
    {
        FakeHost other;
        other.SetUnit("session", "root", {Member("root", "", "idle", 0)});
        sv::UnitTreeAutoOpen keeps(&other);
        keeps.OnFocusChanged(t1);
        keeps.OnUnitMembers(t1, 2);
        other.SetMembers("t2", 3);
        other.Focus("t2");
        keeps.OnTabClosed(t1);
        CHECK(other.Log() == std::vector<std::string>{"visible unit.tree"});
    }
    // The tab it opened for closing after the focus left it: the tree is
    // the focused tab's by then.
    {
        FakeHost other;
        other.SetUnit("session", "root", {Member("root", "", "idle", 0)});
        sv::UnitTreeAutoOpen keeps(&other);
        keeps.OnFocusChanged(t1);
        keeps.OnUnitMembers(t1, 2);
        other.Focus("t2");
        keeps.OnFocusChanged(t2);
        keeps.OnTabClosed(t1);
        CHECK(other.Log() == std::vector<std::string>{"visible unit.tree"});
    }
}

TEST_CASE("unit tree: a sessionless tab's note fits the docked column whole", "[unit_tree]") {
    // "(this tab has no session yet)" was cut to "(this tab has no session
    // ye" in the side column.
    FakeHost host;
    host.SetUnit("", "", {});
    auto tree = std::make_shared<sv::UnitTree>(&host, &host, &host);
    sv::UnitTreeSeams seams{&host, &host, &minimal_test::CoreWidgetKit(), nullptr};
    sv::UnitTreeView view(tree, seams);
    view.OnTheme(TestTheme());
    const auto panel = view.component();
    REQUIRE(Eventually([&] { return Text(panel, 32).find("(no session") != std::string::npos; }));
    CHECK(Text(panel, 32).find("(no session yet)") != std::string::npos);
}

TEST_CASE("unit tree: 32 columns docked from 100 columns; below, drawn only while it has the keyboard",
          "[unit_tree]") {
    // What the side column gives the tree (T4's LayOutSide, at the tree's
    // width): opened on its own -- unfocused -- on a narrow terminal it waits
    // hidden instead of covering the conversation.
    using Mode = client::SideLayout::Mode;
    CHECK(client::kDefaultSidePanelColumns == 32);
    CHECK(client::LayOutSide(client::kSidePanelOverlayBelowColumns, 32, false).mode == Mode::kDocked);
    CHECK(client::LayOutSide(client::kSidePanelOverlayBelowColumns - 1, 32, false).mode ==
          Mode::kHidden);
    CHECK(client::LayOutSide(client::kSidePanelOverlayBelowColumns - 1, 32, true).mode ==
          Mode::kOverlay);
}

TEST_CASE("unit tree: a failed listing is a line, and the preset drop-down fills from the server",
          "[unit_tree]") {
    FakeHost host;
    SeedUnit(host);
    auto tree = std::make_shared<sv::UnitTree>(&host, &host, &host);
    tree->FollowFocus();
    REQUIRE(Eventually([&] {
        tree->FollowFocus();
        for (const auto& filter : tree->tree()->Filters()) {
            if (filter.id == sv::kPresetFilter) return filter.choices.size() == 3;
        }
        return false;
    }));
    for (const auto& filter : tree->finder()->Filters()) {
        if (filter.id != sv::kPresetFilter) continue;
        REQUIRE(filter.choices.size() == 3);
        CHECK(filter.choices[2].id == "build");
        CHECK(filter.choices[2].label == "Builder");
    }

    host.fail = true;
    auto source = SourceFor(host, sv::MemberSource::Mode::Tree);
    ListModel model(source, Inline(sv::TreeFilters(), 10));
    model.Pump();
    CHECK(Ids(model) == std::vector<std::string>{"root", "  <error boom>"});
}

TEST_CASE("unit tree: the live set overlays a row -- state, failure, a run, a missing name",
          "[unit_tree]") {
    auto stored = Summary("kid", "root", 10, v1::SESSION_LIVE_STATE_WAITING);
    stored.set_name("Stored name");
    stored.set_pending_prompt_kind("permission");
    auto item = sv::ItemOf(stored);
    CHECK(item.live == sv::MemberLive::kWaiting);
    CHECK(item.prompt_kind == "permission");

    auto live = Member("kid", "root", "running");
    live.title = "Live title";
    live.failed = true;
    live.run = true;
    sv::Overlay(item, live);
    CHECK(item.live == sv::MemberLive::kRunning);
    CHECK(item.prompt_kind.empty());   // no longer waiting on anything
    CHECK(item.outcome == sv::MemberOutcome::kFailed);
    CHECK(item.run);
    CHECK(item.title == "Stored name");   // the store's name wins

    // Unnamed in the store: the live title stands in; an all-control title
    // does not blank it.
    stored.set_name("");
    item = sv::ItemOf(stored);
    CHECK(item.title == "kid");
    live.title = "\x01\x02";
    sv::Overlay(item, live);
    CHECK(item.title == "kid");
    live.title = "Live title";
    sv::Overlay(item, live);
    CHECK(item.title == "Live title");

    // "unknown" says nothing about the state.
    item = sv::ItemOf(stored);
    sv::Overlay(item, Member("kid", "root", "unknown"));
    CHECK(item.live == sv::MemberLive::kWaiting);

    // A group's member is the group's work, not a run of another client.
    auto member = Summary("m", "launcher", 1, v1::SESSION_LIVE_STATE_RUNNING, "", 0);
    member.set_group_id("g");
    CHECK_FALSE(sv::ItemOf(member).run);
    member.set_group_id("");
    CHECK(sv::ItemOf(member).run);
}

TEST_CASE("unit tree: only the same unit's live set moving refetches", "[unit_tree]") {
    FakeHost host;
    SeedUnit(host);
    auto source = SourceFor(host, sv::MemberSource::Mode::Tree);
    const auto start = source->Generation();
    // The same set again, or one only another stream's attaching changes.
    source->SetScope(sv::FocusedScope(*host.Activity()));
    auto scope = sv::FocusedScope(*host.Activity());
    scope.members[1].attached = true;
    scope.shown = "runner";
    source->SetScope(scope);
    CHECK(source->Generation() == start);
    // Another unit: the list's scope switch fetches it; no bump.
    host.SetUnit("session", "other", {Member("other", "", "idle", 0)}, "other");
    source->SetScope(sv::FocusedScope(*host.Activity()));
    CHECK(source->Generation() == start);
    // A state, then a name.
    SeedUnit(host);
    source->SetScope(sv::FocusedScope(*host.Activity()));
    scope = sv::FocusedScope(*host.Activity());
    scope.members[1].state = "waiting";
    source->SetScope(scope);
    CHECK(source->Generation() == start + 1);
    scope.title = "renamed";
    source->SetScope(scope);
    CHECK(source->Generation() == start + 2);

    // Through the views' shared state: FollowFocus hands the live set on,
    // and the tree refetches what it shows.
    auto tree = std::make_shared<sv::UnitTree>(&host, &host, &host);
    tree->FollowFocus();
    REQUIRE(Eventually([&] {
        tree->FollowFocus();
        tree->tree()->Pump();
        return tree->tree()->Lines().size() > 3;
    }));
    host.TakeQueries();
    host.SetUnit("session", "root",
                 {Member("root", "", "idle", 0), Member("runner", "root", "done"),
                  Member("asker", "root", "waiting"), Member("grandkid", "runner", "done", 2)});
    tree->FollowFocus();
    tree->tree()->Pump();
    CHECK(Eventually([&] { return !host.TakeQueries().empty(); }));
}

TEST_CASE("unit tree: finished-but-open rows go by their outcome; no box ticked, no query",
          "[unit_tree]") {
    FakeHost host;
    auto ok = Summary("ok-open", "root", 30, v1::SESSION_LIVE_STATE_ENDED);
    auto bad = Summary("bad-open", "root", 20, v1::SESSION_LIVE_STATE_ENDED);
    bad.mutable_outcome()->set_failure("tests failed");
    auto bad_stored = Summary("bad-stored", "root", 10, v1::SESSION_LIVE_STATE_NOT_LIVE);
    bad_stored.mutable_outcome()->set_failure("crashed");
    host.store = {ok, bad, bad_stored, Summary("ok-stored", "root", 5, v1::SESSION_LIVE_STATE_NOT_LIVE),
                  Summary("busy", "root", 40, v1::SESSION_LIVE_STATE_RUNNING)};
    host.SetUnit("session", "root", {Member("root", "", "idle", 0)});
    auto source = SourceFor(host, sv::MemberSource::Mode::Finder);
    ListModel model(source, Inline(sv::FinderFilters(), 10));
    model.SetToggle(sv::kWaitingToggle, false);
    model.SetToggle(sv::kRunningToggle, false);
    model.SetToggle(sv::kDoneToggle, false);
    model.Pump();
    CHECK(Ids(model) == std::vector<std::string>{"bad-open", "bad-stored"});
    model.SetToggle(sv::kDoneToggle, true);
    model.SetToggle(sv::kFailedToggle, false);
    model.Pump();
    CHECK(Ids(model) == std::vector<std::string>{"ok-open", "ok-stored"});
    host.TakeQueries();
    model.SetToggle(sv::kDoneToggle, false);
    model.Pump();
    CHECK(model.Lines().empty());
    CHECK(model.Loaded());
    CHECK(host.TakeQueries().empty());
}

TEST_CASE("unit tree: a preset narrows the live query and the stored pages alike", "[unit_tree]") {
    FakeHost host;
    SeedUnit(host);
    auto builder = Summary("builder", "root", 55, v1::SESSION_LIVE_STATE_RUNNING);
    builder.set_agent_preset("build");
    auto old_builder = Summary("old-builder", "root", 95, v1::SESSION_LIVE_STATE_NOT_LIVE);
    old_builder.set_agent_preset("build");
    host.store.push_back(builder);
    host.store.push_back(old_builder);
    auto source = SourceFor(host, sv::MemberSource::Mode::Tree);
    ListModel model(source, Inline(sv::TreeFilters(), 10));
    model.SetChoices(sv::kPresetFilter, {{sv::kAnyPreset, "any"}, {"build", "Builder"}});
    model.SetChoice(sv::kPresetFilter, "build");
    model.Pump();
    CHECK(Ids(model) == std::vector<std::string>{"builder", "old-builder"});
    const auto queries = host.TakeQueries();
    REQUIRE(queries.size() >= 2);
    for (const auto& query : std::vector<plugins::ClientApi::SessionQuery>(queries.end() - 2,
                                                                           queries.end())) {
        CHECK(query.agent_presets == std::vector<std::string>{"build"});
        CHECK(query.root_session_id == "root");
    }
}

TEST_CASE("unit tree: a cursor that is not its own is an error, never the first page again",
          "[unit_tree]") {
    FakeHost host;
    SeedUnit(host);
    auto source = SourceFor(host, sv::MemberSource::Mode::Tree);
    client::ListPageRequest request;
    request.filter = client::DefaultFilterState(sv::TreeFilters());
    request.parent_id = "root";
    request.cursor = "garbage";
    request.limit = 5;
    std::string error;
    CHECK_FALSE(source->Fetch(request, error).has_value());
    CHECK_FALSE(error.empty());
}

TEST_CASE("unit tree: a root nothing is heard of and no stream holds reads as stored",
          "[unit_tree]") {
    FakeHost host;
    host.SetUnit("session", "root", {Member("root", "", "unknown", 0)});
    auto source = SourceFor(host, sv::MemberSource::Mode::Tree);
    ListModel model(source, Inline(sv::TreeFilters(), 10));
    model.Pump();
    REQUIRE_FALSE(model.Lines().empty());
    const auto* root = client::ListItem<sv::MemberItem>(model.Lines()[0].row);
    REQUIRE(root != nullptr);
    CHECK(root->root);
    CHECK(root->live == sv::MemberLive::kStored);

    // Attached, it is live (idle until its stream says more).
    auto attached = Member("root", "", "unknown", 0);
    attached.attached = true;
    host.SetUnit("session", "root", {attached});
    source->SetScope(sv::FocusedScope(*host.Activity()));
    client::ListPageRequest request;
    request.filter = client::DefaultFilterState(sv::TreeFilters());
    std::string error;
    const auto page = source->Fetch(request, error);
    REQUIRE(page.has_value());
    CHECK(client::ListItem<sv::MemberItem>(page->rows[0])->live == sv::MemberLive::kIdle);
}

namespace {

nlohmann::json Cost(double usd, bool known = true) {
    return nlohmann::json{{"total_cost", usd}, {"total_cost_known", known}};
}

std::string RowText(const sv::UnitTree& tree, const ListRow& row, bool compact, int width = 30) {
    auto screen = ftxui::Screen::Create(ftxui::Dimension::Fixed(width), ftxui::Dimension::Fixed(1));
    const auto theme = TestTheme();
    ftxui::Render(screen, tree.RenderRow(row, theme, compact));
    std::string text;
    for (int x = 0; x < screen.dimx(); ++x) {
        const auto& cell = screen.at(x, 0);
        text += cell.empty() ? " " : cell;
    }
    return text;
}

}  // namespace

TEST_CASE("unit tree: the side column keeps the title whole; the preset goes first",
          "[unit_tree]") {
    FakeHost host;
    SeedUnit(host);
    const sv::UnitTree tree(&host, &host, &host);
    sv::MemberItem item;
    item.session_id = "sib-1";
    item.title = "review the parser";   // 17 columns
    item.preset = "explore";
    item.live = sv::MemberLive::kIdle;
    item.cost = {0.12, false};
    ListRow row;
    row.id = item.session_id;
    row.item = std::make_shared<const sv::MemberItem>(item);
    // The default column (32) less its border and a level's indent: the
    // preset and the cost would leave the title a few columns.
    const std::string narrow = RowText(tree, row, /*compact=*/true, 28);
    CHECK(narrow.find("review the parser") != std::string::npos);
    CHECK(narrow.find("explore") == std::string::npos);
    CHECK(narrow.find("$0.12") != std::string::npos);
    // With room for it all, the preset is there too.
    const std::string wide = RowText(tree, row, true, 60);
    CHECK(wide.find("review the parser explore") != std::string::npos);
    CHECK(wide.find("$0.12") != std::string::npos);
    // Narrower than the title itself: the title shrinks, the cost stands.
    const std::string tight = RowText(tree, row, true, 16);
    CHECK(tight.find("$0.12") != std::string::npos);
    CHECK(tight.find("review") != std::string::npos);
}

TEST_CASE("unit tree: an unnamed root reads as its tab does", "[unit_tree]") {
    FakeHost host;
    host.SetUnit("session", "01ROOTSESSIONID", {Member("01ROOTSESSIONID", "", "idle", 0)},
                 "01ROOTSESSIONID", /*display_name=*/"");
    auto source = SourceFor(host, sv::MemberSource::Mode::Tree);
    ListModel model(source, Inline(sv::TreeFilters(), 10));
    model.Pump();
    REQUIRE_FALSE(model.Lines().empty());
    const auto* root = client::ListItem<sv::MemberItem>(model.Lines()[0].row);
    REQUIRE(root != nullptr);
    CHECK(root->root);
    CHECK(root->title == "new session");
    // As a flat listing's row too (a filter on, the finder): the same name.
    auto stored = Summary("01ROOTSESSIONID", "", 10, v1::SESSION_LIVE_STATE_IDLE, "", 0);
    stored.set_name("");
    CHECK(sv::ItemOf(stored).title == "new session");
    auto under = Summary("01CHILDSESSION", "01ROOTSESSIONID", 10, v1::SESSION_LIVE_STATE_IDLE);
    under.set_name("");
    CHECK(sv::ItemOf(under).title == "01CHILDSESSI");
    // A run group's member: depth 0, no launcher -- but one of its siblings,
    // named by its id, not the unit's root label.
    auto grouped = Summary("01GROUPMEMBER", "", 10, v1::SESSION_LIVE_STATE_IDLE, "", 0);
    grouped.set_name("");
    grouped.set_group_id("g");
    CHECK(sv::ItemOf(grouped).title == "01GROUPMEMBE");
}

TEST_CASE("unit tree cost: a totals_many reply is read defensively, the cell is compact",
          "[unit_tree][cost]") {
    const auto costs = sv::ParseCosts(nlohmann::json{
        {"totals",
         {{"a", Cost(0.123)},
          {"partial", Cost(1.5, false)},
          {"zero", Cost(0)},
          {"unknown", Cost(0, false)},
          {"bad", {{"total_cost", "lots"}}},
          {"not-an-object", 7}}}}.dump());
    REQUIRE(costs.size() == 2);
    CHECK(costs.at("a").usd == 0.123);
    CHECK_FALSE(costs.at("a").partial);
    CHECK(costs.at("partial").partial);
    CHECK(sv::ParseCosts("{broken").empty());
    CHECK(sv::ParseCosts("[]").empty());
    CHECK(sv::ParseCosts(R"({"totals": []})").empty());

    CHECK(sv::CostCell({0.123, false}) == "$0.12");
    CHECK(sv::CostCell({0.001, false}) == "<$0.01");
    CHECK(sv::CostCell({1.5, true}) == "$1.50+");
    CHECK(sv::CostCell({1234.4, false}) == "$1234");
    CHECK(sv::CostCell({0, false}).empty());     // nothing: no cell
    CHECK(sv::CostCell({-1, false}).empty());
    CHECK(sv::CostCell({std::numeric_limits<double>::infinity(), false}).empty());
    CHECK(sv::CostCell({std::numeric_limits<double>::quiet_NaN(), false}).empty());
    // The edges: a cent, and where the cents go.
    CHECK(sv::CostCell({sv::kCostCellCentFloor, false}) == "$0.01");
    CHECK(sv::CostCell({99.99, false}) == "$99.99");
    CHECK(sv::CostCell({sv::kCostCellWholeDollarsFrom, false}) == "$100");
}

TEST_CASE("unit tree cost: fetched once a page, shown per member, refreshed with the live set",
          "[unit_tree][cost]") {
    FakeHost host;
    SeedUnit(host);
    host.cost_tracker = true;
    host.costs["root"] = Cost(2.5);
    host.costs["runner"] = Cost(0.12);
    host.costs["asker"] = Cost(0);   // nothing spent yet: no cell
    auto tree = std::make_shared<sv::UnitTree>(&host, &host, &host);
    const auto settle = [&] {
        return Eventually([&] {
            tree->FollowFocus();
            tree->tree()->Pump();
            const auto& lines = tree->tree()->Lines();
            return lines.size() > 3 && std::none_of(lines.begin(), lines.end(), [](const auto& l) {
                       return l.kind == Kind::Loading;
                   });
        });
    };
    REQUIRE(settle());
    // One call per page fetched -- the root's, its runs', the open runner's
    // -- each naming that page's rows, never one per row.
    auto calls = host.TakePluginCalls();
    CHECK(calls.size() == 3);
    for (const auto& call : calls) CHECK(call.rfind("cost-tracker totals_many ", 0) == 0);
    CHECK(std::any_of(calls.begin(), calls.end(), [](const std::string& call) {
        return call.find("\"asker\"") != std::string::npos &&
               call.find("\"runner\"") != std::string::npos &&
               call.find("\"old-1\"") != std::string::npos;
    }));

    const auto row = [&](const std::string& id) -> ListRow {
        for (const auto& line : tree->tree()->Lines()) {
            if (line.kind == Kind::Row && line.row.id == id) return line.row;
        }
        FAIL("no row " << id);
        return {};
    };
    CHECK(client::ListItem<sv::MemberItem>(row("root"))->cost.usd == 2.5);
    CHECK(RowText(*tree, row("runner"), /*compact=*/true).find("$0.12") != std::string::npos);
    CHECK(RowText(*tree, row("root"), true).find("$2.50") != std::string::npos);
    CHECK(RowText(*tree, row("asker"), true).find('$') == std::string::npos);
    CHECK(RowText(*tree, row("old-1"), true).find('$') == std::string::npos);
    CHECK(RowText(*tree, row("runner"), /*compact=*/false, 80).find("· $0.12") !=
          std::string::npos);

    // The live set moving refetches the rows, and their costs with them.
    host.costs["runner"] = Cost(0.5);
    host.SetUnit("session", "root",
                 {Member("root", "", "idle", 0), Member("runner", "root", "waiting"),
                  Member("asker", "root", "running"), Member("grandkid", "runner", "running", 2)});
    REQUIRE(Eventually([&] {
        tree->FollowFocus();
        tree->tree()->Pump();
        const auto& lines = tree->tree()->Lines();
        return std::any_of(lines.begin(), lines.end(), [](const auto& l) {
            const auto* item = client::ListItem<sv::MemberItem>(l.row);
            return l.kind == Kind::Row && item != nullptr && item->session_id == "runner" &&
                   item->cost.usd == 0.5;
        });
    }));
    CHECK_FALSE(host.TakePluginCalls().empty());

    // Without the cost-tracker the column is empty, and the tree the same.
    FakeHost bare;
    SeedUnit(bare);
    auto source = SourceFor(bare, sv::MemberSource::Mode::Tree);
    ListModel model(source, Inline(sv::TreeFilters(), 10));
    model.Pump();
    CHECK(Has(Ids(model), "  runner"));
    for (const auto& line : model.Lines()) {
        const auto* item = client::ListItem<sv::MemberItem>(line.row);
        if (item != nullptr) CHECK(item->cost.usd == 0);
    }
}

TEST_CASE("unit tree cost: a page past one call's ids shows its costs whole or not at all",
          "[unit_tree][cost]") {
    FakeHost host;
    host.cost_tracker = true;
    std::vector<sv::MemberItem> items(sv::kTreeCostIdsPerCall + 1);
    std::vector<sv::MemberItem*> pointers;
    for (std::size_t i = 0; i < items.size(); ++i) {
        items[i].session_id = "s" + std::to_string(i);
        host.costs[items[i].session_id] = Cost(1.0);
        pointers.push_back(&items[i]);
    }
    // Two calls, both answered: every row has its cost.
    sv::FetchCosts(host, pointers);
    CHECK(host.TakePluginCalls().size() == 2);
    CHECK(items.front().cost.usd == 1.0);
    CHECK(items.back().cost.usd == 1.0);

    // The second call fails: none set, not the first call's half.
    for (auto& item : items) item.cost = {};
    host.cost_calls_left = 1;
    sv::FetchCosts(host, pointers);
    CHECK(host.TakePluginCalls().size() == 2);
    CHECK(std::all_of(items.begin(), items.end(),
                      [](const sv::MemberItem& item) { return item.cost.usd == 0; }));
}

TEST_CASE("unit tree: a next_cursor that does not move on ends the listing",
          "[unit_tree][regression]") {
    FakeHost host;
    SeedUnit(host);
    host.backward_cursor = true;
    auto source = SourceFor(host, sv::MemberSource::Mode::Tree);
    client::ListPageRequest request;
    request.filter = client::DefaultFilterState(sv::TreeFilters());
    request.parent_id = "root";
    request.cursor = "85:x";   // after old-1: old-2 and old-3 follow
    request.limit = 5;
    std::string error;
    const auto page = source->Fetch(request, error);
    REQUIRE(page.has_value());
    CHECK_FALSE(page->rows.empty());
    CHECK(page->next_cursor.empty());   // no "more" that would list the same rows again
}

TEST_CASE("unit tree: the root row's name is one row, whatever the server named it",
          "[unit_tree]") {
    FakeHost host;
    host.SetUnit("session", "root", {Member("root", "", "idle", 0)}, "root",
                 /*display_name=*/"the\nunit\x1b");
    auto source = SourceFor(host, sv::MemberSource::Mode::Tree);
    client::ListPageRequest request;
    request.filter = client::DefaultFilterState(sv::TreeFilters());
    std::string error;
    const auto page = source->Fetch(request, error);
    REQUIRE(page.has_value());
    REQUIRE_FALSE(page->rows.empty());
    CHECK(client::ListItem<sv::MemberItem>(page->rows[0])->title == "theunit");
}

TEST_CASE("unit tree: a stream attaching to a root nothing is heard of refetches it",
          "[unit_tree]") {
    FakeHost host;
    host.SetUnit("session", "root", {Member("root", "", "unknown", 0)});
    auto source = SourceFor(host, sv::MemberSource::Mode::Tree);
    const auto start = source->Generation();
    auto scope = sv::FocusedScope(*host.Activity());
    scope.members[0].attached = true;   // the stored row reads as live now
    source->SetScope(scope);
    CHECK(source->Generation() == start + 1);
}

TEST_CASE("unit tree: a failed preset listing is asked again on the next focus move",
          "[unit_tree]") {
    FakeHost host;
    SeedUnit(host);
    host.preset_failures = 1;
    auto tree = std::make_shared<sv::UnitTree>(&host, &host, &host);
    const auto preset_choices = [&] {
        for (const auto& filter : tree->tree()->Filters()) {
            if (filter.id == sv::kPresetFilter) return filter.choices.size();
        }
        return std::size_t{0};
    };
    CHECK(Eventually([&] {
        host.Focus("t1");   // the activity moves on
        tree->FollowFocus();
        return preset_choices() == 3;
    }));
}

TEST_CASE("unit tree panel: a terminate question does not survive a switch to another unit",
          "[unit_tree][regression]") {
    FakeHost host;
    SeedUnit(host);
    auto tree = std::make_shared<sv::UnitTree>(&host, &host, &host);
    sv::UnitTreeSeams seams{&host, &host, &minimal_test::CoreWidgetKit(), nullptr};
    const DefaultKeys keys;
    seams.keys = &keys;
    sv::UnitTreeView view(tree, seams);
    view.OnTheme(TestTheme());
    const auto panel = view.component();
    REQUIRE(Eventually([&] { return Text(panel, 30).find("asker") != std::string::npos; }));
    REQUIRE(tree->tree()->SelectId("asker"));
    REQUIRE(panel->OnEvent(Key("ctrl+alt+x")));   // asked
    REQUIRE(Text(panel, 60).find("again: end asker") != std::string::npos);
    // A tab-bar click: the host switches the tab; the panel sees no key.
    host.Focus("t2");
    (void)Text(panel, 60);
    host.Focus("t1");
    REQUIRE(Eventually([&] {
        (void)Text(panel, 60);
        return tree->tree()->SelectId("asker");
    }));
    REQUIRE(panel->OnEvent(Key("ctrl+alt+x")));   // asks again, ends nothing
    for (const auto& entry : host.Log()) CHECK(entry != "end asker");
    CHECK(Text(panel, 60).find("again: end asker") != std::string::npos);
}
