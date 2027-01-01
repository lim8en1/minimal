// e2e tier for AppState/SessionClient::Stream: a real rpc::Server + FakeLlmProvider
// behind a real unix-socket gRPC channel, driven through the actual SessionClient
// used by the TUI. AppState has no seam around SessionClient, so this cannot be a
// pure-logic test -- see tests/session_state_test.cpp for that tier.
//
// The fixture below is a trimmed duplicate of session_service_test.cpp's
// ServiceFixture: only what a client-side test needs (script a response, Start(),
// a dialable target) rather than the server-internal handles (stub/db) client
// tests have no reason to touch.

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cstdint>
#include <filesystem>
#include <fstream>
#include <future>
#include <iostream>
#include <memory>
#include <optional>
#include <set>
#include <stdexcept>
#include <string>
#include <functional>
#include <thread>

#include <unistd.h>

#include <catch2/catch_test_macros.hpp>

#include <ftxui/dom/elements.hpp>

#include "../plugins/server/commands-core/core_commands.hpp"
#include "deadline.hpp"
#include "child_links.hpp"
#include "fakes.hpp"
#include "minimal/rpc/session_wiring.hpp"
#include "minimal/client/keybinding_dispatch.hpp"
#include "minimal/client/sdk/key_event_parser.hpp"
#include "minimal/client/plugins/host_seams.hpp"
#include "minimal/client/connection_policy.hpp"
#include "minimal/client/rpc_policy.hpp"
#include "minimal/client/session_client.hpp"
#include "minimal/client/state.hpp"
#include "minimal/client/view/picker_controller.hpp"
#include "minimal/client/view/prompt_host.hpp"
#include "minimal/client/view/tab_activity.hpp"
#include "minimal/client/view/tab_ui.hpp"
#include "consent_prompts.hpp"
#include "minimal/testing/client/ftxui_harness.hpp"
#include "widget_kit_fixture.hpp"
#include "minimal/client/unit_policy.hpp"
#include "minimal/commands/command_registry.hpp"
#include "minimal/config/settings_config.hpp"
#include "minimal/rpc/server.hpp"
#include "minimal/rpc/session_service.hpp"
#include "minimal/session/history_policy.hpp"

using namespace minimal;
using namespace std::chrono_literals;
using minimal::client::AppState;
using minimal::client::SessionClient;
using minimal::client::SessionState;
using minimal::client::SessionStateKind;

namespace {

struct ClientFixture {
    ClientFixture() {
        // Unique per PROCESS: ctest runs every test case as its own invocation
        // of this binary, in parallel. A fixed shared arena turned the
        // destructor's remove_all into a race -- one fixture deleting
        // settings.json out from under a concurrently starting one, surfacing
        // as a flaky "settings.json not found" from OpenTab. The same session_id
        // collision would be worse, so the directory name is unique instead.
        dir = std::filesystem::temp_directory_path() /
              ("minimal_app_state_test_arena_" + std::to_string(::getpid()));
        std::error_code ec;
        std::filesystem::remove_all(dir, ec);
        std::filesystem::create_directories(dir / "agents");
        std::filesystem::create_directories(dir / "work");

        Write("providers.json",
              nlohmann::json{{"providers",
                              {{"main",
                                {{"backend", "fake"},
                                 {"url", "http://localhost/v1"},
                                 {"models", {{"test-model", nlohmann::json::object()},
                                             {"other-model", nlohmann::json::object()}}}}}}}}
                  .dump());
        Write("settings.json", nlohmann::json{{"default_agent_preset", "main"},
                                              {"default_model", "main/test-model"}}.dump());
        Write("agents/main.md", "---\nname: main\nmodel: main/test-model\nplugins:\n"
                                "  tools-bash: {enabled_tools: [bash]}\n---\nYou help.\n");

    }

    void Write(const std::filesystem::path& relative, const std::string& contents) const {
        const auto path = dir / relative;
        std::filesystem::create_directories(path.parent_path());
        std::ofstream(path) << contents;
    }

    // One scripted text response, replayed by every session's fake provider.
    void Script(const std::string& text) {
        providers.Register("fake", [text](const llm::ProviderConfig&) {
            auto provider = std::make_unique<testing::FakeLlmProvider>();
            provider->PushResponse(
                testing::TextResponse(text),
                {llm::StreamEvent{llm::MessageStartEvent{"m-1", "test-model"}},
                 llm::StreamEvent{llm::MessageStopEvent{}}});
            return provider;
        });
    }

    // Multi-turn scripts: the steps in order, on ONE provider every session
    // shares (the registry caches it per providers.json entry; see
    // ScriptTwo) -- two sessions' turns take the steps in the order their
    // requests reach it.
    void ScriptSteps(const std::vector<llm::ChatResponse>& steps) {
        providers.Register("fake", [steps](const llm::ProviderConfig&) {
            auto provider = std::make_unique<testing::FakeLlmProvider>();
            for (const auto& step : steps) {
                provider->PushResponse(step);
            }
            return provider;
        });
    }

    // Two text responses on ONE provider instance. The registry CACHES the
    // provider per providers.json entry (session_registry.cpp: "SHARED, not
    // per-session"), so a factory registered AFTER a session exists never
    // reaches it -- re-scripting between phases does nothing for a resumed
    // session. Consuming both responses from the shared instance is how a
    // resume test scripts its second phase.
    void ScriptTwo(const std::string& first, const std::string& second) {
        providers.Register("fake", [first, second](const llm::ProviderConfig&) {
            auto provider = std::make_unique<testing::FakeLlmProvider>();
            for (const auto* text : {&first, &second}) {
                provider->PushResponse(
                    testing::TextResponse(*text),
                    {llm::StreamEvent{llm::MessageStartEvent{"m-1", "test-model"}},
                     llm::StreamEvent{llm::MessageStopEvent{}}});
            }
            return provider;
        });
    }

    void Start() {
        presets = std::make_unique<agent::AgentPresetRegistry>(
            dir, config::LoadSettingsConfig(dir / "settings.json"));
        observers = std::make_unique<agent::SessionObserverRegistry>(common::DefaultLogger());
        db = std::make_unique<session::SessionDatabase>(dir / "sessions.db");
        if (with_core_commands) {
            for (auto& command : commands_core::MakeCoreCommands()) {
                commands.Register(std::move(command));
            }
            commands.Register(commands_core::MakeHelpCommand(commands));
        }
        const plugins::HostRegistries registries{.tools = &tools,
                                                 .providers = &providers,
                                                 .commands = &commands,
                                                 .observers = observers.get()};
        sessions = std::make_unique<agent::SessionRegistry>(
            *presets, rpc::FinishSessionWiring, registries, *db, agent::LoopConfig{}, common::DefaultLogger(), attach_guard);
        rpc::SessionServiceImpl::Options service_options;
        service_options.presets = presets.get();  // RunSessionlessCommand dispatches against these
        service = std::make_unique<rpc::SessionServiceImpl>(
            *sessions, *db, config::SettingsConfig{}, common::DefaultLogger(), registries, std::move(service_options));

        socket = dir / "test.sock";
        server = std::make_unique<rpc::Server>(*service, socket, shutdown_grace);
        REQUIRE(server->listening());

        client = std::make_shared<SessionClient>(rpc::SocketTarget(socket));
        REQUIRE(client->WaitForConnected(30s));
    }

    SessionClient::CreateOptions Options(const std::string& name = "") const {
        SessionClient::CreateOptions opts;
        opts.project_root = (dir / "work").string();
        opts.agent_preset = "main";
        opts.name = name;
        return opts;
    }

    ~ClientFixture() {
        client.reset();
        if (server) server->Shutdown();
        server.reset();
        if (sessions) sessions->TerminateAll();
        std::error_code ec;
        std::filesystem::remove_all(dir, ec);
    }

    std::filesystem::path dir, socket;
    tools::ToolRegistry tools;
    commands::CommandRegistry commands;
    llm::ProviderFactoryRegistry providers;
    std::unique_ptr<agent::AgentPresetRegistry> presets;
    std::unique_ptr<agent::SessionObserverRegistry> observers;
    std::unique_ptr<session::SessionDatabase> db;
    std::unique_ptr<agent::SessionRegistry> sessions;
    std::unique_ptr<rpc::SessionServiceImpl> service;
    std::unique_ptr<rpc::Server> server;
    std::shared_ptr<SessionClient> client;
    std::chrono::milliseconds attach_guard = std::chrono::seconds(10);
    // How long the server's shutdown waits for open calls: a test that stops
    // the server under a tab's stream passes something short.
    std::chrono::milliseconds shutdown_grace = rpc::kShutdownGrace;
    // False before Start(): the server as with commands-core disabled -- no
    // /agent, no /model, no /help.
    bool with_core_commands = true;
};

// A minimal panel view stub for the HandleGlobalKey test below: the tests
// need only spec() (placement=Panel) and a component that unconditionally
// consumes events, to prove the suggestions_open carve-out keeps it from
// ever being reached -- same shape as keybinding_dispatch_test.cpp's own
// PanelStubView, but with a REAL (event-consuming) component: that file
// never drives HandleGlobalKey itself, so its stub leaves component() null.
class ConsumingPanelStubView final : public client::plugins::View {
public:
    ConsumingPanelStubView(std::string id, bool consumes,
                           client::plugins::ViewPlacement placement)
        : spec_{std::move(id), "", placement, ""}, consumes_(consumes) {}
    const client::plugins::ViewSpec& spec() const override { return spec_; }
    ftxui::Component component() override {
        return ftxui::CatchEvent(ftxui::Renderer([] { return ftxui::text(""); }),
                                 [consumes = consumes_](const ftxui::Event&) { return consumes; });
    }

private:
    client::plugins::ViewSpec spec_;
    bool consumes_;
};

// `consumes`: the panel takes every key (true) or declines every key.
client::plugins::PluginViewEntry ConsumingPanel(
    const std::string& id, bool visible, bool focused, bool consumes = true,
    client::plugins::ViewPlacement placement = client::plugins::ViewPlacement::Panel) {
    static std::vector<std::unique_ptr<client::plugins::View>> store;
    store.push_back(std::make_unique<ConsumingPanelStubView>(id, consumes, placement));
    // HandleGlobalKey dispatches through PluginViewEntry::component directly
    // (not View::component()) -- bootstrap populates that field once at
    // startup, so the test must too, or the dispatch loop calls OnEvent on a
    // null Component.
    return client::plugins::PluginViewEntry{store.back().get(), store.back()->component(), visible,
                                            focused, id, {}};
}

// The tab's SESSION id ("" while the tab is sessionless -- OpenTab mints a
// tab only, the session appears with the first submitted message).
std::string SessionIdOf(AppState& app, const std::string& tab_id) {
    for (const auto& tab : app.GetAllTabs()) {
        if (tab.tab_id == tab_id) return tab.session_id;
    }
    return "";
}

// Polls a tab's snapshot until `pred` is true or the deadline trips. AppState is
// updated from a reader thread, so tests must wait rather than assert immediately.
// Keyed by TAB id: the tab handle is the only identity a sessionless tab has.
// Generous: each wait returns as soon as its predicate holds, so the bound only
// matters for a failure -- and 5s flaked under a loaded parallel ctest (a CI
// runner, -j16 locally), where an in-process turn round trip can take seconds.
constexpr auto kWaitTimeout = std::chrono::seconds(15);

template <typename Pred>
bool WaitFor(AppState& app, const std::string& tab_id, Pred pred,
             std::chrono::milliseconds timeout = kWaitTimeout) {
    const auto deadline = std::chrono::steady_clock::now() + timeout;
    while (std::chrono::steady_clock::now() < deadline) {
        for (const auto& tab : app.GetAllTabs()) {
            if (tab.tab_id == tab_id && pred(tab)) return true;
        }
        std::this_thread::sleep_for(5ms);
    }
    return false;
}

// Waits until the tab's session exists (the first SubmitChatTurn's
// ConnectSlot round trip resolved).
bool WaitForSession(AppState& app, const std::string& tab_id,
                    std::chrono::milliseconds timeout = kWaitTimeout) {
    return WaitFor(app, tab_id, [](const AppState::TabSnapshot& t) { return t.has_session; },
                   timeout);
}

}  // namespace

namespace {

// A server with two presets and no default agent: a sessionless tab's first
// message waits on a choice.
struct PickerFixture {
    PickerFixture() {
        fixture.Write("settings.json", nlohmann::json{{"default_model", "main/test-model"}}.dump());
        fixture.Write("agents/other.md",
                      "---\nname: other\nmodel: main/test-model\nplugins:\n"
                      "  tools-bash: {enabled_tools: [bash]}\n---\nYou help.\n");
        fixture.Script("hi");
        fixture.Start();
        app = std::make_unique<AppState>(fixture.client);
    }
    std::string Tab() {
        auto opts = fixture.Options("t");
        opts.agent_preset.clear();
        return app->OpenTab(opts);
    }
    ClientFixture fixture;
    std::unique_ptr<AppState> app;
};

}  // namespace

TEST_CASE("a first message's choice lands on its own tab, wherever focus went",
          "[app_state][picker]") {
    PickerFixture f;
    const auto waiting = f.Tab();
    const auto other = f.Tab();
    std::vector<std::string> opened;
    client::PickerController picker({*f.fixture.client, *f.app, [&] { return other; },
                                     [&](const std::string& role) {
                                         opened.push_back(role);
                                         return true;
                                     }});
    bool sent = false;
    bool cancelled = false;
    picker.EnsureSelectionThen(waiting, [&] { sent = true; }, [&] { cancelled = true; });
    REQUIRE(testing::WaitForDeadline(30s, [&] {
        picker.Poll();
        return !opened.empty() || sent || cancelled;
    }));
    REQUIRE(opened == std::vector<std::string>{"agents"});
    picker.ChooseAgent("other");
    CHECK(f.app->SelectionFor(waiting).agent == "other");
    CHECK(f.app->SelectionFor(other).agent.empty());
}

TEST_CASE("a first message for a tab already closed is cancelled, not sent",
          "[app_state][picker]") {
    // Every other path cancelled it; this one sent into a tab that was gone.
    PickerFixture f;
    const auto tab = f.Tab();
    f.app->CloseTab(tab);
    client::PickerController picker({*f.fixture.client, *f.app, [] { return std::string(); },
                                     [](const std::string&) { return true; }});
    bool sent = false;
    bool cancelled = false;
    picker.EnsureSelectionThen(tab, [&] { sent = true; }, [&] { cancelled = true; });
    CHECK(cancelled);
    CHECK_FALSE(sent);
}

TEST_CASE("a first message whose tab closed while the listings ran asks nothing",
          "[app_state][picker]") {
    PickerFixture f;
    const auto tab = f.Tab();
    std::vector<std::string> opened;
    client::PickerController picker({*f.fixture.client, *f.app, [] { return std::string(); },
                                     [&](const std::string& role) {
                                         opened.push_back(role);
                                         return true;
                                     }});
    bool sent = false;
    bool cancelled = false;
    picker.EnsureSelectionThen(tab, [&] { sent = true; }, [&] { cancelled = true; });
    f.app->CloseTab(tab);
    REQUIRE(testing::WaitForDeadline(30s, [&] {
        picker.Poll();
        return !opened.empty() || sent || cancelled;
    }));
    CHECK(cancelled);
    CHECK(opened.empty());
    CHECK_FALSE(sent);
}

namespace {

// A first message waiting on the "agents" view of `tab`, each send and
// cancel logged as "<what> <name>".
struct WaitingPicker {
    explicit WaitingPicker(PickerFixture& f)
        : picker({*f.fixture.client, *f.app, [this] { return focused; },
                  [this](const std::string& role) {
                      opened.push_back(role);
                      return true;
                  },
                  [this] { return modal; }}) {}
    void Ensure(const std::string& tab, const std::string& name) {
        picker.EnsureSelectionThen(
            tab, [this, name] { log.push_back("send " + name); },
            [this, name] { log.push_back("cancel " + name); });
    }
    bool PollUntil(const std::function<bool()>& done) {
        return testing::WaitForDeadline(30s, [&] {
            picker.Poll();
            return done();
        });
    }
    std::string focused;
    bool modal = false;   // a plugin modal is up (Dependencies::modal_up)
    std::vector<std::string> opened;
    std::vector<std::string> log;
    client::PickerController picker;
};

}  // namespace

TEST_CASE("a newer message needing no choice sends the one waiting on its tab first",
          "[app_state][picker]") {
    PickerFixture f;
    const auto tab = f.Tab();
    WaitingPicker w(f);
    w.focused = tab;
    w.Ensure(tab, "older");
    REQUIRE(w.PollUntil([&] { return !w.opened.empty(); }));
    REQUIRE(w.log.empty());
    // The choice is in effect now (as /agent stages it): the newer message
    // asks nothing, and the older one goes out first.
    f.app->StageAgentPreset(tab, "other");
    w.Ensure(tab, "newer");
    REQUIRE(w.PollUntil([&] { return !w.log.empty(); }));
    CHECK(w.log == std::vector<std::string>{"send older", "send newer"});
    // Nothing of the older one is left armed: neither a choice nor the
    // view closing sends or cancels it again.
    w.picker.ChooseAgent("other");
    w.picker.WatchPendingView("");
    CHECK(w.log == std::vector<std::string>{"send older", "send newer"});
}

TEST_CASE("a newer message does not overtake one whose listings are still out",
          "[app_state][picker]") {
    PickerFixture f;
    const auto tab = f.Tab();
    WaitingPicker w(f);
    w.focused = tab;
    w.Ensure(tab, "older");   // asks the server; nothing polled yet
    // Chosen meanwhile: the newer message needs nothing asked, but waits
    // its turn behind the older one.
    f.app->StageAgentPreset(tab, "other");
    f.app->StageModel(tab, "main/test-model");
    w.Ensure(tab, "newer");
    CHECK(w.log.empty());
    REQUIRE(w.PollUntil([&] { return w.log.size() >= 2; }));
    CHECK(w.log == std::vector<std::string>{"send older", "send newer"});
    CHECK(w.opened.empty());
}

TEST_CASE("a newer message on another tab leaves a waiting first message waiting",
          "[app_state][picker]") {
    PickerFixture f;
    const auto waiting = f.Tab();
    const auto other = f.Tab();
    WaitingPicker w(f);
    w.focused = other;
    w.Ensure(waiting, "older");
    REQUIRE(w.PollUntil([&] { return !w.opened.empty(); }));
    f.app->StageAgentPreset(other, "other");
    w.Ensure(other, "newer");
    REQUIRE(w.PollUntil([&] { return !w.log.empty(); }));
    CHECK(w.log == std::vector<std::string>{"send newer"});
    // Still waiting on its own view: its choice sends it.
    w.picker.ChooseAgent("other");
    CHECK(w.log == std::vector<std::string>{"send newer", "send older"});
}

TEST_CASE("a tab closed under a waiting first message cancels it with the newer one",
          "[app_state][picker]") {
    PickerFixture f;
    const auto tab = f.Tab();
    WaitingPicker w(f);
    w.Ensure(tab, "older");
    REQUIRE(w.PollUntil([&] { return !w.opened.empty(); }));
    w.Ensure(tab, "newer");   // asks the server again
    f.app->CloseTab(tab);
    REQUIRE(w.PollUntil([&] { return w.log.size() >= 2; }));
    CHECK(w.log == std::vector<std::string>{"cancel older", "cancel newer"});
    w.picker.WatchPendingView("");
    CHECK(w.log.size() == 2);
}

TEST_CASE("a tab's close settles a first message waiting on a choice there",
          "[app_state][picker][quit]") {
    // Its listings answered (no default: the "agents" view is open for it)
    // before the close was: a detach sends it with the choice in effect, a
    // terminate drops it -- neither leaves it armed for the view.
    for (const bool send : {true, false}) {
        PickerFixture f;
        const auto tab = f.Tab();
        WaitingPicker w(f);
        w.focused = tab;
        w.Ensure(tab, "older");
        REQUIRE(w.PollUntil([&] { return !w.opened.empty(); }));
        w.picker.SettleChecksAtClose({tab}, send);
        CHECK(w.log == (send ? std::vector<std::string>{"send older"}
                             : std::vector<std::string>{}));
        w.picker.ChooseAgent("other");
        w.picker.WatchPendingView("");
        CHECK(w.log.size() == (send ? 1U : 0U));
    }
}

namespace {

// First messages on two tabs, both waiting on a choice: their listings have
// answered, and the "agents" view is open for the older one.
struct TwoWaiting {
    explicit TwoWaiting(PickerFixture& fixture) : f(fixture), a(f.Tab()), b(f.Tab()), w(f) {
        w.focused = b;
        f.app->SetFocusedTab(b);
        w.Ensure(a, "a");
        w.Ensure(b, "b");
        REQUIRE(w.PollUntil([&] { return !w.opened.empty() && !f.app->RpcQueueBusy(); }));
        w.picker.Poll();   // the later answer, queued as the job ended
    }
    bool Busy(const std::string& tab) {
        for (const auto& snapshot : f.app->GetAllTabs()) {
            if (snapshot.tab_id == tab) return snapshot.unit_busy;
        }
        return false;
    }
    PickerFixture& f;
    std::string a;
    std::string b;
    WaitingPicker w;
};

}  // namespace

TEST_CASE("first messages on two tabs waiting on a choice are asked in turn",
          "[app_state][picker]") {
    // There was one wait: the second tab's answer cancelled the first tab's
    // message, and the user's text was lost.
    PickerFixture f;
    TwoWaiting two(f);
    auto& w = two.w;
    CHECK(w.log.empty());
    CHECK(w.opened == std::vector<std::string>{"agents"});
    // The view opens on the tab it asks for.
    CHECK(f.app->FocusedTabId() == two.a);
    w.picker.WatchPendingView("agents");
    w.picker.ChooseAgent("other");
    CHECK(w.log == std::vector<std::string>{"send a"});
    // The next is asked once the answered view has closed, not before: its
    // close is still queued and would take the new view with it.
    CHECK(w.opened.size() == 1);
    w.picker.WatchPendingView("");
    CHECK(w.opened == std::vector<std::string>{"agents", "agents"});
    CHECK(f.app->FocusedTabId() == two.b);
    w.picker.ChooseAgent("other");
    CHECK(w.log == std::vector<std::string>{"send a", "send b"});
    CHECK(f.app->SelectionFor(two.a).agent == "other");
    CHECK(f.app->SelectionFor(two.b).agent == "other");
    CHECK_FALSE(f.app->HasQueuedWork());   // each went, and was counted out
}

TEST_CASE("a view closed without a choice cancels only the message it asked for",
          "[app_state][picker]") {
    PickerFixture f;
    TwoWaiting two(f);
    auto& w = two.w;
    w.picker.WatchPendingView("");   // Escape on the first tab's view
    CHECK(w.log == std::vector<std::string>{"cancel a"});
    CHECK(w.opened == std::vector<std::string>{"agents", "agents"});
    CHECK(f.app->FocusedTabId() == two.b);
    w.picker.ChooseAgent("other");
    CHECK(w.log == std::vector<std::string>{"cancel a", "send b"});
    CHECK(f.app->SelectionFor(two.a).agent.empty());
    CHECK_FALSE(f.app->HasQueuedWork());
}

TEST_CASE("a message waiting on a choice is work quit and close ask about, asked or queued",
          "[app_state][picker][quit]") {
    PickerFixture f;
    TwoWaiting two(f);
    CHECK(f.app->HasQueuedWork());
    CHECK(two.Busy(two.a));
    CHECK(two.Busy(two.b));
    // Quit's detach sends both, oldest first, with the choice in effect.
    two.w.picker.SettleChecksAtClose({two.a, two.b}, /*send=*/true);
    CHECK(two.w.log == std::vector<std::string>{"send a", "send b"});
    CHECK_FALSE(f.app->HasQueuedWork());
    two.w.picker.ChooseAgent("other");
    two.w.picker.WatchPendingView("");
    CHECK(two.w.log.size() == 2);
    CHECK(two.w.opened.size() == 1);
}

TEST_CASE("a waiting first message is not asked over a modal the user opened",
          "[app_state][picker]") {
    PickerFixture f;
    const auto tab = f.Tab();
    WaitingPicker w(f);
    w.focused = tab;
    w.modal = true;   // /help, say: a plugin modal with no role
    w.Ensure(tab, "first");
    REQUIRE(w.PollUntil([&] { return !f.app->RpcQueueBusy(); }));
    w.picker.Poll();
    w.picker.WatchPendingView("");
    CHECK(w.opened.empty());
    CHECK(w.log.empty());
    // Closed: asked now.
    w.modal = false;
    w.picker.WatchPendingView("");
    CHECK(w.opened == std::vector<std::string>{"agents"});
    w.picker.ChooseAgent("other");
    CHECK(w.log == std::vector<std::string>{"send first"});
}

TEST_CASE("a closing tab settles only its own waits", "[app_state][picker][quit]") {
    SECTION("the tab asked for, dropped: the next tab is asked in its view") {
        PickerFixture f;
        TwoWaiting two(f);
        two.w.modal = true;   // the settled wait's view, still up
        two.w.picker.SettleChecksAtClose({two.a}, /*send=*/false);
        CHECK(two.w.log.empty());
        CHECK_FALSE(two.Busy(two.a));
        CHECK(two.Busy(two.b));
        // Not left behind a view no one waits on: the next one's replaces it.
        CHECK(two.w.opened.size() == 2);
        CHECK(f.app->FocusedTabId() == two.b);
        two.w.picker.WatchPendingView("agents");
        two.w.picker.ChooseAgent("other");
        CHECK(two.w.log == std::vector<std::string>{"send b"});
        CHECK(f.app->SelectionFor(two.b).agent == "other");
    }
    SECTION("the queued tab, detached: the open view still asks for the first") {
        PickerFixture f;
        TwoWaiting two(f);
        two.w.picker.SettleChecksAtClose({two.b}, /*send=*/true);
        CHECK(two.w.log == std::vector<std::string>{"send b"});
        two.w.picker.WatchPendingView("agents");
        two.w.picker.ChooseAgent("other");
        CHECK(two.w.log == std::vector<std::string>{"send b", "send a"});
        CHECK(f.app->SelectionFor(two.a).agent == "other");
    }
    SECTION("the queued tab gone without a settle: cancelled when its turn comes") {
        PickerFixture f;
        TwoWaiting two(f);
        f.app->CloseTab(two.b);
        two.w.picker.ChooseAgent("other");
        two.w.picker.WatchPendingView("");
        CHECK(two.w.log == std::vector<std::string>{"send a", "cancel b"});
        CHECK(two.w.opened.size() == 1);
    }
}

TEST_CASE("the default agent: a tab follows default_agent_preset as it is at the create",
          "[app_state][picker]") {
    // There was no "default" for an agent: a remembered pick could only be
    // replaced by another preset's name, so a tab never followed the
    // default again, nor a default changed from /config.
    ClientFixture fixture;
    fixture.Write("agents/other.md",
                  "---\nname: other\nmodel: main/test-model\nplugins:\n"
                  "  tools-bash: {enabled_tools: [bash]}\n---\nOther.\n");
    fixture.Write("agents/third.md",
                  "---\nname: third\nmodel: main/test-model\nplugins:\n"
                  "  tools-bash: {enabled_tools: [bash]}\n---\nThird.\n");
    fixture.Script("hi");
    fixture.Start();
    AppState app(fixture.client);
    std::vector<std::optional<std::string>> remembered;
    app.SetSelectionHooks({[&](const std::optional<std::string>& agent,
                               const std::optional<std::string>&) { remembered.push_back(agent); },
                           {}});
    // The project's remembered pick.
    auto options = fixture.Options("follows");
    options.agent_preset = "other";
    options.remembered_selection = true;
    const auto tab = app.OpenTab(options);
    REQUIRE_FALSE(tab.empty());

    // The agents view's default row: the default's name as the view saw it.
    client::PickerController picker({*fixture.client, app, [&] { return tab; },
                                     [](const std::string&) { return true; }});
    picker.ChooseDefaultAgent("main");
    // Remembered as "the default", not as today's default's name.
    REQUIRE(remembered.size() == 1);
    CHECK(remembered[0] == std::optional<std::string>(""));
    const auto selection = app.SelectionFor(tab);
    CHECK(selection.agent_default);
    CHECK(selection.agent == "main");

    // The default changes from /config before the first message: the
    // session starts on the new one.
    fixture.presets->SetDefaults("third", "main/test-model");
    app.SubmitChatTurn(tab, "hello");
    REQUIRE(WaitForSession(app, tab));
    const auto rows = fixture.db->ListSessions(session::ListSessionsFilter{});
    REQUIRE(rows.size() == 1);
    CHECK(rows[0].agent_preset == "third");
    // The tab now names the default it was born on: its next turn does not
    // switch the session to the one the view had listed.
    CHECK(app.SelectionFor(tab).agent == "third");
    app.StopRpcQueue();
}

TEST_CASE("a default picked in the view a first message waits on sends it",
          "[app_state][picker]") {
    // A pick of the default row (the server had named one since the
    // listings ran) reopened the view: only Escape, which cancels the
    // message, got out of it.
    ClientFixture fixture;
    fixture.Write("settings.json", nlohmann::json{{"default_agent_preset", "main"}}.dump());
    fixture.Script("hi");
    fixture.Start();
    AppState app(fixture.client);
    const auto tab = app.OpenTab(fixture.Options("no-default-model"));
    std::vector<std::string> opened;
    std::vector<std::string> log;
    client::PickerController picker({*fixture.client, app, [&] { return tab; },
                                     [&](const std::string& role) {
                                         opened.push_back(role);
                                         return true;
                                     }});
    picker.EnsureSelectionThen(
        tab, [&] { log.push_back("send"); }, [&] { log.push_back("cancel"); });
    REQUIRE(testing::WaitForDeadline(30s, [&] {
        picker.Poll();
        return !opened.empty() || !log.empty();
    }));
    REQUIRE(opened == std::vector<std::string>{"models"});
    picker.ChooseDefaultModel("main/test-model");
    CHECK(log == std::vector<std::string>{"send"});
    CHECK(opened.size() == 1);
    app.StopRpcQueue();
}

TEST_CASE("/agent default recovers a resume refused for a deleted preset",
          "[app_state][resume][picker]") {
    // Typed, the default has no name the client knows, and a resume naming
    // no preset keeps the stored one it was refused for.
    ClientFixture fixture;
    fixture.Script("back again");
    fixture.Start();
    const auto row = fixture.db->CreateSession("orphaned", (fixture.dir / "work").string(), "deleted");
    AppState app(fixture.client);
    const auto tab = app.ResumeTab(row.session_id);
    REQUIRE_FALSE(tab.empty());
    REQUIRE(testing::WaitForDeadline(30s, [&] {
        const auto snapshot = app.GetDetails(tab);
        return snapshot.latest_notice.has_value() && snapshot.latest_notice->is_error;
    }));
    app.StageAgentPreset(tab, "", /*is_default=*/true);
    app.SubmitChatTurn(tab, "hello again");
    REQUIRE(WaitForSession(app, tab));
    CHECK(SessionIdOf(app, tab) == row.session_id);
    const auto stored = fixture.client->GetSession(row.session_id);
    REQUIRE(stored.status.ok());
    CHECK(stored.summary.agent_preset() == "main");
    app.StopRpcQueue();
}

TEST_CASE("the default model keeps a remembered agent remembered",
          "[app_state][picker]") {
    // Back to the default model cleared the create's "remembered" mark, so a
    // remembered agent deleted since failed the create instead of being
    // dropped with a notice.
    ClientFixture fixture;
    fixture.Script("hi");
    fixture.Start();
    AppState app(fixture.client);
    auto options = fixture.Options("remembered");
    options.agent_preset = "deleted-since";
    options.remembered_selection = true;
    const auto tab = app.OpenTab(options);
    REQUIRE(app.StageModel(tab, "", /*is_default=*/true));
    app.SubmitChatTurn(tab, "hello");
    REQUIRE(WaitForSession(app, tab));
    const auto rows = fixture.db->ListSessions(session::ListSessionsFilter{});
    REQUIRE(rows.size() == 1);
    CHECK(rows[0].agent_preset == "main");
    app.StopRpcQueue();
}

TEST_CASE("/agent default on a sessionless tab drops a remembered pick for the default",
          "[app_state][picker]") {
    ClientFixture fixture;
    fixture.Write("agents/other.md",
                  "---\nname: other\nmodel: main/test-model\nplugins:\n"
                  "  tools-bash: {enabled_tools: [bash]}\n---\nOther.\n");
    fixture.Script("hi");
    fixture.Start();
    AppState app(fixture.client);
    auto options = fixture.Options("typed");
    options.agent_preset = "other";
    options.remembered_selection = true;
    const auto tab = app.OpenTab(options);
    REQUIRE(app.StageAgentPreset(tab, "", /*is_default=*/true));
    // No name known: the selection is "the default", not the remembered one.
    const auto selection = app.SelectionFor(tab);
    CHECK(selection.agent_default);
    CHECK(selection.agent.empty());
    app.SubmitChatTurn(tab, "hello");
    REQUIRE(WaitForSession(app, tab));
    const auto rows = fixture.db->ListSessions(session::ListSessionsFilter{});
    REQUIRE(rows.size() == 1);
    CHECK(rows[0].agent_preset == "main");
    app.StopRpcQueue();
}

TEST_CASE("OpenTab opens a sessionless tab; the session appears on the first send",
          "[app_state]") {
    // THE 0-MESSAGE-ROW FIX: OpenTab mints a TAB (a client-side container) and
    // no session -- nothing is created server-side until a message is
    // submitted, so an abandoned tab leaves no row behind.
    ClientFixture fixture;
    fixture.Script("hi");
    fixture.Start();

    AppState app(fixture.client);
    const auto tab = app.OpenTab(fixture.Options("first"));
    REQUIRE_FALSE(tab.empty());
    REQUIRE(app.HasTab(tab));

    auto tabs = app.GetAllTabs();
    REQUIRE(tabs.size() == 1);
    CHECK(tabs[0].tab_id == tab);
    CHECK(tabs[0].session_id.empty());
    CHECK_FALSE(tabs[0].has_session);
    CHECK(tabs[0].is_focused);

    // The send is what creates the session.
    app.SubmitChatTurn(tab, "hi");
    REQUIRE(WaitForSession(app, tab));
    REQUIRE_FALSE(SessionIdOf(app, tab).empty());
    tabs = app.GetAllTabs();
    CHECK(tabs[0].has_session);
}

TEST_CASE("RequestSuggestPathsForRoot answers through the real RPC for a "
          "sessionless tab's project root",
          "[app_state][mention]") {
    // The sessionless-tab scope of '@' autocomplete: the query carries the
    // project root directly (no session row exists yet), and the answer is
    // relative to that root -- the same wire contract the session scope has.
    ClientFixture fixture;
    fixture.Script("hi");
    fixture.Start();

    { std::ofstream out(fixture.dir / "work" / "README.md"); out << "y"; }
    std::filesystem::create_directories(fixture.dir / "work" / "src");

    AppState app(fixture.client);   // no tab even needed: the RPC is tab-independent

    std::promise<std::vector<std::string>> done;
    auto answered = done.get_future();
    app.RequestSuggestPathsForRoot((fixture.dir / "work").string(), "", 50,
                                   [&done](std::vector<std::string> paths) {
                                       done.set_value(std::move(paths));
                                   });
    using namespace std::chrono_literals;
    REQUIRE(answered.wait_for(5s) == std::future_status::ready);
    const auto paths = answered.get();
    REQUIRE(paths.size() == 2);
    CHECK(paths[0] == "README.md");
    CHECK(paths[1] == "src/");
}

TEST_CASE("HostFocusProvider::Detach makes Tabs()/FocusedSessionId() safe to call after",
          "[app_state][host_seams]") {
    // RunTui declares AppState's owner after the plugin registries (this
    // provider's owner), so locals unwind in the reverse order -- AppState
    // dies FIRST. A plugin poller thread still calling Tabs() during the
    // registries' own teardown used to dereference a freed AppState;
    // Detach() (called explicitly before AppState unwinds) is the fix. This
    // test can't reproduce the use-after-free directly (AppState here
    // outlives the provider, the opposite of RunTui's real ordering) -- it
    // asserts the CONTRACT Detach() provides: once it returns, the provider
    // answers its own "no focus knowledge" empty values instead of touching
    // app_ at all.
    ClientFixture fixture;
    fixture.Script("hi");
    fixture.Start();

    AppState app(fixture.client);
    const auto tab = app.OpenTab(fixture.Options("focus-me"));
    REQUIRE_FALSE(tab.empty());
    app.SetFocusedTab(tab);

    auto provider = minimal::client::plugins::MakeHostFocusProvider();
    provider->Attach(&app);
    CHECK(provider->FocusedSessionId().empty());   // sessionless tab: no session id yet
    REQUIRE(provider->Tabs().size() == 1);

    provider->Detach();
    CHECK(provider->FocusedSessionId().empty());
    CHECK(provider->Tabs().empty());
}

TEST_CASE("HostUi::RequestRedraw bumps the UI version while attached, not after Detach",
          "[app_state][host_seams]") {
    // A plugin whose data changed on its own thread asks for a frame: the
    // pump repaints only when UiVersion moves.
    ClientFixture fixture;
    fixture.Script("hi");
    fixture.Start();
    AppState app(fixture.client);

    auto provider = minimal::client::plugins::MakeHostFocusProvider();
    minimal::client::plugins::HostUi& ui = *provider;
    ui.RequestRedraw();   // not attached yet: a no-op, never a crash
    provider->Attach(&app);
    const auto before = app.UiVersion();
    ui.RequestRedraw();
    CHECK(app.UiVersion() > before);
    provider->Detach();
    const auto detached = app.UiVersion();
    ui.RequestRedraw();
    CHECK(app.UiVersion() == detached);
}

TEST_CASE("HostUi::RequestRedrawAfter saturates a huge delay rather than wrapping",
          "[app_state][host_seams]") {
    auto provider = minimal::client::plugins::MakeHostFocusProvider();
    minimal::client::plugins::HostUi& ui = *provider;
    // The sum overflowed (undefined behaviour); in practice it wrapped to a
    // due time in the past, and the "far future" redraw was due at once.
    ui.RequestRedrawAfter(std::chrono::milliseconds::max());
    CHECK_FALSE(provider->TakeRedrawDue());
    // An earlier request still wins over it.
    ui.RequestRedrawAfter(std::chrono::milliseconds(0));
    CHECK(provider->TakeRedrawDue());
}

TEST_CASE("HostUi view requests queue from any thread and drain in order",
          "[app_state][host_seams]") {
    // Plugins call these from their own threads; the UI thread applies them.
    auto provider = minimal::client::plugins::MakeHostFocusProvider();
    minimal::client::plugins::HostUi& ui = *provider;
    std::thread worker([&ui] {
        ui.ShowView("a");
        ui.SetPanelVisible("b", false);
    });
    worker.join();
    ui.CloseView("a");
    const auto requests = provider->TakeViewRequests();
    REQUIRE(requests.size() == 3);
    using Op = minimal::client::plugins::ViewRequest::Op;
    CHECK(requests[0].op == Op::kShow);
    CHECK(requests[0].view_id == "a");
    CHECK(requests[1].op == Op::kSetPanelVisible);
    CHECK_FALSE(requests[1].visible);
    CHECK(requests[2].op == Op::kClose);
    CHECK(provider->TakeViewRequests().empty());   // drained
}

TEST_CASE("HasQueuedWork sees a sessionless tab's queued action before "
          "ConnectSlot resolves it",
          "[app_state]") {
    // AnyWorkInFlight (keybinding_dispatch.hpp) reads SessionStateKind, which
    // stays Idle for a freshly queued sessionless tab until its create round
    // trip actually starts -- so quit's confirmation couldn't see this work
    // at all, and StopRpcQueue() DISCARDS the queue rather than draining it
    // (rpc_queue.hpp), silently dropping the message.
    ClientFixture fixture;
    fixture.Script("hi");
    fixture.Start();

    AppState app(fixture.client);
    const auto tab = app.OpenTab(fixture.Options("queued"));
    REQUIRE_FALSE(tab.empty());
    CHECK_FALSE(app.HasQueuedWork());   // nothing queued on a fresh, untouched tab

    // Park the RPC worker first: SubmitChatTurn schedules ConnectSlot onto
    // it before returning, and against an in-process server the whole create
    // round trip can finish (draining the queue) before the check below runs.
    std::promise<void> release;
    std::promise<void> parked;
    app.RunOnRpcQueue([&release, &parked] {
        parked.set_value();
        release.get_future().wait();
    });
    parked.get_future().wait();

    app.SubmitChatTurn(tab, "hello");
    CHECK(app.HasQueuedWork());

    release.set_value();
    REQUIRE(WaitForSession(app, tab));
    // Drained once the create resolved and its backlog went out: the drain
    // runs on the worker, so a job behind it sees it done.
    std::promise<void> drained;
    app.RunOnRpcQueue([&drained] { drained.set_value(); });
    drained.get_future().wait();
    CHECK_FALSE(app.HasQueuedWork());
}

TEST_CASE("HasQueuedWork and the tab's busy verdict see the backlog while it drains",
          "[app_state]") {
    // Once the connect resolves the stream is up, and the backlog moves off
    // the slot's queue to be sent. HasQueuedWork read only stream-less
    // slots: in that window the tab read idle with its first message not
    // yet sent -- quit and close asked nothing, and the message went with
    // the session.
    ClientFixture fixture;
    fixture.Script("hi");
    fixture.Start();

    AppState app(fixture.client);
    const auto tab = app.OpenTab(fixture.Options("draining"));
    REQUIRE_FALSE(tab.empty());

    // The backlog's first action holds the drain, the message behind it.
    std::promise<void> release;
    std::shared_future<void> released = release.get_future().share();
    std::promise<void> in_drain;
    app.OnTabEnsureSession(tab, [&in_drain, released](const std::string&) {
        in_drain.set_value();
        released.wait();
    });
    app.SubmitChatTurn(tab, "hello");
    in_drain.get_future().wait();

    CHECK(app.HasQueuedWork());
    auto tabs = app.GetAllTabs();
    REQUIRE(tabs.size() == 1);
    CHECK(tabs[0].has_session);
    CHECK(tabs[0].state == SessionStateKind::Idle);
    CHECK(tabs[0].unit_busy);
    CHECK(minimal::client::AnyWorkInFlight(tabs, {tab}));

    release.set_value();
    std::promise<void> drained;
    app.RunOnRpcQueue([&drained] { drained.set_value(); });
    drained.get_future().wait();
    CHECK_FALSE(app.HasQueuedWork());
}

TEST_CASE("a queued action that throws does not leave its slot draining", "[app_state]") {
    // The drain ran the backlog straight through: a throw ended it, the
    // actions behind were lost, and `draining` stayed set -- the fast path
    // closed for good, and the slot read as queued work for the rest of
    // the run.
    ClientFixture fixture;
    fixture.Script("hi");
    fixture.Start();

    AppState app(fixture.client);
    const auto tab = app.OpenTab(fixture.Options("throwing"));
    REQUIRE_FALSE(tab.empty());
    app.OnTabEnsureSession(tab, [](const std::string&) { throw std::runtime_error("boom"); });
    app.SubmitChatTurn(tab, "hello");
    std::promise<void> drained;
    app.RunOnRpcQueue([&drained] { drained.set_value(); });
    drained.get_future().wait();

    CHECK_FALSE(app.HasQueuedWork());
    // The message behind it went out: its turn runs to its end.
    CHECK(WaitFor(app, tab, [](const AppState::TabSnapshot& t) { return t.turns_ended >= 1; }));
}

TEST_CASE("quit's detach sends a sessionless tab's queued message before detaching",
          "[app_state][quit]") {
    // Quit's StopRpcQueue discarded the queued connect, and the message the
    // user typed went with it, though "detach" promises the work runs.
    ClientFixture fixture;
    fixture.Script("hi");
    fixture.Start();

    AppState app(fixture.client);
    const auto tab = app.OpenTab(fixture.Options("typed-before-quit"));
    REQUIRE_FALSE(tab.empty());
    // The queue a quit leaves: stopped, so the submit's connect is refused
    // and the message stays queued on the slot.
    app.StopRpcQueue();
    app.SubmitChatTurn(tab, "hello");
    REQUIRE(app.HasQueuedWork());
    // The detach answer closes the tab; its slot stays while it has a backlog.
    app.EndTabSessions({tab}, minimal::client::EndSessionMode::kDetach);
    app.CloseTab(tab);
    REQUIRE(app.HasQueuedWork());

    CHECK(app.SendBacklogsBeforeDetach().empty());
    CHECK_FALSE(app.HasQueuedWork());
    app.DetachAllTabs();

    // The server runs it with no client attached: the message and its reply.
    const auto rows = fixture.db->ListSessions(session::ListSessionsFilter{});
    REQUIRE(rows.size() == 1);
    const std::string sid = rows[0].session_id;
    CHECK(testing::WaitForDeadline(30s,
                                   [&] { return fixture.db->LoadMessages(sid).size() == 2; }));
}

TEST_CASE("quit's detach says when a queued message cannot be sent", "[app_state][quit]") {
    ClientFixture fixture;
    fixture.Script("hi");
    fixture.Start();

    AppState app(fixture.client);
    auto options = fixture.Options("refused-at-quit");
    options.agent_preset = "no-such-preset";
    const auto tab = app.OpenTab(options);
    REQUIRE_FALSE(tab.empty());
    app.StopRpcQueue();
    app.SubmitChatTurn(tab, "hello");

    const auto failures = app.SendBacklogsBeforeDetach();
    REQUIRE(failures.size() == 1);
    CHECK(failures[0].find("before quit was not sent: could not start a session") !=
          std::string::npos);
    CHECK_FALSE(app.HasQueuedWork());
    app.DetachAllTabs();
}

TEST_CASE("quit says when the connect it waited out failed and dropped a message",
          "[app_state][quit]") {
    // The connect StopRpcQueue joins can fail: it drops the backlog with a
    // notice no frame will show, so quit has to say it.
    ClientFixture fixture;
    fixture.Script("hi");
    fixture.Start();

    AppState app(fixture.client);
    auto options = fixture.Options("refused-while-quitting");
    options.agent_preset = "no-such-preset";
    const auto tab = app.OpenTab(options);
    REQUIRE_FALSE(tab.empty());
    app.BeginQuit();
    app.SubmitChatTurn(tab, "hello");   // its connect runs on the worker, and is refused
    app.StopRpcQueue();                  // joins it

    const auto failures = app.SendBacklogsBeforeDetach();
    REQUIRE(failures.size() == 1);
    CHECK(failures[0].find("before quit was not sent: could not start a session") !=
          std::string::npos);
    app.DetachAllTabs();
}

TEST_CASE("stop all drops a sessionless tab's queued message instead of sending it later",
          "[app_state][quit]") {
    // EndTabSessions skipped stream-less slots, and CloseTab keeps a slot
    // with a backlog: its connect -- or quit's detach -- then created the
    // session the user had just ended and ran the message.
    ClientFixture fixture;
    fixture.Script("hi");
    fixture.Start();

    AppState app(fixture.client);
    const auto tab = app.OpenTab(fixture.Options("stopped"));
    REQUIRE_FALSE(tab.empty());
    app.StopRpcQueue();
    app.SubmitChatTurn(tab, "hello");
    REQUIRE(app.HasQueuedWork());
    app.EndTabSessions({tab}, minimal::client::EndSessionMode::kTerminate);
    app.CloseTab(tab);
    CHECK_FALSE(app.HasQueuedWork());

    CHECK(app.SendBacklogsBeforeDetach().empty());
    app.DetachAllTabs();
    CHECK(fixture.db->ListSessions(session::ListSessionsFilter{}).empty());
}

namespace {

// A sessionless tab with no agent chosen: its first message waits on the
// picker's selection check. Nothing here polls the picker, so the check's
// answer never lands -- the message waits as it would on a slow server.
struct CheckingTab {
    explicit CheckingTab(ClientFixture& fixture)
        : app(fixture.client),
          picker({*fixture.client, app, [] { return std::string(); },
                  [](const std::string&) { return true; }}) {
        auto options = fixture.Options("checking");
        options.agent_preset.clear();
        tab = app.OpenTab(options);
        REQUIRE_FALSE(tab.empty());
        picker.EnsureSelectionThen(
            tab, [this] { app.SubmitChatTurn(tab, "hello"); }, [this] { cancelled = true; });
    }
    // The check's job holds the picker: joined before the picker goes.
    ~CheckingTab() { app.StopRpcQueue(); }
    bool Busy() {
        for (const auto& snapshot : app.GetAllTabs()) {
            if (snapshot.tab_id == tab) return snapshot.unit_busy;
        }
        return false;
    }
    AppState app;
    client::PickerController picker;
    std::string tab;
    bool cancelled = false;
};

}  // namespace

TEST_CASE("a first message waiting on its selection check is work quit and close ask about",
          "[app_state][quit][picker]") {
    // It was not: quitting (or closing its tab) while the check's listings
    // were out asked nothing, and the message was dropped.
    ClientFixture fixture;
    fixture.Script("hi");
    fixture.Start();
    CheckingTab checking(fixture);
    CHECK(checking.app.HasQueuedWork());
    CHECK(checking.Busy());
    CHECK(client::CloseAskFor(checking.app.GetAllTabs().front()) ==
          client::CloseAsk::kStopOrDetach);
    // Its answer settles it: the message is sent (the default serves it),
    // and nothing is counted for the check any more.
    REQUIRE(testing::WaitForDeadline(30s, [&] {
        checking.picker.Poll();
        return !checking.app.HasQueuedWork() &&
               !fixture.db->ListSessions(session::ListSessionsFilter{}).empty();
    }));
    CHECK_FALSE(checking.cancelled);
}

TEST_CASE("quit's detach sends a first message still waiting on its selection check",
          "[app_state][quit][picker]") {
    ClientFixture fixture;
    fixture.Script("hi");
    fixture.Start();
    CheckingTab checking(fixture);
    // The listings answered, unpolled: the answer waits on the loop thread.
    REQUIRE(testing::WaitForDeadline(30s, [&] { return !checking.app.RpcQueueBusy(); }));
    // The detach answer: the message goes on its slot with no agent chosen
    // (the server's default), the tab closes, and quit sends the backlog.
    checking.picker.SettleChecksAtClose({checking.tab}, /*send=*/true);
    checking.app.EndTabSessions({checking.tab}, minimal::client::EndSessionMode::kDetach);
    checking.app.CloseTab(checking.tab);
    checking.app.StopRpcQueue();
    CHECK(checking.app.SendBacklogsBeforeDetach().empty());
    CHECK_FALSE(checking.app.HasQueuedWork());
    checking.app.DetachAllTabs();
    // The check's answer, landing late, sends nothing more and cancels nothing.
    checking.picker.Poll();
    CHECK_FALSE(checking.cancelled);

    const auto rows = fixture.db->ListSessions(session::ListSessionsFilter{});
    REQUIRE(rows.size() == 1);
    const std::string sid = rows[0].session_id;
    CHECK(testing::WaitForDeadline(30s,
                                   [&] { return fixture.db->LoadMessages(sid).size() == 2; }));
}

TEST_CASE("close anyway drops a first message still waiting on its selection check",
          "[app_state][quit][picker]") {
    ClientFixture fixture;
    fixture.Script("hi");
    fixture.Start();
    CheckingTab checking(fixture);
    REQUIRE(testing::WaitForDeadline(30s, [&] { return !checking.app.RpcQueueBusy(); }));
    checking.picker.SettleChecksAtClose({checking.tab}, /*send=*/false);
    checking.app.EndTabSessions({checking.tab}, minimal::client::EndSessionMode::kTerminate);
    checking.app.CloseTab(checking.tab);
    CHECK_FALSE(checking.app.HasQueuedWork());
    checking.app.StopRpcQueue();
    CHECK(checking.app.SendBacklogsBeforeDetach().empty());
    checking.picker.Poll();
    CHECK_FALSE(checking.cancelled);
    checking.app.DetachAllTabs();
    CHECK(fixture.db->ListSessions(session::ListSessionsFilter{}).empty());
}

TEST_CASE("RpcQueueBusy reports the bulk lane too", "[app_state]") {
    // Shutdown's "waiting for a pending request" notice keys on this; a bulk
    // ListModels refresh blocks StopRpcQueue's join just like an interactive
    // job does.
    AppState app(nullptr);
    CHECK_FALSE(app.RpcQueueBusy());
    std::promise<void> release;
    std::promise<void> parked;
    app.RunOnRpcQueue(
        [&release, &parked] {
            parked.set_value();
            release.get_future().wait();
        },
        /*must_run=*/true, AppState::RpcLane::kBulk);
    parked.get_future().wait();
    CHECK(app.RpcQueueBusy());
    release.set_value();
    app.StopRpcQueue();
    CHECK_FALSE(app.RpcQueueBusy());
}

TEST_CASE("two tabs do not cross-talk", "[app_state]") {
    ClientFixture fixture;
    fixture.Script("scripted reply");
    fixture.Start();

    AppState app(fixture.client);
    const auto tab_a = app.OpenTab(fixture.Options("a"));
    const auto tab_b = app.OpenTab(fixture.Options("b"));
    REQUIRE_FALSE(tab_a.empty());
    REQUIRE_FALSE(tab_b.empty());

    app.SubmitChatTurn(tab_a, "hello from a");
    REQUIRE(WaitForSession(app, tab_a));
    REQUIRE(WaitFor(app, tab_a, [](const AppState::TabSnapshot& t) {
        return t.state == SessionStateKind::Idle || t.state == SessionStateKind::Thinking ||
               t.state == SessionStateKind::Working;
    }));
    // Give the turn a moment to actually land before checking B was untouched --
    // WaitFor above only proves A started moving, not that the turn finished.
    std::this_thread::sleep_for(200ms);

    bool b_touched = false;
    for (const auto& tab : app.GetAllTabs()) {
        if (tab.tab_id == tab_b) b_touched = (tab.state != SessionStateKind::Idle);
    }
    CHECK_FALSE(b_touched);
}

TEST_CASE("AttachTab resumes a session created out-of-band", "[app_state]") {
    ClientFixture fixture;
    fixture.Script("hi");
    fixture.Start();

    const auto created = fixture.client->CreateSession(fixture.Options("resumed"));
    REQUIRE(created.status.ok());
    REQUIRE_FALSE(created.session_id.empty());

    AppState app(fixture.client);
    const auto tab = app.AttachTab(created.session_id);
    REQUIRE_FALSE(tab.empty());
    REQUIRE(app.HasTab(tab));
    CHECK(SessionIdOf(app, tab) == created.session_id);
}

TEST_CASE("an attach that lands after quit's teardown latched registers no tab",
          "[app_state][teardown]") {
    // OnSessionLaunched checked the teardown latch once, before AttachTab's
    // Attach RPC; a DetachAllTabs landing during that RPC snapshotted tabs_
    // without the child, and AttachTab then registered a stream no teardown
    // would ever detach. AttachTab re-checks the latch where it registers --
    // reached here directly, the way the slow path reaches it.
    ClientFixture fixture;
    fixture.Script("hi");
    fixture.Start();

    const auto created = fixture.client->CreateSession(fixture.Options("late child"));
    REQUIRE(created.status.ok());

    AppState app(fixture.client);
    app.DetachAllTabs();
    CHECK(app.AttachTab(created.session_id).empty());
    CHECK(app.GetAllTabs().empty());
    // The session was never attached by that stream, so it is still live
    // server-side.
    CHECK(fixture.sessions->Find(created.session_id) != nullptr);
}

TEST_CASE("AttachSessionGroup opens ONE tab for the unit, its members listed, not attached",
          "[app_state][list][unit]") {
    // The members are the server's unit listing (root_session_id), live and
    // ended alike, not a client-side scan of every stored session: a stored
    // subagent is a member, a live launched run (the other edge) is not. Only
    // the root is attached; the rest are attached when shown.
    ClientFixture fixture;
    fixture.attach_guard = std::chrono::minutes(5);  // the children are never attached
    fixture.Script("hi");
    fixture.Start();
    const auto root = fixture.client->CreateSession(fixture.Options("root"));
    REQUIRE(root.status.ok());
    const std::string work = (fixture.dir / "work").string();
    const auto make_live = [&](const session::SessionSummary& row,
                               const std::string& parent) {
        agent::SessionParams params;
        params.session_id = row.session_id;
        params.launched_by_session_id = parent;
        params.root_session_id = row.root_session_id.value_or("");
        params.depth = row.depth;
        params.agent_preset = "main";
        params.project_root = fixture.dir / "work";
        return fixture.sessions->Create(std::move(params));
    };
    const auto live_sub = fixture.db->CreateSession("", work, "main", std::nullopt,
                                                    minimal::testing::ChildOf(root.session_id));
    REQUIRE(make_live(live_sub, root.session_id) != nullptr);
    // A grandchild, live: the group reaches it through its live launcher.
    const auto live_grand = fixture.db->CreateSession(
        "", work, "main", std::nullopt, minimal::testing::ChildOf(live_sub.session_id));
    REQUIRE(make_live(live_grand, live_sub.session_id) != nullptr);
    const auto stored_sub = fixture.db->CreateSession(
        "", work, "main", std::nullopt, minimal::testing::ChildOf(root.session_id));
    session::SessionLinks launched;
    launched.launched_by_session_id = root.session_id;
    const auto run =
        fixture.db->CreateSession("run", work, "main", std::nullopt, launched);
    REQUIRE(make_live(run, root.session_id) != nullptr);

    AppState app(fixture.client);
    const auto tab = app.AttachSessionGroup(root.session_id, /*unit_root=*/"");
    REQUIRE_FALSE(tab.empty());
    const auto members_of = [](AppState& state, const std::string& tab_id) {
        std::vector<std::string> ids;
        for (const auto& snap : state.GetAllTabs()) {
            if (snap.tab_id != tab_id) continue;
            for (const auto& row : snap.members) ids.push_back(row.session_id);
        }
        return ids;
    };
    REQUIRE(app.GetAllTabs().size() == 1);
    // Tree order: the root first, each child above its own children (siblings
    // by creation, which a shared millisecond leaves open).
    const auto members = members_of(app, tab);
    REQUIRE(members.size() == 4);
    CHECK(members.front() == root.session_id);
    CHECK(std::set<std::string>(members.begin(), members.end()) ==
          std::set<std::string>{root.session_id, live_sub.session_id, live_grand.session_id,
                                stored_sub.session_id});
    const auto at = [&](const std::string& id) {
        return std::find(members.begin(), members.end(), id) - members.begin();
    };
    CHECK(at(live_grand.session_id) == at(live_sub.session_id) + 1);
    CHECK(app.AttachedSlotCount() == 1);
    CHECK(SessionIdOf(app, tab) == root.session_id);

    // A session under a live top opens in the top's tab, shown there -- the
    // same one listing of its unit.
    AppState under(fixture.client);
    const auto under_tab = under.AttachSessionGroup(live_sub.session_id, root.session_id);
    REQUIRE_FALSE(under_tab.empty());
    REQUIRE(under.GetAllTabs().size() == 1);
    CHECK(members_of(under, under_tab).size() == 4);
    CHECK(SessionIdOf(under, under_tab) == live_sub.session_id);
    CHECK(WaitFor(under, under_tab, [](const AppState::TabSnapshot& t) { return t.has_session; }));
    CHECK(under.AttachedSlotCount() == 2);   // the root and the shown member
}

TEST_CASE("AttachTab does not itself steal focus; callers must SetFocusedTab", "[app_state]") {
    // OnSessionLaunched relies on AttachTab NOT auto-focusing (it only steals
    // focus for BLOCKING subagents, via its own explicit SetFocusedTab), so
    // AttachTab's `if (focused_id_.empty())` guard is intentional -- but that
    // means a picker resume while a tab is already focused registers the new
    // tab invisibly unless ITS caller focuses it explicitly. Regression test
    // for that "resume does nothing" bug: with something already focused,
    // AttachTab alone must not move focus, and SetFocusedTab must.
    ClientFixture fixture;
    fixture.Script("hi");
    fixture.Start();

    AppState app(fixture.client);
    const auto first = app.OpenTab(fixture.Options("first"));
    REQUIRE_FALSE(first.empty());

    const auto created = fixture.client->CreateSession(fixture.Options("resumed"));
    REQUIRE(created.status.ok());

    const auto tab = app.AttachTab(created.session_id);
    REQUIRE_FALSE(tab.empty());
    REQUIRE(app.HasTab(tab));

    bool resumed_focused = false;
    for (const auto& t : app.GetAllTabs()) {
        if (t.tab_id == tab) resumed_focused = t.is_focused;
    }
    CHECK_FALSE(resumed_focused);   // AttachTab alone leaves the original tab focused

    app.SetFocusedTab(tab);
    resumed_focused = false;
    for (const auto& t : app.GetAllTabs()) {
        if (t.tab_id == tab) resumed_focused = t.is_focused;
    }
    CHECK(resumed_focused);
}

TEST_CASE("an unnamed tab's display name is empty, not core's placeholder", "[app_state]") {
    // GetAllTabs substituted the English "new session", against TabStatus's
    // documented "" until named; the views supply their own fallback.
    ClientFixture fixture;
    fixture.Script("hi");
    fixture.Start();
    AppState app(fixture.client);
    const auto tab = app.OpenTab(fixture.Options());
    const auto tabs = app.GetAllTabs();
    REQUIRE(tabs.size() == 1);
    CHECK(tabs.front().tab_id == tab);
    CHECK(tabs.front().display_name.empty());
}

TEST_CASE("a watch whose callback throws ends its call, and the throw reaches the caller",
          "[app_state][watch]") {
    ClientFixture fixture;
    fixture.Script("hi");
    fixture.Start();
    const auto created = fixture.client->CreateSession(fixture.Options("watched"));
    REQUIRE(created.status.ok());
    v1::WatchSessionsRequest request;
    request.set_root_session_id(created.session_id);
    grpc::Status status;
    CHECK_THROWS_AS(fixture.client->Watch(
                        request,
                        [](const v1::SessionStatusEvent&) -> bool {
                            throw std::runtime_error("callback failed");
                        },
                        &status),
                    std::runtime_error);
    // The server saw the call end: nothing is left watching.
    CHECK(testing::WaitForDeadline(10s, [&] {
        return fixture.sessions->status_hub().watcher_count() == 0;
    }));
}

TEST_CASE("a run-mode or pause switch leaves no pending marker once confirmed",
          "[app_state][pause][run_mode]") {
    // The desired state was recorded after the send: a confirmation read
    // before the send returned had nothing to retire, and the marker set
    // after it stayed pending for good.
    ClientFixture fixture;
    fixture.Script("hi");
    fixture.Start();
    const auto created = fixture.client->CreateSession(fixture.Options("switches"));
    REQUIRE(created.status.ok());
    AppState app(fixture.client);
    const auto tab = app.AttachTab(created.session_id);
    REQUIRE_FALSE(tab.empty());
    app.SetFocusedTab(tab);

    for (int round = 0; round < 20; ++round) {
        const bool pause = round % 2 == 0;
        app.SendSetRunMode(created.session_id, pause ? v1::PERMISSION_RUN_MODE_BYPASS
                                                     : v1::PERMISSION_RUN_MODE_NORMAL);
        app.SendSetPaused(created.session_id, pause);
        // Asked for and not yet confirmed, or confirmed: never the old state.
        const auto details = app.GetDetails(tab);
        CHECK(details.desired_paused.value_or(details.paused) == pause);
        REQUIRE(minimal::testing::WaitForDeadline(10s, [&] {
            const auto now = app.GetDetails(tab);
            return now.paused == pause && !now.desired_paused &&
                   now.desired_permission_mode.empty() &&
                   now.permission_mode == (pause ? "bypass" : "normal");
        }));
    }
}

TEST_CASE("RequestPaused toggles the focused session's pause state", "[app_state][pause]") {
    // The /pause // /resume guard. The state lookup must be TAB-keyed
    // (GetDetails matches tab.info.tab_id): the typed command used to feed it
    // FocusedSessionId(), whose ULID can never equal a "t<n>" tab id, so the
    // guard always read paused=false -- typed /resume on a paused session
    // answered "not paused" and never sent the unpause. This test regresses
    // on the lookup itself: a sessioned tab is attached (AttachTab), paused
    // out-of-band, and the SECOND RequestPaused must see paused=true and send
    // the resume rather than reporting AlreadyRunning.
    ClientFixture fixture;
    fixture.Script("hi");
    fixture.Start();

    const auto created = fixture.client->CreateSession(fixture.Options("pausable"));
    REQUIRE(created.status.ok());

    AppState app(fixture.client);
    const auto tab = app.AttachTab(created.session_id);
    REQUIRE_FALSE(tab.empty());
    app.SetFocusedTab(tab);
    REQUIRE(SessionIdOf(app, tab) == created.session_id);

    // Nothing to continue into yet: an idle, unpaused session. Idle, the
    // pause has no turn to stop after (the notice says "paused", not
    // "pausing").
    CHECK(app.RequestPaused(true) == AppState::PauseToggle::SentPauseIdle);
    // The confirming SessionMetadataEvent rides the wire async; every
    // emission carries `paused`, so poll the tab's snapshot for it.
    REQUIRE(WaitFor(app, tab, [](const AppState::TabSnapshot& t) { return t.paused; }));

    // The regression: on the wrong key this returned AlreadyRunning (the
    // lookup read unpaused) and the resume never reached the server.
    CHECK(app.RequestPaused(false) == AppState::PauseToggle::SentResume);
    REQUIRE(WaitFor(app, tab, [](const AppState::TabSnapshot& t) { return !t.paused; }));

    // Idempotence, now that the snapshot is live on both branches: toggling
    // to the state the session is already in sends nothing.
    CHECK(app.RequestPaused(false) == AppState::PauseToggle::AlreadyRunning);
    CHECK(app.RequestPaused(true) == AppState::PauseToggle::SentPauseIdle);
    REQUIRE(WaitFor(app, tab, [](const AppState::TabSnapshot& t) { return t.paused; }));
    CHECK(app.RequestPaused(true) == AppState::PauseToggle::AlreadyPaused);
    // Back to back, before the first is confirmed: the second reads the
    // state the first asked for. It used to read the confirmed (paused)
    // state and answer AlreadyPaused, the pause never reversed.
    CHECK(app.RequestPaused(false) == AppState::PauseToggle::SentResume);
    CHECK(app.RequestPaused(true) == AppState::PauseToggle::SentPauseIdle);

    // A sessionless tab has nothing to pause -- and focus is what selects
    // the target, so a sessionless tab focused INSTEAD changes the answer.
    const auto bare = app.OpenTab(fixture.Options("sessionless"));
    REQUIRE_FALSE(bare.empty());
    app.SetFocusedTab(bare);
    CHECK(app.RequestPaused(true) == AppState::PauseToggle::NoSession);
    CHECK(app.RequestPaused(false) == AppState::PauseToggle::NoSession);
}


TEST_CASE("/pause during a running turn says it stops after the tool call",
          "[app_state][pause]") {
    // The turn parks on a permission prompt (no rule governs the fake bash):
    // a turn is running, so the pause has a tool-call return to stop at.
    ClientFixture fixture;
    fixture.tools.Register(std::make_unique<testing::FakeTool>("bash", "ran it"));
    fixture.ScriptSteps({testing::ToolUseResponse("call-1", "bash", {{"command", "make"}}),
                         testing::TextResponse("done")});
    fixture.Start();

    AppState app(fixture.client);
    const auto tab = app.OpenTab(fixture.Options("pause-busy"));
    REQUIRE_FALSE(tab.empty());
    app.SetFocusedTab(tab);
    app.SubmitChatTurn(tab, "build it");
    REQUIRE(WaitFor(app, tab, [](const AppState::TabSnapshot& t) {
        return t.state == SessionStateKind::Waiting;
    }));
    CHECK(app.RequestPaused(true) == AppState::PauseToggle::SentPause);
    app.SendCancel(SessionIdOf(app, tab));
    CHECK(WaitFor(app, tab, [](const AppState::TabSnapshot& t) {
        return t.state == SessionStateKind::Idle;
    }));
}

TEST_CASE("a tab attached to a paused session reads it paused, and /resume sends",
          "[app_state][pause]") {
    // What a reopened paused session looks like to a client: the attach's
    // metadata carries the pause, so /resume passes the guard instead of
    // answering "not paused" from a default snapshot.
    ClientFixture fixture;
    fixture.Script("hi");
    fixture.Start();
    const auto created = fixture.client->CreateSession(fixture.Options("paused-elsewhere"));
    REQUIRE(created.status.ok());

    AppState first(fixture.client);
    const auto first_tab = first.AttachTab(created.session_id);
    REQUIRE_FALSE(first_tab.empty());
    first.SetFocusedTab(first_tab);
    REQUIRE(first.RequestPaused(true) == AppState::PauseToggle::SentPauseIdle);
    REQUIRE(WaitFor(first, first_tab, [](const AppState::TabSnapshot& t) { return t.paused; }));

    AppState second(fixture.client);
    const auto tab = second.AttachTab(created.session_id);
    REQUIRE_FALSE(tab.empty());
    second.SetFocusedTab(tab);
    REQUIRE(WaitFor(second, tab, [](const AppState::TabSnapshot& t) { return t.paused; }));
    CHECK(second.RequestPaused(true) == AppState::PauseToggle::AlreadyPaused);
    CHECK(second.RequestPaused(false) == AppState::PauseToggle::SentResume);
    REQUIRE(WaitFor(second, tab, [](const AppState::TabSnapshot& t) { return !t.paused; }));
}

TEST_CASE("FindRewindTargetSeq resolves the Nth user turn back", "[app_state][rewind]") {
    // Rewind has no other way to let a user target it -- raw transcript seq
    // numbers are never surfaced in the UI, so /rewind <n> resolves "n user
    // turns back" to a seq via this scan. Two turns give two ROLE_USER rows
    // to count back through; a third request (past the loaded window) must
    // come back empty rather than a stale or out-of-range seq.
    ClientFixture fixture;
    fixture.ScriptSteps({testing::TextResponse("first reply"), testing::TextResponse("second reply")});
    fixture.Start();

    AppState app(fixture.client);
    const auto tab = app.OpenTab(fixture.Options("rewind-target"));
    REQUIRE_FALSE(tab.empty());

    // Each turn ended, not merely Idle: a tab reads Idle from the moment its
    // session exists, while its first turn still waits behind the attach.
    app.SubmitChatTurn(tab, "first message");
    REQUIRE(WaitFor(app, tab, [](const AppState::TabSnapshot& t) {
        return t.state == SessionStateKind::Idle && t.has_session && t.turns_ended >= 1;
    }));
    app.SubmitChatTurn(tab, "second message");
    REQUIRE(WaitFor(app, tab, [](const AppState::TabSnapshot& t) {
        return t.state == SessionStateKind::Idle && t.turns_ended >= 2;
    }));

    // Scrollback/rewind resolution are SESSION-keyed wire paths.
    const auto sid = SessionIdOf(app, tab);
    REQUIRE_FALSE(sid.empty());

    // RequestScrollback is async and fetches a snapshot at whatever point the
    // worker gets to it -- a single call raced against the two turns above
    // landing server-side can legitimately fetch an empty page (WaitFor only
    // proves the tab observed Idle, not that persistence finished). Re-issue
    // it each retry so the eventual fetch sees the settled transcript -- and
    // gate on the SECOND user turn: gating on the first can break the loop
    // while turn 2 is still in flight, leaving the page one turn short.
    std::optional<int64_t> older_user_seq;
    const auto deadline = std::chrono::steady_clock::now() + 5s;
    while (std::chrono::steady_clock::now() < deadline) {
        app.RequestScrollback(sid, /*newest=*/true);
        std::this_thread::sleep_for(50ms);
        older_user_seq = app.FindRewindTargetSeq(sid, 2);
        if (older_user_seq.has_value()) break;
    }
    REQUIRE(older_user_seq.has_value());

    const auto newest_user_seq = app.FindRewindTargetSeq(sid, 1);
    REQUIRE(newest_user_seq.has_value());
    CHECK(*older_user_seq < *newest_user_seq);

    CHECK_FALSE(app.FindRewindTargetSeq(sid, 3).has_value());   // only two user turns exist
}

TEST_CASE("FindRewindTargetSeq skips a user row the server writes itself",
          "[app_state][rewind]") {
    // The client's copy of the server's rewind predicate counted every
    // text-bearing User row; the server's refuses the machine-written
    // notices (a detached task's result, a final round, a turn end), so
    // /rewind N named a turn the server would not rewind to. A delivered
    // signal (a schedule firing, another session's message) is not a turn
    // the person typed either, and "the last N turns" passes over it too.
    // Typed here as messages: the rows are the same shape whoever wrote them.
    ClientFixture fixture;
    fixture.ScriptSteps({testing::TextResponse("first reply"), testing::TextResponse("second reply"),
                         testing::TextResponse("third reply")});
    fixture.Start();

    AppState app(fixture.client);
    const auto tab = app.OpenTab(fixture.Options("rewind-notices"));
    app.SubmitChatTurn(tab, "first message");
    REQUIRE(WaitFor(app, tab, [](const AppState::TabSnapshot& t) {
        return t.state == SessionStateKind::Idle && t.has_session && t.turns_ended >= 1;
    }));
    app.SubmitChatTurn(tab, "<final-round>\nnot something a user typed");
    REQUIRE(WaitFor(app, tab, [](const AppState::TabSnapshot& t) {
        return t.state == SessionStateKind::Idle && t.turns_ended >= 2;
    }));
    app.SubmitChatTurn(tab, "<signal source=\"scheduler\" signal=\"prompt\">\nnot typed\n</signal>");
    REQUIRE(WaitFor(app, tab, [](const AppState::TabSnapshot& t) {
        return t.state == SessionStateKind::Idle && t.turns_ended >= 3;
    }));
    const auto sid = SessionIdOf(app, tab);

    // Settle a page holding all three user rows (see the case above).
    const auto both_rows = [](const SessionState::Snapshot& details) {
        int users = 0;
        if (!details.scrollback_page) return false;
        for (const auto& stored : *details.scrollback_page) {
            if (stored.message().role() == v1::ROLE_USER) ++users;
        }
        return users >= 3;
    };
    const auto deadline = std::chrono::steady_clock::now() + kWaitTimeout;
    while (std::chrono::steady_clock::now() < deadline && !both_rows(app.GetDetails(tab))) {
        app.RequestScrollback(sid, /*newest=*/true);
        std::this_thread::sleep_for(50ms);
    }
    const auto details = app.GetDetails(tab);
    REQUIRE(both_rows(details));
    std::optional<int64_t> first_seq;
    for (const auto& stored : *details.scrollback_page) {
        if (stored.message().role() != v1::ROLE_USER) continue;
        if (stored.message().content(0).text().text() == "first message") first_seq = stored.seq();
    }
    REQUIRE(first_seq.has_value());
    CHECK(app.FindRewindTargetSeq(sid, 1) == first_seq);
    CHECK_FALSE(app.FindRewindTargetSeq(sid, 2).has_value());
}

TEST_CASE("FindRewindTargetSeq refuses once the window is trimmed",
          "[app_state][rewind]") {
    // Regression: a trimmed window's front is not the true newest message
    // (the sliding window evicts from the NEWEST end once
    // scrollback_max_messages is exceeded by older-page loads) -- counting
    // "n user turns back" off it could silently target a turn far older
    // than the user asked for, and /rewind enacts whatever this returns.
    ClientFixture fixture;
    fixture.ScriptSteps({testing::TextResponse("first reply"), testing::TextResponse("second reply"),
                         testing::TextResponse("third reply")});
    fixture.Start();

    AppState app(fixture.client);
    // A tiny cap so three turns' worth of history (6 rows) overflows it
    // almost immediately -- applied to sessions created AFTER this call.
    app.SetUiBounds(/*scrollback_max_messages=*/3, /*tool_output_buffer_bytes=*/64 * 1024);
    const auto tab = app.OpenTab(fixture.Options("trimmed-rewind"));
    REQUIRE_FALSE(tab.empty());

    app.SubmitChatTurn(tab, "first message");
    REQUIRE(WaitForSession(app, tab));
    app.SubmitChatTurn(tab, "second message");
    app.SubmitChatTurn(tab, "third message");

    const auto sid = SessionIdOf(app, tab);
    REQUIRE_FALSE(sid.empty());

    // Settle the newest slice (capped to 3 rows by the fix under test) AND the
    // persistence of all three turns: the trim below needs the window to hold
    // the transcript's newest rows before an older-page load has anything to
    // evict. Gated only on "non-empty", this loop could pass while turn 3 is
    // still landing server-side -- the window then sits at the transcript's
    // OLDEST rows with has_earlier false, every older request is a no-op
    // (NextScrollbackCursor refuses), and the trim never fires. Under TSan's
    // slowdown that is exactly the shape this test's one flake took.
    const auto page_has_third_turn = [](const SessionState::Snapshot& details) {
        if (!details.scrollback_page || details.scrollback_page->empty()) return false;
        for (const auto& stored : *details.scrollback_page) {
            if (stored.message().role() != v1::ROLE_USER) continue;
            for (const auto& block : stored.message().content()) {
                if (block.has_text() &&
                    block.text().text().find("third message") != std::string::npos) {
                    return true;
                }
            }
        }
        return false;
    };
    const auto deadline1 = std::chrono::steady_clock::now() + 5s;
    while (!page_has_third_turn(app.GetDetails(tab)) && std::chrono::steady_clock::now() < deadline1) {
        app.RequestScrollback(sid, /*newest=*/true);
        std::this_thread::sleep_for(50ms);
    }
    REQUIRE(page_has_third_turn(app.GetDetails(tab)));
    REQUIRE_FALSE(app.GetDetails(tab).scrollback_page->empty());

    // Load older until the sliding window's cap-triggered eviction flags
    // the trim (session_state_test.cpp's INVARIANT test covers the
    // mechanism directly; this proves FindRewindTargetSeq respects it on a
    // live, AppState-owned session). The exit condition is the CONTRACT,
    // not just the flag: a newest refresh that catches the window back up
    // clears scrollback_trimmed_ by design (state.cpp's delta branch), so
    // sampling the flag alone after the loop can race a straggler refresh
    // and read false. Refuse-when-trimmed is what the loop waits for.
    const auto rewind_refused = [&] {
        const auto& details = app.GetDetails(tab);
        return details.scrollback_trimmed && !app.FindRewindTargetSeq(sid, 1).has_value();
    };
    const auto deadline2 = std::chrono::steady_clock::now() + 10s;
    while (!rewind_refused() && std::chrono::steady_clock::now() < deadline2) {
        app.RequestScrollback(sid, /*newest=*/false);
        std::this_thread::sleep_for(50ms);
    }
    REQUIRE(rewind_refused());

    CHECK_FALSE(app.FindRewindTargetSeq(sid, 1).has_value());
}

// The client's half of the rewind feature: the server emits SessionRewoundEvent
// for both verbs, and DispatchToTab must route it -- the dispatch chain used to
// have no branch, so a rewind left the discarded rows on screen and a redo
// never refetched the restored ones. Quiesces the RPC queue first so a stale
// pre-rewind page cannot reapply over the event's effect (the fetches and the
// rewind are not ordered against each other on the wire).
TEST_CASE("a rewind trims the tab's scrollback; redo clears it; a step back trims one reply",
          "[app_state][rewind]") {
    ClientFixture fixture;
    fixture.ScriptSteps({testing::TextResponse("first reply"), testing::TextResponse("second reply")});
    fixture.Start();

    AppState app(fixture.client);
    const auto tab = app.OpenTab(fixture.Options("rewound"));
    REQUIRE_FALSE(tab.empty());

    const auto rows = [&app](const std::string& tab_id) {
        return app.GetDetails(tab_id).scrollback_page->size();
    };
    const auto wait_rows = [&](const std::string& session, const std::string& tab_id,
                               size_t n) {
        const auto deadline = std::chrono::steady_clock::now() + 5s;
        while (std::chrono::steady_clock::now() < deadline) {
            app.RequestScrollback(session, /*newest=*/true);
            std::this_thread::sleep_for(50ms);
            if (rows(tab_id) >= n) return true;
        }
        return false;
    };
    // Runs after every fetch queued before it (the worker is FIFO): after this
    // returns, no fetch can race the rewind event's effect on the window.
    const auto quiesce = [&app] {
        std::atomic<bool> drained{false};
        app.RunOnRpcQueue([&drained] { drained = true; });
        const auto deadline = std::chrono::steady_clock::now() + 5s;
        while (!drained.load() && std::chrono::steady_clock::now() < deadline) {
            std::this_thread::sleep_for(5ms);
        }
        return drained.load();
    };

    app.SubmitChatTurn(tab, "first message");
    REQUIRE(WaitForSession(app, tab));
    const auto sid = SessionIdOf(app, tab);
    REQUIRE(wait_rows(sid, tab, 2));   // user + assistant, persisted
    app.SubmitChatTurn(tab, "second message");
    REQUIRE(wait_rows(sid, tab, 4));
    REQUIRE(quiesce());

    // REWIND to the second user turn: the server discards from target_seq
    // onward (active_last_seq = target - 1) and emits the event; the client
    // trims rows past active_last_seq instead of ignoring them.
    const auto target = app.FindRewindTargetSeq(sid, 1);   // the newest user turn
    REQUIRE(target.has_value());
    app.SendRewind(sid, target, /*redo=*/false);
    const auto trimmed = std::chrono::steady_clock::now() + 5s;
    while (rows(tab) != 2 && std::chrono::steady_clock::now() < trimmed) {
        std::this_thread::sleep_for(5ms);
    }
    REQUIRE(rows(tab) == 2);

    // REDO (truncated_to_seq == -1): the restored rows are unknown client-side
    // -- the window CLEARS (the refetch then brings all four rows back; a
    // client that never handled the event would still show the trimmed two).
    REQUIRE(quiesce());
    app.SendRewind(sid, std::nullopt, /*redo=*/true);
    const auto cleared = std::chrono::steady_clock::now() + 5s;
    while (rows(tab) != 0 && std::chrono::steady_clock::now() < cleared) {
        std::this_thread::sleep_for(5ms);
    }
    REQUIRE(rows(tab) == 0);
    REQUIRE(wait_rows(sid, tab, 4));   // the restored transcript refetches whole

    // STEP BACK: the server resolves the newest assistant row itself and cuts
    // just that reply -- the prompt it answered stays in the window.
    REQUIRE(quiesce());
    app.SendStepBack(sid);
    const auto stepped = std::chrono::steady_clock::now() + 5s;
    while (rows(tab) != 3 && std::chrono::steady_clock::now() < stepped) {
        std::this_thread::sleep_for(5ms);
    }
    REQUIRE(rows(tab) == 3);
}

namespace {

// A launch of `child` by `launcher`, as a stream of ours announces it: a new
// launch each, numbered as the server numbers them.
v1::SessionLaunchedEvent Launch(const std::string& child, const std::string& launcher,
                                bool focus = false, const std::string& title = "") {
    static std::uint64_t generations = 0;
    v1::SessionLaunchedEvent evt;
    evt.set_generation(++generations);
    evt.set_session_id(child);
    evt.set_launched_by_session_id(launcher);
    evt.set_root_session_id(launcher);
    evt.set_depth(1);
    evt.set_owned(true);
    evt.set_focus(focus);
    evt.set_title(title);
    return evt;
}

std::optional<AppState::TabSnapshot> TabSnap(AppState& app, const std::string& tab_id) {
    for (const auto& t : app.GetAllTabs()) {
        if (t.tab_id == tab_id) return t;
    }
    return std::nullopt;
}

std::vector<std::string> MemberIds(AppState& app, const std::string& tab_id) {
    std::vector<std::string> ids;
    if (const auto tab = TabSnap(app, tab_id)) {
        for (const auto& row : tab->members) ids.push_back(row.session_id);
    }
    return ids;
}

// A parent tab with a session, and a second live session standing in for
// its run (the server's subagent spawning is the subagents plugin's; what is
// tested here is the client's unit model over the launch events).
struct UnitFixture {
    explicit UnitFixture(const std::string& script = "hi") {
        // The stand-in runs are never attached until shown: the attach guard
        // must not end them first.
        fixture.attach_guard = std::chrono::minutes(5);
        fixture.Script(script);
        fixture.Start();
        app = std::make_unique<AppState>(fixture.client);
        parent_tab = app->OpenTab(fixture.Options("parent"));
        app->SubmitChatTurn(parent_tab, "hi");
        REQUIRE(WaitForSession(*app, parent_tab));
        parent_sid = SessionIdOf(*app, parent_tab);
    }

    // A live child of the parent, server-side: in its unit (and so in the
    // unit's watch), as a launched run would be -- with nobody attached.
    std::string NewRun(const std::string& name = "") { return NewRunUnder(parent_sid, name); }
    // The same, launched by `launcher` (a member, or another unit's top).
    std::string NewRunUnder(const std::string& launcher, const std::string& name = "") {
        const auto row = fixture.db->CreateSession(name, (fixture.dir / "work").string(), "main",
                                                   std::nullopt,
                                                   minimal::testing::ChildOf(launcher));
        agent::SessionParams params;
        params.session_id = row.session_id;
        params.name = name;
        params.launched_by_session_id = launcher;
        params.root_session_id = row.root_session_id.value_or("");
        params.depth = row.depth;
        params.agent_preset = "main";
        params.project_root = fixture.dir / "work";
        REQUIRE(fixture.sessions->Create(std::move(params)) != nullptr);
        return row.session_id;
    }

    // A session outside the unit.
    std::string Stranger() {
        const auto created = fixture.client->CreateSession(fixture.Options("stranger"));
        REQUIRE(created.status.ok());
        return created.session_id;
    }

    ClientFixture fixture;
    std::unique_ptr<AppState> app;
    std::string parent_tab;
    std::string parent_sid;
};

}  // namespace

TEST_CASE("an owned run joins its launcher's unit without a stream; shown, it is attached",
          "[app_state][unit]") {
    UnitFixture unit;
    AppState& app = *unit.app;
    const auto child = unit.NewRun("child");

    app.OnSessionLaunched(Launch(child, unit.parent_sid));
    // ONE tab: the unit's. The run is a member, not a tab, and holds no stream.
    REQUIRE(app.GetAllTabs().size() == 1);
    CHECK(MemberIds(app, unit.parent_tab) == std::vector<std::string>{unit.parent_sid, child});
    CHECK(app.AttachedSlotCount() == 1);
    CHECK(SessionIdOf(app, unit.parent_tab) == unit.parent_sid);   // no focus steal

    // Shown: the chat swaps to it, attached on the RPC worker.
    REQUIRE(app.SelectMember(unit.parent_tab, child));
    CHECK(SessionIdOf(app, unit.parent_tab) == child);
    CHECK(WaitFor(app, unit.parent_tab, [](const AppState::TabSnapshot& t) { return t.has_session; }));
    CHECK(app.AttachedSlotCount() == 2);
    // A session outside the unit is not shown there.
    CHECK_FALSE(app.SelectMember(unit.parent_tab, unit.Stranger()));
    CHECK(SessionIdOf(app, unit.parent_tab) == child);
}

TEST_CASE("a member's stream outlives its showing by the grace, and a return keeps it",
          "[app_state][unit][slot]") {
    UnitFixture unit;
    AppState& app = *unit.app;
    const auto child = unit.NewRun("child");
    app.OnSessionLaunched(Launch(child, unit.parent_sid));
    REQUIRE(app.SelectMember(unit.parent_tab, child));
    REQUIRE(WaitFor(app, unit.parent_tab, [](const AppState::TabSnapshot& t) { return t.has_session; }));
    REQUIRE(app.AttachedSlotCount() == 2);
    // The stream is published before the connect's drain pass ends on the
    // RPC worker, and a draining slot is needed: a sweep then releases
    // nothing, and the grace below would start late. Wait the connect out.
    REQUIRE(testing::WaitForDeadline(30s, [&app] { return !app.HasQueuedWork(); }));

    // Back to the root: the child's slot is released, not dropped.
    REQUIRE(app.SelectMember(unit.parent_tab, unit.parent_sid));
    const auto t0 = std::chrono::steady_clock::now();
    CHECK_FALSE(app.SweepSlots(t0));   // released here
    CHECK_FALSE(app.SlotSweepDue(t0 + minimal::client::kSlotDetachGrace - 1ms));
    CHECK_FALSE(app.SweepSlots(t0 + minimal::client::kSlotDetachGrace - 1ms));
    CHECK(app.AttachedSlotCount() == 2);

    // Shown again before the grace ran out: kept, and the clock starts over.
    REQUIRE(app.SelectMember(unit.parent_tab, child));
    CHECK_FALSE(app.SweepSlots(t0 + minimal::client::kSlotDetachGrace));
    CHECK(app.AttachedSlotCount() == 2);
    REQUIRE(app.SelectMember(unit.parent_tab, unit.parent_sid));
    const auto t1 = t0 + minimal::client::kSlotDetachGrace;
    CHECK_FALSE(app.SweepSlots(t1));

    // The grace runs out: detached. The unit's root never is.
    CHECK(app.SlotSweepDue(t1 + minimal::client::kSlotDetachGrace));
    CHECK(app.SweepSlots(t1 + minimal::client::kSlotDetachGrace));
    CHECK(app.AttachedSlotCount() == 1);
    CHECK(MemberIds(app, unit.parent_tab) == std::vector<std::string>{unit.parent_sid, child});
    CHECK(SessionIdOf(app, unit.parent_tab) == unit.parent_sid);
}

TEST_CASE("a launch heard on several streams is one member; its title labels it until named",
          "[app_state][unit]") {
    UnitFixture unit;
    AppState& app = *unit.app;
    const auto unnamed = unit.NewRun();
    const auto named = unit.NewRun("named run");

    // Announced on the launcher's stream and its root's, and continued: one row.
    const auto launch = Launch(unnamed, unit.parent_sid, false, "find the bug");
    app.OnSessionLaunched(launch);
    app.OnSessionLaunched(launch);
    app.OnSessionLaunched(Launch(unnamed, unit.parent_sid, false, "find the bug"));
    app.OnSessionLaunched(Launch(named, unit.parent_sid, false, "a title"));
    REQUIRE(MemberIds(app, unit.parent_tab) ==
            std::vector<std::string>{unit.parent_sid, unnamed, named});
    CHECK(TabSnap(app, unit.parent_tab)->members[1].title == "find the bug");

    // Shown, the session's own name wins over the title once it arrives.
    REQUIRE(app.SelectMember(unit.parent_tab, named));
    CHECK(WaitFor(app, unit.parent_tab, [](const AppState::TabSnapshot& t) {
        return t.display_name == "named run";
    }));
    app.OnSessionLaunched(Launch(named, unit.parent_sid, false, "another title"));
    CHECK(TabSnap(app, unit.parent_tab)->display_name == "named run");
    CHECK(WaitFor(app, unit.parent_tab,
                  [](const AppState::TabSnapshot& t) { return t.unit_title == "parent"; }));
}

TEST_CASE("a run that is not owned is not a member", "[app_state][unit]") {
    UnitFixture unit;
    AppState& app = *unit.app;
    auto run_evt = Launch(unit.NewRun("run"), unit.parent_sid, /*focus=*/true);
    run_evt.set_owned(false);   // focus means nothing for a run with a client of its own
    app.OnSessionLaunched(run_evt);
    app.ApplyFollows([](const std::string&) { return true; });
    CHECK(app.GetAllTabs().size() == 1);
    CHECK(MemberIds(app, unit.parent_tab) == std::vector<std::string>{unit.parent_sid});
    CHECK(SessionIdOf(app, unit.parent_tab) == unit.parent_sid);
}

TEST_CASE("follow: a blocking run is shown only from its launcher, over an empty prompt",
          "[app_state][unit][follow]") {
    UnitFixture unit;
    AppState& app = *unit.app;
    const auto typed = [](const std::string&) { return false; };
    const auto empty = [](const std::string&) { return true; };

    // Something typed: the chat stays where the user is.
    const auto first = unit.NewRun("first");
    app.OnSessionLaunched(Launch(first, unit.parent_sid, /*focus=*/true));
    app.ApplyFollows(typed);
    CHECK(SessionIdOf(app, unit.parent_tab) == unit.parent_sid);
    // Heard once: a later pass does not act on it.
    app.ApplyFollows(empty);
    CHECK(SessionIdOf(app, unit.parent_tab) == unit.parent_sid);

    // A non-blocking run is never followed.
    app.OnSessionLaunched(Launch(unit.NewRun("background"), unit.parent_sid, /*focus=*/false));
    app.ApplyFollows(empty);
    CHECK(SessionIdOf(app, unit.parent_tab) == unit.parent_sid);

    // Viewing the launcher with nothing typed: followed.
    const auto second = unit.NewRun("second");
    app.OnSessionLaunched(Launch(second, unit.parent_sid, /*focus=*/true));
    app.ApplyFollows(empty);
    CHECK(SessionIdOf(app, unit.parent_tab) == second);

    // Not viewing its launcher (the user is on `second`): not followed.
    const auto third = unit.NewRun("third");
    app.OnSessionLaunched(Launch(third, unit.parent_sid, /*focus=*/true));
    app.ApplyFollows(empty);
    CHECK(SessionIdOf(app, unit.parent_tab) == second);

    // tree.follow off: never.
    REQUIRE(app.SelectMember(unit.parent_tab, unit.parent_sid));
    app.SetFollow(false);
    app.OnSessionLaunched(Launch(unit.NewRun("fourth"), unit.parent_sid, /*focus=*/true));
    app.ApplyFollows(empty);
    CHECK(SessionIdOf(app, unit.parent_tab) == unit.parent_sid);
}

TEST_CASE("follow: a late copy of a launch that already ended is not followed",
          "[app_state][unit][follow][regression]") {
    // The launch is announced on every owning ancestor's stream: a copy that
    // came after the run's end pinned its launcher to a run already over.
    UnitFixture unit;
    AppState& app = *unit.app;
    const auto empty = [](const std::string&) { return true; };
    const auto run = unit.NewRun("run");
    const auto launch = Launch(run, unit.parent_sid, /*focus=*/true);
    v1::SessionLaunchEndedEvent ended;
    ended.set_session_id(run);
    ended.set_launched_by_session_id(unit.parent_sid);
    ended.set_generation(launch.generation());
    ended.set_stop_reason(v1::STOP_REASON_END_TURN);
    app.OnSessionLaunched(launch);
    app.OnSessionLaunchEnded(ended);
    app.OnSessionLaunched(launch);   // the other stream's copy
    app.ApplyFollows(empty);
    CHECK(SessionIdOf(app, unit.parent_tab) == unit.parent_sid);
}

TEST_CASE("a member is stopped or ended from its unit: attached first, ended a stored view",
          "[app_state][unit][stop]") {
    UnitFixture unit;
    AppState& app = *unit.app;
    const auto shown = unit.NewRun("shown");
    const auto unseen = unit.NewRun("unseen");
    app.OnSessionLaunched(Launch(shown, unit.parent_sid));
    app.OnSessionLaunched(Launch(unseen, unit.parent_sid));
    REQUIRE(app.AttachedSlotCount() == 1);
    const auto wait = [](const std::function<bool()>& done) {
        const auto deadline = std::chrono::steady_clock::now() + 5s;
        while (!done() && std::chrono::steady_clock::now() < deadline) {
            std::this_thread::sleep_for(10ms);
        }
        return done();
    };

    // Not one of the unit's: refused, nothing attached.
    CHECK_FALSE(app.StopMember(unit.parent_tab, unit.Stranger(), /*terminate=*/false));
    CHECK(app.AttachedSlotCount() == 1);

    // Interrupting a run nobody holds a stream to attaches it first.
    REQUIRE(app.SelectMember(unit.parent_tab, shown));
    // Attached when its metadata arrived (terminating a stream that never
    // attached is the attach-refusal path, not an end).
    REQUIRE(wait([&] { return !app.GetDetails(unit.parent_tab).agent_preset.empty(); }));
    CHECK(app.StopMember(unit.parent_tab, shown, /*terminate=*/false));
    CHECK(unit.fixture.sessions->Find(shown) != nullptr);   // an interrupt ends nothing

    // Ending the shown one: the server lets it go, and the tab shows its
    // stored transcript (a message there resumes it).
    CHECK(app.StopMember(unit.parent_tab, shown, /*terminate=*/true));
    CHECK(wait([&] { return unit.fixture.sessions->Find(shown) == nullptr; }));
    CHECK(SessionIdOf(app, unit.parent_tab) == shown);
    CHECK(WaitFor(app, unit.parent_tab,
                  [](const AppState::TabSnapshot& t) { return !t.has_session; }));

    // Ending one never attached: attached for it, then ended.
    CHECK(app.StopMember(unit.parent_tab, unseen, /*terminate=*/true));
    CHECK(wait([&] { return unit.fixture.sessions->Find(unseen) == nullptr; }));
    CHECK(unit.fixture.sessions->Find(unit.parent_sid) != nullptr);   // the root goes on
}

TEST_CASE("a backlog on a member the tab does not show keeps its unit busy",
          "[app_state][unit]") {
    // The busy verdict counted only the shown slot's backlog: a message
    // queued on a stored member, its connect not run yet, read as nothing
    // once the tab showed the root -- closing the tab asked nothing, and
    // the message went with it.
    UnitFixture unit;
    AppState& app = *unit.app;
    const auto child = unit.NewRun("child");
    app.OnSessionLaunched(Launch(child, unit.parent_sid));
    const auto wait = [](const std::function<bool()>& done) {
        const auto deadline = std::chrono::steady_clock::now() + kWaitTimeout;
        while (!done() && std::chrono::steady_clock::now() < deadline) {
            std::this_thread::sleep_for(5ms);
        }
        return done();
    };
    REQUIRE(app.SelectMember(unit.parent_tab, child));
    REQUIRE(wait([&] { return !app.GetDetails(unit.parent_tab).agent_preset.empty(); }));
    REQUIRE(app.StopMember(unit.parent_tab, child, /*terminate=*/true));
    REQUIRE(wait([&] { return unit.fixture.sessions->Find(child) == nullptr; }));
    REQUIRE(WaitFor(app, unit.parent_tab,
                    [](const AppState::TabSnapshot& t) { return !t.has_session; }));
    REQUIRE(WaitFor(app, unit.parent_tab, [](const AppState::TabSnapshot& t) {
        return !t.unit_busy;   // the stop's end has settled
    }));

    std::promise<void> release;
    std::promise<void> parked;
    app.RunOnRpcQueue([&release, &parked] {
        parked.set_value();
        release.get_future().wait();
    });
    parked.get_future().wait();
    app.SubmitChatTurn(unit.parent_tab, "once more");   // queued on the stored view
    REQUIRE(app.SelectMember(unit.parent_tab, unit.parent_sid));
    const auto snap = TabSnap(app, unit.parent_tab);
    REQUIRE(snap.has_value());
    CHECK(snap->session_id == unit.parent_sid);
    CHECK(snap->unit_busy);
    CHECK(minimal::client::CloseAskFor(*snap) != minimal::client::CloseAsk::kNone);
    release.set_value();
}

TEST_CASE("a stop on a stored member with a message queued goes behind that message",
          "[app_state][unit][stop]") {
    // A message typed into a stored member's view resumes it once its
    // connect runs. A stop landing before that connect set `ensuring` read
    // the member as stored with nothing to stop, and answered success
    // without queueing anything: the resume then ran the message, and the
    // member the user had just stopped was live again.
    UnitFixture unit;
    AppState& app = *unit.app;
    const auto child = unit.NewRun("child");
    app.OnSessionLaunched(Launch(child, unit.parent_sid));
    const auto wait = [](const std::function<bool()>& done) {
        const auto deadline = std::chrono::steady_clock::now() + kWaitTimeout;
        while (!done() && std::chrono::steady_clock::now() < deadline) {
            std::this_thread::sleep_for(5ms);
        }
        return done();
    };
    REQUIRE(app.SelectMember(unit.parent_tab, child));
    // Attached once its metadata arrived (see the test above).
    REQUIRE(wait([&] { return !app.GetDetails(unit.parent_tab).agent_preset.empty(); }));
    REQUIRE(app.StopMember(unit.parent_tab, child, /*terminate=*/true));
    const auto gone = [&] { return unit.fixture.sessions->Find(child) == nullptr; };
    REQUIRE(wait(gone));
    REQUIRE(WaitFor(app, unit.parent_tab, [](const AppState::TabSnapshot& t) {
        return !t.has_session;   // its stored view
    }));

    // The worker parked: the message's connect stays queued, not started.
    std::promise<void> release;
    std::promise<void> parked;
    app.RunOnRpcQueue([&release, &parked] {
        parked.set_value();
        release.get_future().wait();
    });
    parked.get_future().wait();
    app.SubmitChatTurn(unit.parent_tab, "once more");
    CHECK(app.StopMember(unit.parent_tab, child, /*terminate=*/true));
    release.set_value();

    // The connect resumes it, sends the message, then the stop: once the
    // worker is past that connect, the member is on its way out again.
    std::promise<void> drained;
    app.RunOnRpcQueue([&drained] { drained.set_value(); });
    drained.get_future().wait();
    CHECK(wait(gone));
    CHECK(WaitFor(app, unit.parent_tab,
                  [](const AppState::TabSnapshot& t) { return !t.has_session; }));
}

TEST_CASE("a popped-out member opens in its own tab after its unit's, sharing its stream",
          "[app_state][unit][pop_out]") {
    UnitFixture unit;
    AppState& app = *unit.app;
    const auto other = app.OpenTab(unit.fixture.Options("other"));
    const auto child = unit.NewRun("child");
    app.OnSessionLaunched(Launch(child, unit.parent_sid));
    REQUIRE(app.SelectMember(unit.parent_tab, child));
    REQUIRE(WaitFor(app, unit.parent_tab, [](const AppState::TabSnapshot& t) { return t.has_session; }));
    // A slot still draining its connect is needed, closed tab or not.
    REQUIRE(testing::WaitForDeadline(30s, [&app] { return !app.HasQueuedWork(); }));

    // The root of a unit IS its tab: nothing to pop out.
    CHECK(app.PopOut(unit.parent_tab, unit.parent_sid).empty());
    const auto popped = app.PopOut(unit.parent_tab, child);
    REQUIRE_FALSE(popped.empty());
    CHECK(app.PopOut(unit.parent_tab, child) == popped);   // once
    const auto tabs = app.GetAllTabs();
    REQUIRE(tabs.size() == 3);
    CHECK(tabs[0].tab_id == unit.parent_tab);
    CHECK(tabs[1].tab_id == popped);
    CHECK(tabs[2].tab_id == other);
    CHECK(tabs[1].popped_out);
    CHECK(tabs[1].session_id == child);
    CHECK(tabs[1].view_id == tabs[0].view_id);   // one slot, one stream
    CHECK(app.AttachedSlotCount() == 2);

    // Closing the pop-out drops only its own reasons: the unit still shows it.
    app.CloseTab(popped);
    CHECK(app.AttachedSlotCount() == 2);
    CHECK(SessionIdOf(app, unit.parent_tab) == child);
    // Closing the unit drops what only it needed.
    app.CloseTab(unit.parent_tab);
    CHECK(app.AttachedSlotCount() == 0);
    REQUIRE(app.GetAllTabs().size() == 1);
}

TEST_CASE("member keys move within the unit; the jumps cross units and select the member",
          "[app_state][unit][keybinding_dispatch]") {
    UnitFixture unit;
    AppState& app = *unit.app;
    // `sibling` launches first. The unit's watch, started by the first launch,
    // lands whenever it lands and has both runs ended (no task owns them):
    // before it, `child` ranks first as just launched; after, the two rank
    // alike and the newer launch, `child`, is first. The same tree either
    // way -- with `child` launched first, the keys' order held only while the
    // watch was slower than they were (macOS CI).
    const auto sibling = unit.NewRun("sibling");
    const auto child = unit.NewRun("child");
    const auto sibling_launch = Launch(sibling, unit.parent_sid);
    app.OnSessionLaunched(sibling_launch);
    // `sibling` ended its task in a failure.
    v1::SessionLaunchEndedEvent ended;
    ended.set_session_id(sibling);
    ended.set_generation(sibling_launch.generation());
    ended.set_launched_by_session_id(unit.parent_sid);
    ended.set_stop_reason(v1::STOP_REASON_MAX_TOKENS);
    app.OnSessionLaunchEnded(ended);
    app.OnSessionLaunched(Launch(child, unit.parent_sid));
    const auto other_tab = app.OpenTab(unit.fixture.Options("other"));
    app.SetFocusedTab(unit.parent_tab);

    const auto keys = minimal::client::Keybindings::Load("/nonexistent/minimal-default-keys");
    const auto keymap = minimal::client::ResolvedKeymap::Build(keys);
    bool show_plugin_modal = false;
    std::vector<minimal::client::plugins::PluginViewEntry> plugin_views;
    std::shared_ptr<ftxui::Component> plugin_modal_child;
    std::string focused = unit.parent_tab;
    minimal::client::KeyContext ctx{
        app, keymap, focused, focused,
        show_plugin_modal,
        plugin_views, plugin_modal_child,
        [] {}, [] {}, [] {}, [] {},
        [](const std::string&) {},
        [](const std::string&, minimal::client::CloseAsk) {},
        {}, nullptr, nullptr,
        [](const ftxui::Event&) { return false; }};
    const auto press = [&](const char* spec) {
        return minimal::client::HandleGlobalKey(ctx, minimal::client::ParseKeySpec(spec).at(0));
    };

    CHECK(press("alt+="));   // down a level: the first run
    CHECK(SessionIdOf(app, unit.parent_tab) == child);
    CHECK(press("alt+."));   // its next sibling
    CHECK(SessionIdOf(app, unit.parent_tab) == sibling);
    CHECK(press("alt+."));   // wraps
    CHECK(SessionIdOf(app, unit.parent_tab) == child);
    CHECK(press("alt+-"));   // up to the launcher
    CHECK(SessionIdOf(app, unit.parent_tab) == unit.parent_sid);
    CHECK(press("alt+-"));   // the root has none: taken, nothing moves
    CHECK(SessionIdOf(app, unit.parent_tab) == unit.parent_sid);
    REQUIRE(app.SelectMember(unit.parent_tab, sibling));
    CHECK(press("alt+0"));   // the root
    CHECK(SessionIdOf(app, unit.parent_tab) == unit.parent_sid);

    // The failed-run jump, from another tab: focuses the unit, shows the run.
    app.SetFocusedTab(other_tab);
    focused = other_tab;
    CHECK(press("alt+e"));
    CHECK(app.FocusedTabId() == unit.parent_tab);
    CHECK(SessionIdOf(app, unit.parent_tab) == sibling);
    // Nothing waits on the user: the attention jump stays put.
    focused = unit.parent_tab;
    CHECK(press("alt+a"));
    CHECK(SessionIdOf(app, unit.parent_tab) == sibling);
}

TEST_CASE("a stored run shows its transcript in its launcher's tab and resumes on a message",
          "[app_state][unit][resume]") {
    // A finished child is a session like any other: shown in its unit's tab
    // (no read-only view), a person's turn there resumes it in place.
    UnitFixture unit("first reply");
    AppState& app = *unit.app;
    const auto child = unit.fixture.db->CreateSession(
        "child", (unit.fixture.dir / "work").string(), "main", std::nullopt,
        minimal::testing::ChildOf(unit.parent_sid));
    // Not known to the index: the store says where it sits (the picker's path).
    CHECK_FALSE(app.SelectMember(unit.parent_tab, child.session_id));
    const auto row = unit.fixture.client->GetSession(child.session_id);
    REQUIRE(row.status.ok());
    app.NoteListed(row.summary, app.ListingStamp());
    REQUIRE(app.SelectMember(unit.parent_tab, child.session_id));
    const auto shown = TabSnap(app, unit.parent_tab);
    REQUIRE(shown);
    CHECK(shown->session_id == child.session_id);
    CHECK_FALSE(shown->has_session);   // a stored view: no stream yet
    CHECK(app.GetAllTabs().size() == 1);

    app.SubmitChatTurn(unit.parent_tab, "one more thing");
    CHECK(WaitFor(app, unit.parent_tab, [](const AppState::TabSnapshot& t) { return t.has_session; }));
    const auto deadline = std::chrono::steady_clock::now() + 10s;
    while (std::chrono::steady_clock::now() < deadline &&
           unit.fixture.db->GetSession(child.session_id)->message_count < 1) {
        std::this_thread::sleep_for(20ms);
    }
    const auto stored = unit.fixture.db->LoadMessages(child.session_id);
    REQUIRE_FALSE(stored.empty());
    CHECK(std::get<llm::TextBlock>(stored.front().message.content.front()).text ==
          "one more thing");
}

TEST_CASE("a member the index thought open, refused on attach, degrades to its stored view",
          "[app_state][unit][resume]") {
    UnitFixture unit("first reply");
    AppState& app = *unit.app;
    const auto child = unit.fixture.db->CreateSession(
        "child", (unit.fixture.dir / "work").string(), "main", std::nullopt,
        minimal::testing::ChildOf(unit.parent_sid));
    // Stale word that it runs (it ended before the attach).
    auto row = unit.fixture.client->GetSession(child.session_id).summary;
    row.set_live_state(v1::SESSION_LIVE_STATE_RUNNING);
    app.NoteListed(row, app.ListingStamp());
    REQUIRE(app.SelectMember(unit.parent_tab, child.session_id));
    // The attach goes out on the RPC worker...
    const auto deadline = std::chrono::steady_clock::now() + kWaitTimeout;
    while (app.RpcQueueBusy() && std::chrono::steady_clock::now() < deadline) {
        std::this_thread::sleep_for(5ms);
    }
    // ...and the refusal arrives as the stream's close: no error, no stream
    // -- the transcript view.
    CHECK(WaitFor(app, unit.parent_tab, [&](const AppState::TabSnapshot& t) {
        return t.session_id == child.session_id && !t.has_session &&
               app.AttachedSlotCount() == 1;
    }));
    CHECK(TabSnap(app, unit.parent_tab)->state != SessionStateKind::Error);
    // A message there resumes it in place.
    app.SubmitChatTurn(unit.parent_tab, "one more thing");
    CHECK(WaitFor(app, unit.parent_tab, [](const AppState::TabSnapshot& t) { return t.has_session; }));
}

TEST_CASE("the picker opens a stored run into its launcher's open tab",
          "[app_state][resume][picker][unit]") {
    UnitFixture unit("first reply");
    AppState& app = *unit.app;
    const auto child = unit.fixture.db->CreateSession(
        "child", (unit.fixture.dir / "work").string(), "main", std::nullopt,
        minimal::testing::ChildOf(unit.parent_sid));
    client::PickerController picker({*unit.fixture.client, app, [] { return std::string(); },
                                     [](const std::string&) { return false; }});
    picker.OpenSession(child.session_id, /*is_live=*/true);   // the listing's is_live was stale
    CHECK(WaitFor(app, unit.parent_tab, [&](const AppState::TabSnapshot& t) {
        return t.session_id == child.session_id && t.is_focused;
    }));
    CHECK(app.GetAllTabs().size() == 1);
}

TEST_CASE("the watch adds a member no stream of ours announced",
          "[app_state][unit][watch]") {
    // A run launched under a member this client holds no stream to: only the
    // unit's status watch says it is there.
    ClientFixture fixture;
    fixture.attach_guard = std::chrono::minutes(5);
    fixture.Script("hi");
    fixture.Start();
    const auto root = fixture.client->CreateSession(fixture.Options("root"));
    REQUIRE(root.status.ok());
    const std::string work = (fixture.dir / "work").string();
    const auto make_live = [&](const session::SessionSummary& row, const std::string& parent) {
        agent::SessionParams params;
        params.session_id = row.session_id;
        params.launched_by_session_id = parent;
        params.root_session_id = row.root_session_id.value_or("");
        params.depth = row.depth;
        params.agent_preset = "main";
        params.project_root = fixture.dir / "work";
        return fixture.sessions->Create(std::move(params));
    };
    const auto sub = fixture.db->CreateSession("sub", work, "main", std::nullopt,
                                               minimal::testing::ChildOf(root.session_id));
    REQUIRE(make_live(sub, root.session_id) != nullptr);

    AppState app(fixture.client);
    const auto tab = app.AttachSessionGroup(root.session_id, "");
    REQUIRE_FALSE(tab.empty());
    REQUIRE(MemberIds(app, tab).size() == 2);

    const auto grand = fixture.db->CreateSession("grand", work, "main", std::nullopt,
                                                 minimal::testing::ChildOf(sub.session_id));
    REQUIRE(make_live(grand, sub.session_id) != nullptr);
    CHECK(WaitFor(app, tab, [&](const AppState::TabSnapshot& t) {
        return t.members.size() == 3 && t.members[2].session_id == grand.session_id &&
               t.members[2].level == 2;
    }));
    CHECK(app.AttachedSlotCount() == 1);   // still the root's alone
}

TEST_CASE("a stored unit's tab knows its ended members when it opens",
          "[app_state][unit][resume]") {
    // The unit as a server restart leaves it: nothing live, the root and
    // every session under it stored. Resumed, its tab must count, step to and
    // open them -- none will launch again to announce itself.
    ClientFixture fixture;
    fixture.Script("hi");
    fixture.Start();
    const std::string work = (fixture.dir / "work").string();
    const auto root = fixture.db->CreateSession("root", work, "main");
    std::set<std::string> expected{root.session_id};
    std::string first_child;
    for (int i = 0; i < 3; ++i) {
        const auto child = fixture.db->CreateSession("child " + std::to_string(i), work, "main",
                                                     std::nullopt,
                                                     minimal::testing::ChildOf(root.session_id));
        expected.insert(child.session_id);
        if (first_child.empty()) first_child = child.session_id;
    }
    const auto grand = fixture.db->CreateSession("grand", work, "main", std::nullopt,
                                                 minimal::testing::ChildOf(first_child));
    expected.insert(grand.session_id);

    AppState app(fixture.client);
    const auto tab = app.ResumeTab(root.session_id);
    REQUIRE_FALSE(tab.empty());
    const auto ids = MemberIds(app, tab);
    CHECK(std::set<std::string>(ids.begin(), ids.end()) == expected);
    REQUIRE(ids.size() == expected.size());
    CHECK(ids.front() == root.session_id);
    const auto snap = TabSnap(app, tab);
    REQUIRE(snap.has_value());
    // Steppable: down from the root lands on a child.
    CHECK_FALSE(client::MemberMoveTarget(snap->members, root.session_id,
                                         client::MemberMove::kFirstChild)
                    .empty());
    // Openable: shown as its stored transcript, not attached.
    REQUIRE(app.SelectMember(tab, grand.session_id));
    CHECK(SessionIdOf(app, tab) == grand.session_id);
    CHECK(app.AttachedSlotCount() <= 1);   // the root's, once its resume lands
    // Once the root's resume lands (and its unit's watch, which knows none of
    // the ended ones, starts), they are members still.
    CHECK(WaitFor(app, tab, [&](const AppState::TabSnapshot& t) {
        return !t.members.empty() && t.members.front().attached;
    }));
    CHECK(MemberIds(app, tab).size() == expected.size());
}

TEST_CASE("a stored run group's tab keeps its ended members past the watch's snapshot",
          "[app_state][unit]") {
    ClientFixture fixture;
    fixture.attach_guard = std::chrono::minutes(5);   // the live member is never attached
    fixture.Script("hi");
    fixture.Start();
    const std::string work = (fixture.dir / "work").string();
    session::NewGroup spec;
    spec.name = "review";
    spec.project_root = work;
    spec.tool = "test";
    const auto group = fixture.db->CreateGroup(spec);
    session::SessionLinks in_group;
    in_group.group_id = group.group_id;
    const auto m1 = fixture.db->CreateSession("m1", work, "main", std::nullopt, in_group);
    const auto m2 = fixture.db->CreateSession("m2", work, "main", std::nullopt, in_group);

    AppState app(fixture.client);
    const auto tab = app.OpenGroup(group.group_id);
    REQUIRE_FALSE(tab.empty());
    const auto ids = MemberIds(app, tab);
    CHECK(std::set<std::string>(ids.begin(), ids.end()) ==
          std::set<std::string>{m1.session_id, m2.session_id});

    // A member that goes live is the watch's news; on its stream, after the
    // snapshot that knew neither stored member.
    const auto m3 = fixture.db->CreateSession("m3", work, "main", std::nullopt, in_group);
    agent::SessionParams params;
    params.session_id = m3.session_id;
    params.group_id = group.group_id;
    params.agent_preset = "main";
    params.project_root = fixture.dir / "work";
    REQUIRE(fixture.sessions->Create(std::move(params)) != nullptr);
    REQUIRE(WaitFor(app, tab, [&](const AppState::TabSnapshot& t) {
        return std::any_of(t.members.begin(), t.members.end(), [&](const auto& row) {
            return row.session_id == m3.session_id && row.state != client::MemberState::kGone;
        });
    }));
    const auto after = MemberIds(app, tab);
    CHECK(std::set<std::string>(after.begin(), after.end()) ==
          std::set<std::string>{m1.session_id, m2.session_id, m3.session_id});
}

TEST_CASE("a group opened on a member past the listing's cap shows that member",
          "[app_state][unit]") {
    // The listing keeps the most recently active members; the one picked
    // from the picker may be older than all of them.
    ClientFixture fixture;
    fixture.Script("hi");
    fixture.Start();
    const std::string work = (fixture.dir / "work").string();
    session::NewGroup spec;
    spec.name = "sweep";
    spec.project_root = work;
    spec.tool = "test";
    const auto group = fixture.db->CreateGroup(spec);
    session::SessionLinks in_group;
    in_group.group_id = group.group_id;
    const auto oldest = fixture.db->CreateSession("oldest", work, "main", std::nullopt, in_group);
    // Every later member strictly newer than it (the store's clock is ms).
    const auto ms = [] {
        return std::chrono::duration_cast<std::chrono::milliseconds>(
                   std::chrono::system_clock::now().time_since_epoch())
            .count();
    };
    for (const auto start = ms(); ms() <= start + 1;) std::this_thread::yield();
    for (std::size_t i = 0; i < client::kUnitListingMaxMembers + 4; ++i) {
        fixture.db->CreateSession("m" + std::to_string(i), work, "main", std::nullopt, in_group);
    }

    AppState app(fixture.client);
    const auto tab = app.OpenGroup(group.group_id, oldest.session_id);
    REQUIRE_FALSE(tab.empty());
    CHECK(SessionIdOf(app, tab) == oldest.session_id);
}

TEST_CASE("a member that waits is attached and its question reaches the unit's tab, marked; "
          "a batch answers several",
          "[app_state][unit][prompts]") {
    // Two runs under the parent, nobody attached to them. Each parks on an
    // ask: the unit's status watch says WAITING, the client attaches the
    // run, the prompt replays into its slot, and the PARENT's tab gathers it
    // -- marked as the run's, with where it sits. Two at once are answered
    // as one batch: one allowed, one denied.
    ClientFixture fixture;
    fixture.attach_guard = std::chrono::minutes(5);
    fixture.tools.Register(std::make_unique<testing::FakeTool>("bash", "ran it"));
    fixture.ScriptSteps({testing::TextResponse("hi"),
                         testing::ToolUseResponse("call-1", "bash", {{"command", "make"}}),
                         testing::ToolUseResponse("call-2", "bash", {{"command", "ls"}}),
                         testing::TextResponse("first done"), testing::TextResponse("second done")});
    fixture.Start();
    AppState app(fixture.client);
    const auto tab = app.OpenTab(fixture.Options("parent"));
    app.SubmitChatTurn(tab, "hi");
    // The parent's turn ENDED, not merely Idle: a tab reads Idle from the
    // moment its session exists, while the turn still waits behind the
    // attach. Every session here draws on one scripted provider, so a parent
    // turn still to come would take a run's step -- its tool call -- and the
    // parent would be the one asking.
    REQUIRE(WaitFor(app, tab, [](const AppState::TabSnapshot& t) {
        return t.has_session && t.state == SessionStateKind::Idle && t.turns_ended >= 1;
    }));
    const std::string parent = SessionIdOf(app, tab);
    const auto run = [&](const std::string& name) {
        const auto row = fixture.db->CreateSession(name, (fixture.dir / "work").string(), "main",
                                                   std::nullopt,
                                                   minimal::testing::ChildOf(parent));
        agent::SessionParams params;
        params.session_id = row.session_id;
        params.name = name;
        params.launched_by_session_id = parent;
        params.root_session_id = row.root_session_id.value_or("");
        params.depth = row.depth;
        params.agent_preset = "main";
        params.project_root = fixture.dir / "work";
        REQUIRE(fixture.sessions->Create(std::move(params)) != nullptr);
        app.OnSessionLaunched(Launch(row.session_id, parent, false, name));
        return row.session_id;
    };
    const std::string first = run("find callers");
    const std::string second = run("read docs");
    REQUIRE(app.AttachedSlotCount() == 1);   // the root's alone, so far

    // Every read, not only the last: a question is never seen without its
    // asker. A member's first attach gets its parked question ahead of the
    // metadata naming its preset; the watch that attached it had named it.
    // A guard on what the polls happen to see, not a proof of the window --
    // the rebuild once a late name lands has its own unit test.
    std::set<std::string> unnamed;
    const auto prompts_now = [&] {
        auto prompts = app.UnitPrompts(tab);
        for (const auto& prompt : prompts) {
            if (prompt.asker.empty()) unnamed.insert(prompt.key());
        }
        return prompts;
    };
    const auto wait_prompts = [&](std::size_t count) {
        const auto deadline = std::chrono::steady_clock::now() + kWaitTimeout;
        while (std::chrono::steady_clock::now() < deadline) {
            if (prompts_now().size() == count) return true;
            std::this_thread::sleep_for(5ms);
        }
        return false;
    };

    // One at a time, so the shared script hands each its own call.
    REQUIRE(fixture.sessions->Find(first)->SubmitTurn("go"));
    REQUIRE(wait_prompts(1));
    auto prompts = prompts_now();
    CHECK(prompts[0].session_id == first);
    CHECK_FALSE(prompts[0].shown);   // the chat shows the parent
    CHECK(prompts[0].asker == "main");
    REQUIRE(prompts[0].path.size() == 2);
    CHECK(prompts[0].path[0].session_id == parent);
    CHECK(prompts[0].path[1].session_id == first);
    CHECK(prompts[0].path[1].title == "find callers");
    CHECK(std::holds_alternative<client::PendingPermission>(prompts[0].request));
    CHECK(app.AttachedSlotCount() == 2);   // attached for its question
    CHECK(WaitFor(app, tab, [](const AppState::TabSnapshot& t) { return t.attention_glyph == '!'; }));
    // The chat still shows the parent: no focus steal.
    CHECK(SessionIdOf(app, tab) == parent);

    REQUIRE(fixture.sessions->Find(second)->SubmitTurn("go"));
    REQUIRE(wait_prompts(2));
    prompts = prompts_now();
    CHECK(prompts[0].session_id == first);    // oldest first
    CHECK(prompts[1].session_id == second);
    CHECK(prompts[1].asker == "main");
    CHECK(prompts[0].arrival < prompts[1].arrival);

    // Shown, a member's own question is no longer marked as another's: its
    // modal's key moves with that, so it is rebuilt marked as it now is --
    // and moves back when the parent is shown again.
    const auto key_of = [&](const std::string& session) {
        for (const auto& prompt : prompts_now()) {
            if (prompt.session_id == session) return client::PromptUiKey(prompt);
        }
        return std::string{};
    };
    const std::string built_for = key_of(second);
    REQUIRE(app.SelectMember(tab, second));
    for (const auto& prompt : prompts_now()) {
        CHECK(prompt.shown == (prompt.session_id == second));
        CHECK(client::OriginOf(prompt).elsewhere == (prompt.session_id != second));
    }
    CHECK(key_of(second) != built_for);
    REQUIRE(app.SelectMember(tab, parent));
    CHECK(key_of(second) == built_for);

    // ONE batch for both: the first allowed, the second denied.
    client::PermissionBatch batch;
    for (const auto& prompt : prompts) batch.items.emplace(prompt.key(), prompt);
    const client::PermissionSend send = [&app](const std::string& session_id,
                                               const client::PendingPermission& request,
                                               const client::plugins::PromptReply& reply) {
        return client::AnswerPermissionFromReply(app, session_id, request, reply);
    };
    nlohmann::json answers = nlohmann::json::array();
    // Each member numbers its own requests: the two may share an id, and
    // the batch tells them apart by member.
    answers.push_back({{"id", prompts[0].key()}, {"decision", "allow"}});
    answers.push_back({{"id", prompts[1].key()}, {"decision", "deny"}});
    CHECK_FALSE(client::ApplyPermissionBatchReply(
        send, batch, {v1::PROMPT_OUTCOME_ANSWERED, {{"answers", answers}}}));
    CHECK(batch.answered.size() == 2);
    CHECK(wait_prompts(0));
    CHECK(unnamed.empty());   // over every read above
    // Both turns go on to their ends: nothing in the unit waits or runs.
    CHECK(WaitFor(app, tab, [](const AppState::TabSnapshot& t) {
        return t.members.size() == 3 && t.members_waiting == 0 && t.members_running == 0 &&
               t.attention_glyph == '\0';
    }));
}

namespace {

// The prompt layer over a live unit: a parent tab whose runs each park on a
// permission, and the TUI's maintenance pass (TabMaintenance) drawing the
// focused tab's questions with the bundled consent-prompts renderers into
// the host's permission slot.
struct PromptLayerFixture {
    // `commands`: the bash call each run asks for, in the order the runs ask.
    explicit PromptLayerFixture(const std::vector<std::string>& commands) {
        fixture.attach_guard = std::chrono::minutes(5);
        fixture.tools.Register(std::make_unique<testing::FakeTool>("bash", "ran it"));
        // The parent's reply, then each run's call in the order the runs
        // are asked to go, then a closing reply for every run.
        std::vector<llm::ChatResponse> steps = {testing::TextResponse("hi")};
        for (std::size_t i = 0; i < commands.size(); ++i) {
            steps.push_back(testing::ToolUseResponse("call-" + std::to_string(i), "bash",
                                                     {{"command", commands[i]}}));
        }
        for (std::size_t i = 0; i < commands.size(); ++i) {
            steps.push_back(testing::TextResponse("done"));
        }
        fixture.ScriptSteps(steps);
        fixture.Start();
        app = std::make_unique<AppState>(fixture.client);
        tab = app->OpenTab(fixture.Options("parent"));
        app->SubmitChatTurn(tab, "hi");
        REQUIRE(WaitFor(*app, tab, [](const AppState::TabSnapshot& t) {
            return t.has_session && t.state == SessionStateKind::Idle && t.turns_ended >= 1;
        }));
        parent = SessionIdOf(*app, tab);
        for (auto& renderer :
             minimal::client::consent_prompts::MakeRenderers(&minimal_test::CoreWidgetKit())) {
            prompt_registry.Register(std::move(renderer));
        }
        maintenance = std::make_unique<minimal::client::TabMaintenance>(
            minimal::client::TabMaintenance::Dependencies{
                .app = *app,
                .view_registry = views,
                .plugin_views = plugin_views,
                .plugin_modal_child = plugin_modal_child,
                .show_plugin_modal = show_plugin_modal,
                .drain_loop_work = {},
                .tab_ui = tab_ui,
                .theme = theme,
                .prompt_registry = prompt_registry,
                .permission_child = permission_child,
                .show_permission = show_permission,
                .confirmation_child = confirmation_child,
                .show_confirmation = show_confirmation,
                .prompt_child = prompt_child,
                .show_prompt = show_prompt,
                .make_chat_pane = [](const std::string&) { return nullptr; },
                .forget_view = {}});
    }

    // A run under the parent that asks for its bash call: the next one the
    // script hands out. One at a time, so each takes its own.
    std::string Ask(const std::string& name) {
        const auto row = fixture.db->CreateSession(name, (fixture.dir / "work").string(), "main",
                                                   std::nullopt, minimal::testing::ChildOf(parent));
        agent::SessionParams params;
        params.session_id = row.session_id;
        params.name = name;
        params.launched_by_session_id = parent;
        params.root_session_id = row.root_session_id.value_or("");
        params.depth = row.depth;
        params.agent_preset = "main";
        params.project_root = fixture.dir / "work";
        REQUIRE(fixture.sessions->Create(std::move(params)) != nullptr);
        app->OnSessionLaunched(Launch(row.session_id, parent, false, name));
        const std::size_t before = app->UnitPrompts(tab).size();
        REQUIRE(fixture.sessions->Find(row.session_id)->SubmitTurn("go"));
        REQUIRE(WaitPrompts(before + 1));
        return row.session_id;
    }

    bool WaitPrompts(std::size_t count) {
        const auto deadline = std::chrono::steady_clock::now() + kWaitTimeout;
        while (std::chrono::steady_clock::now() < deadline) {
            if (app->UnitPrompts(tab).size() == count) return true;
            std::this_thread::sleep_for(5ms);
        }
        return false;
    }

    // The maintenance passes the TUI runs, one per change: several, so a
    // decision one pass leaves for the next is taken too. (A pass runs only
    // on a change; each round makes one.)
    void Passes(int count = 4) {
        for (int i = 0; i < count; ++i) {
            app->SetFollow(app->Follow());
            maintenance->Run();
        }
    }

    // What the permission slot shows ("" nothing).
    std::string Shown() const {
        if (!show_permission || *permission_child == nullptr) return "";
        return minimal::testing::RenderFrame(*permission_child, 100, 60);
    }
    bool Send(const ftxui::Event& event) const {
        return *permission_child != nullptr && (*permission_child)->OnEvent(event);
    }

    ClientFixture fixture;
    std::unique_ptr<AppState> app;
    std::string tab;
    std::string parent;

    minimal::client::plugins::ViewRegistry views;
    std::vector<minimal::client::plugins::PluginViewEntry> plugin_views;
    std::shared_ptr<ftxui::Component> plugin_modal_child = std::make_shared<ftxui::Component>();
    bool show_plugin_modal = false;
    std::map<std::string, minimal::client::TabUi> tab_ui;
    const minimal::client::Theme theme = minimal::client::Theme::Parse(
        R"({"name":"test","colors":{}})", minimal::client::ColorDepth::Truecolor);
    minimal::client::plugins::PromptRendererRegistry prompt_registry;
    std::shared_ptr<ftxui::Component> permission_child = std::make_shared<ftxui::Component>();
    bool show_permission = false;
    std::shared_ptr<ftxui::Component> confirmation_child = std::make_shared<ftxui::Component>();
    bool show_confirmation = false;
    std::shared_ptr<ftxui::Component> prompt_child = std::make_shared<ftxui::Component>();
    bool show_prompt = false;
    std::unique_ptr<minimal::client::TabMaintenance> maintenance;
};

// Whether `frame` shows run `name`'s question (marked as that run's).
bool Lists(const std::string& frame, const std::string& name) {
    return frame.find("\"" + name + "\"") != std::string::npos;
}

}  // namespace

TEST_CASE("an item opened from a batch stays open when the batch is rebuilt; a new batch asks "
          "the rest",
          "[app_state][unit][prompts][batch]") {
    // The opened item lived on the batch. A batch falls when a new request
    // arrives: the pass that cleared it showed the opened item, and the
    // next built a new batch over every waiting permission -- the opened
    // one with them, its prompt swapped for a list asking it again.
    PromptLayerFixture layer({"make", "ls", "pwd", "date"});
    layer.Ask("first");
    layer.Ask("second");
    layer.Ask("third");
    layer.Passes();
    std::string frame = layer.Shown();
    INFO(frame);
    REQUIRE(frame.find("3 of 3 waiting") != std::string::npos);

    // Open the second item: its own prompt.
    REQUIRE(layer.Send(ftxui::Event::ArrowDown));   // arms; onto the second
    REQUIRE(layer.Send(ftxui::Event::Return));      // open
    layer.Passes();
    frame = layer.Shown();
    INFO(frame);
    REQUIRE(frame.find("waiting --") == std::string::npos);
    REQUIRE(Lists(frame, "second"));

    // A new request: the batch no longer holds every waiting one.
    layer.Ask("fourth");
    layer.Passes();
    frame = layer.Shown();
    INFO(frame);
    CHECK(frame.find("waiting --") == std::string::npos);
    CHECK(Lists(frame, "second"));

    // Answered (deny), the opened item goes; the rest are one new batch.
    REQUIRE(layer.Send(ftxui::Event::ArrowDown));   // arms; onto deny
    REQUIRE(layer.Send(ftxui::Event::Return));
    REQUIRE(layer.WaitPrompts(3));
    layer.Passes();
    frame = layer.Shown();
    INFO(frame);
    CHECK(frame.find("3 of 3 waiting") != std::string::npos);
    CHECK(Lists(frame, "first"));
    CHECK(Lists(frame, "third"));
    CHECK(Lists(frame, "fourth"));
    CHECK_FALSE(Lists(frame, "second"));
}

TEST_CASE("CloseTab removes the tab and reassigns focus", "[app_state]") {
    ClientFixture fixture;
    fixture.Script("hi");
    fixture.Start();

    AppState app(fixture.client);
    const auto tab_a = app.OpenTab(fixture.Options("a"));
    const auto tab_b = app.OpenTab(fixture.Options("b"));
    REQUIRE_FALSE(tab_a.empty());
    REQUIRE_FALSE(tab_b.empty());
    app.SetFocusedTab(tab_b);

    app.CloseTab(tab_b);
    REQUIRE_FALSE(app.HasTab(tab_b));
    auto tabs = app.GetAllTabs();
    REQUIRE(tabs.size() == 1);
    CHECK(tabs[0].tab_id == tab_a);
    CHECK(tabs[0].is_focused);   // closing the focused tab reassigns focus
}

// Regression: CloseTab used to jump focus to tabs_.back() unconditionally,
// regardless of which tab actually closed -- closing tab 2 of 4 landed
// focus on tab 4, not on either of tab 2's real neighbors. Four tabs so
// "the tab that shifted into the closed slot" (b's neighbor, c) and
// "tabs_.back()" (d) are DIFFERENT tabs -- with only 3 tabs the two rules
// coincide and this could not have caught the bug.
TEST_CASE("CloseTab on a MIDDLE tab focuses its neighbor, not tabs_.back()",
         "[app_state][regression]") {
    ClientFixture fixture;
    fixture.Script("hi");
    fixture.Start();

    AppState app(fixture.client);
    const auto tab_a = app.OpenTab(fixture.Options("a"));
    const auto tab_b = app.OpenTab(fixture.Options("b"));
    const auto tab_c = app.OpenTab(fixture.Options("c"));
    const auto tab_d = app.OpenTab(fixture.Options("d"));
    REQUIRE_FALSE(tab_a.empty());
    REQUIRE_FALSE(tab_b.empty());
    REQUIRE_FALSE(tab_c.empty());
    REQUIRE_FALSE(tab_d.empty());
    app.SetFocusedTab(tab_b);

    app.CloseTab(tab_b);   // the middle tab, focused
    REQUIRE_FALSE(app.HasTab(tab_b));
    auto tabs = app.GetAllTabs();
    REQUIRE(tabs.size() == 3);
    CHECK(tabs[0].tab_id == tab_a);
    CHECK(tabs[1].tab_id == tab_c);
    CHECK(tabs[2].tab_id == tab_d);
    CHECK(tabs[1].is_focused);      // c: the tab that shifted into b's slot
    CHECK_FALSE(tabs[2].is_focused);   // NOT d (tabs_.back()) -- the pre-fix bug
}

// The other half of the fix: closing the LAST tab has no "next" neighbor
// (erase() returns end()), so focus must fall back to the new last tab --
// the PREVIOUS one -- rather than leaving focused_id_ dangling on the
// just-closed id.
TEST_CASE("CloseTab on the LAST tab falls back to the new last tab",
         "[app_state][regression]") {
    ClientFixture fixture;
    fixture.Script("hi");
    fixture.Start();

    AppState app(fixture.client);
    const auto tab_a = app.OpenTab(fixture.Options("a"));
    const auto tab_b = app.OpenTab(fixture.Options("b"));
    const auto tab_c = app.OpenTab(fixture.Options("c"));
    REQUIRE_FALSE(tab_a.empty());
    REQUIRE_FALSE(tab_b.empty());
    REQUIRE_FALSE(tab_c.empty());
    app.SetFocusedTab(tab_c);

    app.CloseTab(tab_c);   // the last tab, focused -- erase() returns end()
    REQUIRE_FALSE(app.HasTab(tab_c));
    auto tabs = app.GetAllTabs();
    REQUIRE(tabs.size() == 2);
    CHECK(tabs[1].tab_id == tab_b);
    CHECK(tabs[1].is_focused);
}

TEST_CASE("SessionClient::GetMessages feeds ApplyScrollbackPage with real wire data",
          "[app_state][scrollback]") {
    // Proves the client's GetMessages wrapper and SessionState::ApplyScrollbackPage
    // agree on the wire format -- mirrors "a turn is durable and pages back through
    // GetMessages" (session_service_test.cpp), but driven from the client side.
    ClientFixture fixture;
    fixture.Script("hello from the model");
    fixture.Start();

    const auto created = fixture.client->CreateSession(fixture.Options("durable"));
    REQUIRE(created.status.ok());

    const auto turn_status = fixture.client->RunTurn(
        created.session_id, "hi", [](const v1::ServerEvent&) { return true; });
    REQUIRE(turn_status.ok());

    const auto page = fixture.client->GetMessages(created.session_id, std::nullopt, 10);
    REQUIRE(page.status.ok());
    REQUIRE_FALSE(page.response.messages().empty());

    SessionState state(created.session_id);
    state.ApplyScrollbackPage(page.response);
    auto snap = state.TakeSnapshot();
    CHECK(snap.scrollback_page->size() == static_cast<size_t>(page.response.messages_size()));
    CHECK(snap.last_loaded_seq == page.response.messages(page.response.messages_size() - 1).seq());
}

// Polls a tab's DEEP snapshot until `pred` is true or the deadline trips (the
// pending-modal data rides GetDetails, not the light tab list). GetDetails is
// TAB-keyed (a sessionless tab has no session id to key by).
template <typename Pred>
bool WaitForDetails(AppState& app, const std::string& tab_id, Pred pred,
                    std::chrono::milliseconds timeout = kWaitTimeout) {
    const auto deadline = std::chrono::steady_clock::now() + timeout;
    while (std::chrono::steady_clock::now() < deadline) {
        if (pred(app.GetDetails(tab_id))) return true;
        std::this_thread::sleep_for(5ms);
    }
    return false;
}

// Waits until the tab has actually ATTACHED -- the server emits its metadata
// event to the new subscriber immediately on attach, so a non-empty
// agent_preset proves the naming event won its race against thread startup.
// Anything that terminates the session server-side MUST wait for this first:
// terminating a session the stream never attached to answers the bidi with
// NOT_FOUND, which is the attach-refusal path, not a clean end.
bool WaitForAttached(AppState& app, const std::string& tab_id,
                     std::chrono::milliseconds timeout = kWaitTimeout) {
    return WaitForDetails(app, tab_id, [](const SessionState::Snapshot& s) {
        return !s.agent_preset.empty();
    }, timeout);
}

TEST_CASE("a session terminated server-side (not via CloseTab) reaches Done",
          "[app_state]") {
    // OnSessionEnded matters precisely when the tab is still present but its
    // session ended on its own -- the real-world case is a subagent finishing
    // while its tab stays open for the user to review (see ARCHITECTURE.md,
    // "Done | subagent session stopped"). CloseTab erases the tab entry itself,
    // so it can never observe this transition; this test terminates the session
    // out from under a still-registered tab instead, standing in for that case.
    ClientFixture fixture;
    fixture.Script("hi");
    fixture.Start();

    AppState app(fixture.client);
    const auto tab = app.OpenTab(fixture.Options("solo"));
    REQUIRE_FALSE(tab.empty());
    REQUIRE(app.HasTab(tab));

    app.SubmitChatTurn(tab, "hi");
    REQUIRE(WaitForSession(app, tab));
    REQUIRE(WaitForAttached(app, tab));
    fixture.sessions->Terminate(SessionIdOf(app, tab));   // server-side; the tab is untouched

    // The wire SessionEndedEvent (published before the server closes the
    // subscriber queues) routes to OnSessionEnded -- the stream itself stays
    // open, so the tab must not depend on a stream close to reach Done.
    REQUIRE(WaitFor(app, tab, [](const AppState::TabSnapshot& t) {
        return t.state == SessionStateKind::Done;
    }));
    CHECK(app.HasTab(tab));   // the tab itself is never removed automatically

    // A message into the ended session is refused, said, and leaves it Done:
    // it used to flip the tab to Error, read as a failure a retry could fix.
    app.SubmitChatTurn(tab, "anyone there?");
    const auto details = app.GetDetails(tab);
    CHECK(details.state == SessionStateKind::Done);
    REQUIRE(details.persistent_notice.has_value());
    CHECK(details.persistent_notice->message.find("has ended") != std::string::npos);
}

TEST_CASE("EndTabSessions TERMINATE destroys the session server-side", "[app_state]") {
    // The close confirmation's "close anyway": the ONLY client path that
    // ends a session on the wire (EndSession{TERMINATE}). The stream ends,
    // the live session is torn down with everything in flight -- unlike
    // CloseTab's bare drop, which the server reads as a DETACH.
    ClientFixture fixture;
    fixture.Script("hi");
    fixture.Start();

    AppState app(fixture.client);
    const auto tab = app.OpenTab(fixture.Options("kill-me"));
    REQUIRE_FALSE(tab.empty());
    app.SubmitChatTurn(tab, "hi");
    REQUIRE(WaitForSession(app, tab));
    REQUIRE(WaitForAttached(app, tab));
    const auto sid = SessionIdOf(app, tab);

    app.EndTabSessions({tab}, minimal::client::EndSessionMode::kTerminate);
    const auto deadline = std::chrono::steady_clock::now() + 5s;
    while (fixture.sessions->Find(sid) != nullptr &&
           std::chrono::steady_clock::now() < deadline) {
        std::this_thread::sleep_for(10ms);
    }
    CHECK(fixture.sessions->Find(sid) == nullptr);
}

TEST_CASE("EndTabSessions DETACH leaves the session running and the tab closable",
          "[app_state]") {
    // The close confirmation's "detach" and /detach-session: the stream ends
    // with an explicit EndSession{DETACH}; the session keeps running
    // server-side (reattachable while it lives), and the tab erase that
    // follows lands on the already-latched stream as a no-op.
    ClientFixture fixture;
    fixture.Script("hi");
    fixture.Start();

    AppState app(fixture.client);
    const auto tab = app.OpenTab(fixture.Options("detach-me"));
    REQUIRE_FALSE(tab.empty());
    app.SubmitChatTurn(tab, "hi");
    REQUIRE(WaitForSession(app, tab));
    REQUIRE(WaitForAttached(app, tab));
    const auto sid = SessionIdOf(app, tab);

    app.EndTabSessions({tab}, minimal::client::EndSessionMode::kDetach);
    app.CloseTab(tab);   // erases the tab; the detached stream is already ended
    REQUIRE_FALSE(app.HasTab(tab));

    const auto deadline = std::chrono::steady_clock::now() + 1s;
    while (std::chrono::steady_clock::now() < deadline) {
        // Give the server's read loop a moment to observe the DETACH -- the
        // assertion is that it NEVER erases the session for one.
        if (fixture.sessions->Find(sid) == nullptr) break;
        std::this_thread::sleep_for(10ms);
    }
    REQUIRE(fixture.sessions->Find(sid) != nullptr);
    CHECK_FALSE(fixture.sessions->Find(sid)->terminated());
}

// Track R1b-4: DispatchToTab used
// to grab a RAW SessionState* under the lock and use it after releasing it.
// CloseTab erases the TabEntry -- dropping the map's shared_ptr -- and only
// then joins the reader thread, so a dispatch in flight at that moment was a
// use-after-free on every tab closed during a live turn. The owning shared_ptr
// copy makes this structurally safe; with the raw pointer restored, this test
// is an ASan finding (run under the asan preset -- the window is real, not
// theoretical: the turn's stream events are arriving while the erase lands).
TEST_CASE("INVARIANT: closing a tab while its turn streams cannot use-after-free "
          "the dispatched state",
          "[app_state][invariant]") {
    ClientFixture fixture;
    fixture.Script("hi");
    fixture.Start();

    AppState app(fixture.client);
    for (int i = 0; i < 8; ++i) {
        const auto tab = app.OpenTab(fixture.Options("close-race-" + std::to_string(i)));
        REQUIRE_FALSE(tab.empty());
        app.SubmitChatTurn(tab, "hi");   // stream events flowing on the reader thread
        app.CloseTab(tab);               // erase + join while dispatch/ensure in flight
        REQUIRE_FALSE(app.HasTab(tab));
    }
    CHECK(app.GetAllTabs().empty());
}

// ---------------------------------------------------------------------------
// The interactive verbs: interrupt (SendCancel) and the wire confirmation
// answer. Both round-trip over a real socket through the real dispatch path
// the TUI uses -- the client-side half of session_service_test's coverage.
// ---------------------------------------------------------------------------

TEST_CASE("SendCancel ends a busy turn and the session stays usable", "[app_state][cancel]") {
    // An Ask-gated tool parks the turn at a deterministic point (the same
    // rendezvous session_service_test uses); the cancel instead of an answer.
    // No permission rule governs the fake bash here, so it asks.
    ClientFixture fixture;
    fixture.tools.Register(
        std::make_unique<testing::FakeTool>("bash", "ran it"));
    fixture.ScriptSteps({testing::ToolUseResponse("call-1", "bash", {{"command", "make"}}),
                         testing::TextResponse("second turn finished")});
    fixture.Start();

    AppState app(fixture.client);
    const auto tab = app.OpenTab(fixture.Options("cancel-me"));
    REQUIRE_FALSE(tab.empty());

    app.SubmitChatTurn(tab, "build it");
    REQUIRE(WaitForDetails(app, tab,
                           [](const SessionState::Snapshot& s) {
                               return s.pending_permission.has_value();
                           }));
    CHECK(app.GetDetails(tab).state == SessionStateKind::Waiting);

    // THE VERB: the server ends the turn with STOP_REASON_CANCELLED and
    // answers the parked prompt with a denial (pending.CancelAll). Before
    // this was wired the TUI had no interrupt at all. SendCancel is
    // SESSION-keyed (a busy tab is necessarily sessioned).
    app.SendCancel(SessionIdOf(app, tab));
    CHECK(WaitFor(app, tab, [](const AppState::TabSnapshot& t) {
        return t.state == SessionStateKind::Idle;
    }));
    CHECK_FALSE(app.GetDetails(tab).cancel_requested);   // retired by the turn end
    CHECK_FALSE(app.GetDetails(tab).pending_permission.has_value());

    // A cancel must not poison the session: turn 2 runs to completion.
    app.SubmitChatTurn(tab, "try again");
    CHECK(WaitFor(app, tab, [](const AppState::TabSnapshot& t) {
        return t.state == SessionStateKind::Idle;
    }));
}

TEST_CASE("a wire confirmation is answered and unwedges the tab", "[app_state][confirmation]") {
    // /clear asks through the ConfirmationBroker, which BLOCKS the session
    // worker until answered. The TUI's AnswerConfirmation existed and was
    // dead code: nothing rendered the request, so the tab sat in Waiting
    // forever -- a correctness bug, not a missing nicety.
    ClientFixture fixture;
    fixture.Script("hi");
    fixture.Start();

    AppState app(fixture.client);
    const auto tab = app.OpenTab(fixture.Options("confirm-me"));
    REQUIRE_FALSE(tab.empty());

    // SubmitCommand on a sessionless tab runs ConnectSlot first, then the
    // command on the created session -- the same path a sessioned tab takes
    // once the create resolves.
    app.SubmitCommand(tab, "/clear");
    REQUIRE(WaitFor(app, tab, [](const AppState::TabSnapshot& t) {
        return t.state == SessionStateKind::Waiting;
    }));

    const auto pending = app.GetDetails(tab).pending_confirmation;
    REQUIRE(pending.has_value());
    REQUIRE(pending->options.size() == 2);   // the dispatcher's {"Yes", "No"}

    app.AnswerConfirmation(SessionIdOf(app, tab), pending->request_id, "Yes");

    // THE WEDGE FIX: no tool events or message stops follow a command
    // confirmation, so the state must re-derive at the answer -- not sit in
    // Waiting until some unrelated event happens to arrive.
    CHECK(WaitFor(app, tab, [](const AppState::TabSnapshot& t) {
        return t.state == SessionStateKind::Idle;
    }));
    // The command actually ran: its result comes back as the notice.
    CHECK(WaitForDetails(app, tab, [](const SessionState::Snapshot& s) {
        return s.latest_notice.has_value();
    }));
}

TEST_CASE("AnswerPermission unwedges the tab immediately, before the tool's own "
          "started event",
          "[app_state][permission]") {
    // Mirrors "a wire confirmation is answered and unwedges the tab": the
    // server collects every permission of a round BEFORE starting any tool,
    // so nothing guarantees a ToolExecutionEvent follows an individual
    // permission answer right away -- AnswerPermission must re-derive
    // state_ itself (OnPendingResolved), the same as AnswerConfirmation and
    // AnswerAsk already did, or the tab stays Waiting (with the attention
    // glyph) for the whole tool run that follows.
    ClientFixture fixture;
    fixture.tools.Register(
        std::make_unique<testing::FakeTool>("bash", "ran it"));
    fixture.ScriptSteps({testing::ToolUseResponse("call-1", "bash", {{"command", "make"}}),
                         testing::TextResponse("done")});
    fixture.Start();

    AppState app(fixture.client);
    const auto tab = app.OpenTab(fixture.Options("permission-me"));
    REQUIRE_FALSE(tab.empty());

    app.SubmitChatTurn(tab, "build it");
    REQUIRE(WaitForDetails(app, tab, [](const SessionState::Snapshot& s) {
        return s.pending_permission.has_value();
    }));
    const auto pending = app.GetDetails(tab).pending_permission;
    REQUIRE(pending.has_value());

    app.AnswerPermission(SessionIdOf(app, tab), pending->request_id,
                         v1::PERMISSION_DECISION_ALLOW, {});

    // THE FIX: state must move off Waiting on the answer itself, not wait
    // for the tool's own started event.
    CHECK(WaitFor(app, tab, [](const AppState::TabSnapshot& t) {
        return t.state != SessionStateKind::Waiting;
    }));
}

TEST_CASE("a permission reply with a mistyped decision denies instead of throwing",
          "[app_state][permission]") {
    // `value("decision", "")` threw type_error on a non-string field, inside
    // the renderer's reply callback: no answer went out and the server
    // worker stayed parked on the request. Anything but a well-formed choice
    // must answer deny.
    ClientFixture fixture;
    auto tool = std::make_unique<testing::FakeTool>("bash", "ran it");
    auto* bash = tool.get();
    fixture.tools.Register(std::move(tool));
    fixture.ScriptSteps({testing::ToolUseResponse("call-1", "bash", {{"command", "make"}}),
                         testing::TextResponse("done")});
    fixture.Start();

    AppState app(fixture.client);
    const auto tab = app.OpenTab(fixture.Options("mistyped"));
    app.SubmitChatTurn(tab, "build it");
    REQUIRE(WaitForDetails(app, tab, [](const SessionState::Snapshot& s) {
        return s.pending_permission.has_value();
    }));
    const auto pending = app.GetDetails(tab).pending_permission;
    REQUIRE(pending.has_value());

    bool sent = false;
    CHECK_NOTHROW(sent = minimal::client::AnswerPermissionFromReply(
                      app, SessionIdOf(app, tab), *pending,
                      client::plugins::PromptReply{v1::PROMPT_OUTCOME_ANSWERED,
                                                   {{"decision", 1}, {"granted_keys", "all"}}}));
    CHECK(sent);
    REQUIRE(WaitForDetails(app, tab, [](const SessionState::Snapshot& s) {
        return !s.turn_in_flight && s.turns_ended >= 1;
    }));
    CHECK(bash->calls.empty());   // denied, not run

    // A confirmation's mistyped choice is "do not proceed" the same way.
    CHECK(minimal::client::ConfirmationChoice(
              {"yes", "no"},
              client::plugins::PromptReply{v1::PROMPT_OUTCOME_ANSWERED, {{"chosen", true}}})
              .empty());
}

// ---------------------------------------------------------------------------
// ResumeTab: the picker's "open a past session" action. The regression this
// covers is THE session-resume bug: the picker used to bare-attach, the
// server answered NOT_FOUND for any stored (non-live) session, and the dead
// stream silently swallowed every prompt and /command -- while the tab still
// RENDERED its history, because scrollback reads the database directly.
// ---------------------------------------------------------------------------

TEST_CASE("ResumeTab revives a stored session and its tab sends again",
          "[app_state][resume]") {
    ClientFixture fixture;
    fixture.ScriptTwo("first reply", "second reply");
    fixture.Start();

    AppState app(fixture.client);
    const auto tab = app.OpenTab(fixture.Options("resume-me"));
    REQUIRE_FALSE(tab.empty());

    // A bare state-Idle wait passes instantly (the tab is Idle BEFORE the
    // turn's first event lands), so turn completion is polled through the
    // transcript itself: the turn is over exactly when its rows are durable.
    // RequestScrollback is SESSION-keyed; GetDetails is TAB-keyed -- hence
    // the pair of ids.
    const auto wait_rows = [&app](const std::string& tab, const std::string& session,
                                  size_t n) {
        const auto deadline = std::chrono::steady_clock::now() + 20s;  // generous: a loaded CI runner took over 5s for the resumed turn
        while (std::chrono::steady_clock::now() < deadline) {
            app.RequestScrollback(session, /*newest=*/true);
            std::this_thread::sleep_for(50ms);
            if (app.GetDetails(tab).scrollback_page->size() >= n) return true;
        }
        return false;
    };

    app.SubmitChatTurn(tab, "first message");
    REQUIRE(WaitForSession(app, tab));
    const auto sid = SessionIdOf(app, tab);
    REQUIRE(wait_rows(tab, sid, 2));   // user + assistant, persisted

    // TERMINATE (not detach): the transcript stays in SQLite, but the LIVE
    // session must be gone -- ResumeSession refuses an already-open session.
    // CloseTab drops the client side; the registry drop is polled.
    app.CloseTab(tab);
    fixture.sessions->Terminate(sid);
    const auto deadline = std::chrono::steady_clock::now() + 20s;
    while (fixture.sessions->Find(sid) != nullptr &&
           std::chrono::steady_clock::now() < deadline) {
        std::this_thread::sleep_for(10ms);
    }
    REQUIRE(fixture.sessions->Find(sid) == nullptr);

    // ResumeTab returns the NEW tab's tab id; the session id underneath is
    // the same stored one.
    const auto resumed = app.ResumeTab(sid);
    REQUIRE_FALSE(resumed.empty());
    REQUIRE(app.HasTab(resumed));
    REQUIRE(SessionIdOf(app, resumed) == sid);
    CHECK(app.GetAllTabs()[0].is_focused);   // the app was empty: focus-if-empty

    // THE BUG: a picked stored session must be LIVE, not a dead tab that
    // renders history but drops input.
    app.SubmitChatTurn(resumed, "second message");
    REQUIRE(wait_rows(resumed, sid, 4));   // the resumed turn completed ON TOP of the stored transcript

    // History intact across the resume: all four rows in order, nothing
    // duplicated or renumbered (the client-side mirror of "a stored session
    // resumes with its history intact", session_service_test.cpp).
    const auto page = fixture.client->GetMessages(sid, std::nullopt, 10);
    REQUIRE(page.status.ok());
    REQUIRE(page.response.messages_size() == 4);
    CHECK(page.response.messages(3).message().content(0).text().text() == "first message");
    CHECK(page.response.messages(2).message().content(0).text().text() == "first reply");
    CHECK(page.response.messages(1).message().content(0).text().text() == "second message");
    CHECK(page.response.messages(0).message().content(0).text().text() == "second reply");
}

TEST_CASE("ForkSession opens the fork as a focused tab and runs the instruction there",
          "[app_state][fork]") {
    ClientFixture fixture;
    fixture.ScriptTwo("first reply", "fork reply");
    fixture.Start();

    AppState app(fixture.client);
    const auto tab = app.OpenTab(fixture.Options("fork-me"));
    app.SubmitChatTurn(tab, "first message");
    REQUIRE(WaitForSession(app, tab));
    const auto sid = SessionIdOf(app, tab);
    const auto wait_messages = [&fixture](const std::string& session, int n) {
        const auto deadline = std::chrono::steady_clock::now() + 5s;
        while (std::chrono::steady_clock::now() < deadline) {
            const auto page = fixture.client->GetMessages(session, std::nullopt, 10);
            if (page.status.ok() && page.response.messages_size() >= n) return true;
            std::this_thread::sleep_for(50ms);
        }
        return false;
    };
    REQUIRE(wait_messages(sid, 2));

    app.ForkSession(tab, sid, "do it differently");

    // The fork lands as a second, focused tab on a NEW session.
    std::string fork_tab, fork_sid;
    const auto deadline = std::chrono::steady_clock::now() + 5s;
    while (fork_tab.empty() && std::chrono::steady_clock::now() < deadline) {
        for (const auto& info : app.GetAllTabs()) {
            if (info.tab_id != tab && info.is_focused && !info.session_id.empty()) {
                fork_tab = info.tab_id;
                fork_sid = info.session_id;
            }
        }
        std::this_thread::sleep_for(10ms);
    }
    REQUIRE_FALSE(fork_tab.empty());
    CHECK(fork_sid != sid);
    // Named after its source ("fork-me"), not after the instruction.
    const auto fork_row = fixture.client->GetSession(fork_sid);
    REQUIRE(fork_row.status.ok());
    CHECK(fork_row.summary.name() == "fork of fork-me");

    // The fork carries the copied turn plus the instruction's own turn; the
    // source is untouched.
    REQUIRE(wait_messages(fork_sid, 4));
    const auto page = fixture.client->GetMessages(fork_sid, std::nullopt, 10);
    REQUIRE(page.response.messages_size() == 4);
    CHECK(page.response.messages(1).message().content(0).text().text() == "do it differently");
    CHECK(page.response.messages(0).message().content(0).text().text() == "fork reply");
    CHECK(fixture.client->GetMessages(sid, std::nullopt, 10).response.messages_size() == 2);
}

TEST_CASE("ForkSession of an unknown session notices on the source tab", "[app_state][fork]") {
    ClientFixture fixture;
    fixture.Script("hi");
    fixture.Start();

    AppState app(fixture.client);
    const auto tab = app.OpenTab(fixture.Options("source"));
    app.ForkSession(tab, "01ARZ3NDEKTSV4RRFFQ69G5FAV", "");
    CHECK(WaitForDetails(app, tab, [](const SessionState::Snapshot& s) {
        return s.latest_notice.has_value() &&
               s.latest_notice->message.find("/fork failed") != std::string::npos;
    }));
    CHECK(app.GetAllTabs().size() == 1);
}

TEST_CASE("ResumeTab of an unknown session registers a visible error tab",
          "[app_state][resume]") {
    ClientFixture fixture;
    fixture.Script("hi");
    fixture.Start();

    AppState app(fixture.client);
    const auto ghost = "01ARZ3NDEKTSV4RRFFQ69G5FAV";   // well-formed, nonexistent

    // A refused resume still registers the tab -- in the Error state, with
    // the refusal as its notice -- instead of silently doing nothing.
    const auto tab = app.ResumeTab(ghost);
    REQUIRE_FALSE(tab.empty());
    REQUIRE(app.HasTab(tab));
    CHECK(app.GetAllTabs()[0].is_focused);
    CHECK(WaitForDetails(app, tab, [](const SessionState::Snapshot& s) {
        return s.latest_notice.has_value() && s.latest_notice->is_error;
    }));
    CHECK(app.GetDetails(tab).state == SessionStateKind::Error);

    // And sends on that stream-less tab refuse VISIBLY, not silently. (The
    // refused tab's session_id IS the ghost id -- ResumeTab registers it --
    // which is what the session-keyed sender resolves.)
    app.SendChatTurn(ghost, "hello?");
    CHECK(WaitForDetails(app, tab, [](const SessionState::Snapshot& s) {
        return s.latest_notice.has_value() &&
               s.latest_notice->message.find("cannot send") != std::string::npos;
    }));
}

TEST_CASE("a resume refused for a deleted preset recovers through /agent on the same tab",
          "[app_state][resume]") {
    // The dead end this closes: the refused tab had empty create options, so
    // its next message minted a NEW session with no project_root ("project_root
    // is required") and the stored session stayed unopenable. Now the tab
    // retries the RESUME, carrying the preset the user staged.
    ClientFixture fixture;
    fixture.Script("back again");
    fixture.Start();

    // A stored session whose preset no longer exists.
    const auto row = fixture.db->CreateSession("orphaned", (fixture.dir / "work").string(), "deleted");

    AppState app(fixture.client);
    const auto tab = app.ResumeTab(row.session_id);
    REQUIRE_FALSE(tab.empty());
    REQUIRE(WaitForDetails(app, tab, [](const SessionState::Snapshot& s) {
        return s.latest_notice.has_value() && s.latest_notice->is_error &&
               s.latest_notice->message.find("deleted") != std::string::npos &&
               s.latest_notice->message.find("/agent") != std::string::npos;
    }));

    app.StageAgentPreset(tab, "main");
    app.SubmitChatTurn(tab, "hello again");
    REQUIRE(WaitForSession(app, tab));

    // The SAME session came back, on the staged preset -- nothing minted.
    CHECK(SessionIdOf(app, tab) == row.session_id);
    CHECK(app.GetAllTabs().size() == 1);
    const auto stored = fixture.client->GetSession(row.session_id);
    REQUIRE(stored.status.ok());
    CHECK(stored.summary.agent_preset() == "main");
    const auto deadline = std::chrono::steady_clock::now() + 5s;
    int count = 0;
    while (std::chrono::steady_clock::now() < deadline) {
        const auto page = fixture.client->GetMessages(row.session_id, std::nullopt, 10);
        count = page.status.ok() ? page.response.messages_size() : 0;
        if (count >= 2) break;
        std::this_thread::sleep_for(20ms);
    }
    CHECK(count == 2);   // the queued message ran on the resumed session
    CHECK(fixture.db->ListSessions(session::ListSessionsFilter{}).size() == 1);
}

TEST_CASE("the default agent recovers a resume refused for a deleted preset",
          "[app_state][resume][picker]") {
    // A resume takes the stored preset when the request names none: the
    // default row's pick, sent as "no preset", left the tab refused again.
    ClientFixture fixture;
    fixture.Script("back again");
    fixture.Start();
    const auto row = fixture.db->CreateSession("orphaned", (fixture.dir / "work").string(), "deleted");
    AppState app(fixture.client);
    const auto tab = app.ResumeTab(row.session_id);
    REQUIRE_FALSE(tab.empty());
    REQUIRE(WaitForDetails(app, tab, [](const SessionState::Snapshot& s) {
        return s.latest_notice.has_value() && s.latest_notice->is_error;
    }));

    app.StageAgentPreset(tab, "main", /*is_default=*/true);
    app.SubmitChatTurn(tab, "hello again");
    REQUIRE(WaitForSession(app, tab));
    CHECK(SessionIdOf(app, tab) == row.session_id);
    const auto stored = fixture.client->GetSession(row.session_id);
    REQUIRE(stored.status.ok());
    CHECK(stored.summary.agent_preset() == "main");
}

TEST_CASE("ResumeTab on an already-open tab focuses it instead of duplicating",
          "[app_state][resume]") {
    ClientFixture fixture;
    fixture.Script("hi");
    fixture.Start();

    AppState app(fixture.client);
    const auto tab_a = app.OpenTab(fixture.Options("a"));
    const auto tab_b = app.OpenTab(fixture.Options("b"));
    REQUIRE_FALSE(tab_a.empty());
    REQUIRE_FALSE(tab_b.empty());
    app.SetFocusedTab(tab_b);

    // Give tab a a real session -- ResumeTab is SESSION-keyed.
    app.SubmitChatTurn(tab_a, "hi");
    REQUIRE(WaitForSession(app, tab_a));
    const auto sid_a = SessionIdOf(app, tab_a);

    // The old picker path silently no-opped this pick (AttachTab refused the
    // duplicate and returned ""); the user's pick must at least land focus.
    // (Focus comes from the picker's own SetFocusedTab after ResumeTab.)
    REQUIRE(app.ResumeTab(sid_a) == tab_a);
    REQUIRE(app.GetAllTabs().size() == 2);
    app.SetFocusedTab(tab_a);
    for (const auto& t : app.GetAllTabs()) {
        if (t.tab_id == tab_a) CHECK(t.is_focused);
        if (t.tab_id == tab_b) CHECK_FALSE(t.is_focused);
    }
}

// The other half of the dead-stream fix: once a stream's reader has observed
// the end (Finish() ran), the stream is latched closed -- a Send() must be
// REFUSED (surfacing OnError) rather than accepted into a queue the writer's
// failed Write() then silently drains. The old behavior: typing into a
// session that ended server-side vanished without a trace.
TEST_CASE("sends on a stream that died with the session are refused visibly",
          "[app_state][resume]") {
    ClientFixture fixture;
    fixture.Script("hi");
    fixture.Start();

    AppState app(fixture.client);
    const auto tab = app.OpenTab(fixture.Options("dies"));
    REQUIRE_FALSE(tab.empty());
    app.SubmitChatTurn(tab, "go");
    REQUIRE(WaitForSession(app, tab));
    const auto sid = SessionIdOf(app, tab);
    REQUIRE(WaitForAttached(app, tab));   // terminate an ATTACHED session, not a refused bidi

    // Complete one turn (durable rows prove completion; a bare state-Idle
    // wait passes instantly -- the tab is Idle before the turn starts). The
    // fetch is re-issued per retry: nothing else drives scrollback refreshes
    // in a headless test.
    bool turn_done = false;
    const auto turn_deadline = std::chrono::steady_clock::now() + 5s;
    while (std::chrono::steady_clock::now() < turn_deadline) {
        app.RequestScrollback(sid, /*newest=*/true);
        std::this_thread::sleep_for(50ms);
        if (app.GetDetails(tab).scrollback_page->size() >= 2) {
            turn_done = true;
            break;
        }
    }
    REQUIRE(turn_done);

    fixture.sessions->Terminate(sid);
    REQUIRE(WaitFor(app, tab, [](const AppState::TabSnapshot& t) {
        return t.state == SessionStateKind::Done;
    }));

    app.SendChatTurn(sid, "anyone there?");
    CHECK(WaitForDetails(app, tab, [](const SessionState::Snapshot& s) {
        return s.latest_notice.has_value() && s.latest_notice->is_error;
    }));
    // Said, and still Done: Error would read as a failure a retry could fix.
    CHECK(app.GetDetails(tab).state == SessionStateKind::Done);
}

TEST_CASE("a submit's fetch goes through the refresh latch, not beside it", "[app_state][refresh]") {
    // SendChatTurn fetched on its own: the latch resolves on any newest
    // fetch's resolution, so that one answered for the latch's -- a success
    // marking rows fetched whose own fetch then failed, never retried.
    ClientFixture fixture;
    fixture.Script("first");
    fixture.Script("second");
    fixture.Start();

    AppState app(fixture.client);
    const auto tab = app.OpenTab(fixture.Options("latch"));
    REQUIRE_FALSE(tab.empty());
    app.SubmitChatTurn(tab, "go");
    REQUIRE(WaitForSession(app, tab));
    const auto sid = SessionIdOf(app, tab);
    REQUIRE(WaitForAttached(app, tab));

    // One worker runs the queue in order, so a probe fetch resolving says
    // whatever was queued before it has too.
    const auto probe = [&](std::uint64_t after) {
        app.RequestScrollback(sid, /*newest=*/true);
        return WaitForDetails(app, tab, [after](const SessionState::Snapshot& s) {
            return s.refresh_seq > after;
        });
    };
    REQUIRE(probe(app.GetDetails(tab).refresh_seq));   // anything earlier settled
    const auto before = app.GetDetails(tab);
    app.SendChatTurn(sid, "again");
    // The next pass's fetch, asked for: the generation moved.
    CHECK(app.GetDetails(tab).fetch_generation > before.fetch_generation);
    // And nothing fetched beside it: only the probe moved refresh_seq.
    REQUIRE(probe(before.refresh_seq));
    CHECK(app.GetDetails(tab).refresh_seq == before.refresh_seq + 1);
}

TEST_CASE("a failed create drops the actions queued behind it", "[app_state]") {
    // The failed-create branch kept tab->pending: HasQueuedWork stayed true
    // for the tab forever (a spurious quit confirmation), and the next create
    // re-sent a message the user had been told failed.
    ClientFixture fixture;
    fixture.Script("hi");
    fixture.Start();

    AppState app(fixture.client);
    auto options = fixture.Options("refused");
    options.agent_preset = "no-such-preset";
    const auto tab = app.OpenTab(options);
    REQUIRE_FALSE(tab.empty());

    app.SubmitChatTurn(tab, "hello");
    REQUIRE(WaitForDetails(app, tab, [](const SessionState::Snapshot& s) {
        return s.latest_notice.has_value() && s.latest_notice->is_error &&
               s.latest_notice->message.find("could not start a session") != std::string::npos;
    }));
    CHECK_FALSE(app.GetAllTabs()[0].has_session);
    CHECK_FALSE(app.HasQueuedWork());
}

TEST_CASE("a connect queued behind a failed one makes no session when nothing is left to send",
          "[app_state]") {
    // Every submit queues its own connect. Two messages typed before the
    // first connect ran queue two; the first fails and drops both (the
    // user is told). The second then found an empty queue and made a
    // session anyway -- one nothing was ever sent to, after the user was
    // told their messages had failed.
    ClientFixture fixture;
    fixture.Script("hi");
    fixture.Start();

    AppState app(fixture.client);
    auto options = fixture.Options("refused");
    options.agent_preset = "no-such-preset";
    const auto tab = app.OpenTab(options);
    REQUIRE_FALSE(tab.empty());

    std::promise<void> release;
    std::promise<void> parked;
    app.RunOnRpcQueue([&release, &parked] {
        parked.set_value();
        release.get_future().wait();
    });
    parked.get_future().wait();
    app.SubmitChatTurn(tab, "hello");   // its connect: refused
    // Between the two connects, a preset that resolves: the second one
    // would succeed.
    app.RunOnRpcQueue([&app, &tab] { app.StageAgentPreset(tab, "main"); });
    app.SubmitChatTurn(tab, "again");
    release.set_value();

    std::promise<void> drained;
    app.RunOnRpcQueue([&drained] { drained.set_value(); });
    drained.get_future().wait();
    const auto details = app.GetDetails(tab);
    REQUIRE(details.latest_notice.has_value());
    CHECK(details.latest_notice->message.find("could not start a session") != std::string::npos);
    CHECK_FALSE(app.GetAllTabs()[0].has_session);
    CHECK_FALSE(app.HasQueuedWork());

    // The next message is a fresh try, and goes out.
    app.SubmitChatTurn(tab, "third time");
    REQUIRE(WaitForSession(app, tab));
}

TEST_CASE("ListAllSessions walks past the server's page clamp", "[app_state][list]") {
    // The walk ended at the first page shorter than the REQUESTED limit, but
    // the server clamps a page to its maximum: asked for more, a full page
    // came back "short" and the listing was silently truncated, status OK.
    // The walk follows next_cursor now, which the clamp cannot mislead.
    ClientFixture fixture;
    fixture.Start();
    const int rows = minimal::session::kMaxHistoryPageSize + 1;
    for (int i = 0; i < rows; ++i) {
        fixture.db->CreateSession("s" + std::to_string(i), (fixture.dir / "work").string(),
                                  "main");
    }
    SessionClient::ListSessionsOptions options;
    options.include_all_dirs = true;
    options.limit = 2 * minimal::session::kMaxHistoryPageSize;
    const auto listed = fixture.client->ListAllSessions(options);
    REQUIRE(listed.status.ok());
    CHECK(static_cast<int>(listed.sessions.size()) == rows);
}

// ---------------------------------------------------------------------------
// Sessionless-tab behavior beyond the basics: a sessionless /-command, the
// /agent //model staging, and the single-flight create under stacked sends.
// ---------------------------------------------------------------------------

TEST_CASE("a sessionless command runs with no session created", "[app_state][sessionless]") {
    // The heart of the junk-row fix: /help typed on a sessionless tab is
    // dispatched over RunSessionlessCommand (no session, no stream, no row),
    // and the tab stays sessionless afterwards.
    ClientFixture fixture;
    fixture.Script("hi");
    fixture.Start();

    AppState app(fixture.client);
    const auto tab = app.OpenTab(fixture.Options("cmd"));
    REQUIRE(app.GetAllTabs()[0].has_session == false);

    app.RunSessionlessCommand(tab, "/help");
    REQUIRE(WaitForDetails(app, tab, [](const SessionState::Snapshot& s) {
        return s.latest_notice.has_value() &&
               s.latest_notice->message.find("/compact") != std::string::npos;
    }));

    // The registry still holds ZERO sessions: nothing was minted to run a
    // listing command.
    CHECK(fixture.sessions->size() == 0);
    CHECK(app.GetAllTabs()[0].has_session == false);
}

TEST_CASE("staged /agent rides the eventual CreateSession", "[app_state][sessionless]") {
    ClientFixture fixture;
    // A SECOND preset distinct from the default, so "the staged choice reached
    // the session" is provable from the metadata event (the server default is
    // also "main", which would make the assertion vacuous).
    fixture.Write("agents/alt.md",
                  "---\nname: alt\nmodel: main/test-model\nplugins:\n"
                  "  tools-bash: {enabled_tools: [bash]}\n---\nAlt.\n");
    fixture.Script("hi");
    fixture.Start();

    AppState app(fixture.client);
    // NO preset in the create-options: what the session runs is whatever was
    // staged before the first message.
    SessionClient::CreateOptions opts;
    opts.project_root = (fixture.dir / "work").string();
    const auto tab = app.OpenTab(opts);
    REQUIRE_FALSE(tab.empty());

    // Visible notice + immediate display seeding. The choice lands in the
    // DESIRED layer (SessionState::desired_agent_preset -- the status bar
    // renders it immediately); the EFFECTIVE metadata field stays empty
    // until the wire metadata event proves what the session actually runs.
    // TabNotice is what the TUI's submit path pairs with the staging call,
    // so mirror it here.
    REQUIRE(app.StageAgentPreset(tab, "alt"));
    app.TabNotice(tab, "agent 'alt' will be used on your next message");
    REQUIRE(WaitForDetails(app, tab, [](const SessionState::Snapshot& s) {
        return s.latest_notice.has_value();
    }));
    CHECK(app.GetDetails(tab).desired_agent_preset == "alt");

    app.SubmitChatTurn(tab, "hi");
    REQUIRE(WaitForSession(app, tab));
    REQUIRE(WaitForAttached(app, tab));
    // THE POINT: the created session runs the STAGED preset.
    CHECK(app.GetDetails(tab).agent_preset == "alt");
}

// THE STAGED-MODEL FIX: Stream::Open's create branch set project_root/preset/
// name but never model -- a /model choice staged on a sessionless tab was
// silently discarded by the create. The metadata event echoes the session's
// resolved model reference, which is how the assertion reads it back.
TEST_CASE("staged /model rides the eventual CreateSession", "[app_state][sessionless]") {
    ClientFixture fixture;
    fixture.Script("hi");
    fixture.Start();

    AppState app(fixture.client);
    // NO model in the create-options: what the session runs is whatever was
    // staged before the first message. ("main/other-model" exists in the
    // fixture's providers.json but is NOT the preset's own -- the assertion
    // would be vacuous against the default.) The preset comes from
    // fixture.Options like every sibling test: the fixture's service is built
    // with a default SettingsConfig, so there is no settings-level default to
    // fall back on.
    const auto tab = app.OpenTab(fixture.Options("modelled"));
    REQUIRE_FALSE(tab.empty());

    REQUIRE(app.StageModel(tab, "main/other-model"));
    app.SubmitChatTurn(tab, "hi");
    REQUIRE(WaitForSession(app, tab));
    REQUIRE(WaitForAttached(app, tab));
    // THE POINT: the created session runs the STAGED model.
    CHECK(app.GetDetails(tab).model == "main/other-model");
}

// THE DESIRED-STATE CONVERGENCE: on a sessioned tab, /agent (typed or
// picker-selected) no longer sends a command at all -- it sets the tab's
// desired state, shown immediately in the snapshot, and the ACTUAL switch
// happens at the next turn start where SubmitChatTurn sends the core
// SetAgentPreset switch ahead of the turn. Selection never touches a live session directly: the
// user can swap presets fifteen times between turns and the session sees
// only the final value.
TEST_CASE("a sessioned /agent selection converges at the next turn start, not before",
          "[app_state][desired]") {
    ClientFixture fixture;
    // A SECOND preset distinct from the default ("main"), so the switch is
    // provable from the metadata event.
    fixture.Write("agents/alt.md",
                  "---\nname: alt\nmodel: main/test-model\nplugins:\n"
                  "  tools-bash: {enabled_tools: [bash]}\n---\nAlt.\n");
    fixture.ScriptTwo("first reply", "second reply");
    fixture.Start();

    AppState app(fixture.client);
    const auto tab = app.OpenTab(fixture.Options("converge"));
    REQUIRE_FALSE(tab.empty());

    // Turn one creates the session on the DEFAULT preset.
    app.SubmitChatTurn(tab, "first");
    REQUIRE(WaitForSession(app, tab));
    REQUIRE(WaitForAttached(app, tab));
    REQUIRE(app.GetDetails(tab).agent_preset == "main");

    // The selection is DESIRED-ONLY: no command, no metadata change -- the
    // effective preset stays "main" while the snapshot carries the choice.
    REQUIRE(app.StageAgentPreset(tab, "alt"));
    CHECK(app.GetDetails(tab).agent_preset == "main");
    CHECK(app.GetDetails(tab).desired_agent_preset == "alt");

    // Turn two converges: the switch runs ahead of the turn, and the
    // metadata event confirms the session now RUNS the desired preset.
    app.SubmitChatTurn(tab, "second");
    REQUIRE(WaitForDetails(app, tab, [](const SessionState::Snapshot& s) {
        return s.agent_preset == "alt";
    }));
    // Sticky: the user's choice stands after convergence (equal to effective
    // now, so PendingConvergence has nothing more to send).
    CHECK(app.GetDetails(tab).desired_agent_preset == "alt");
}

TEST_CASE("a staged agent and model converge with commands-core disabled",
          "[app_state][desired][core_switch]") {
    // The switch is core's wire verb, not commands-core's /agent and /model:
    // a server with no such commands still applies a picker's choice.
    ClientFixture fixture;
    fixture.with_core_commands = false;
    fixture.Write("agents/alt.md",
                  "---\nname: alt\nmodel: main/test-model\nplugins:\n"
                  "  tools-bash: {enabled_tools: [bash]}\n---\nAlt.\n");
    fixture.ScriptTwo("first reply", "second reply");
    fixture.Start();
    REQUIRE(fixture.commands.Find("agent") == nullptr);
    REQUIRE(fixture.commands.Find("model") == nullptr);

    AppState app(fixture.client);
    const auto tab = app.OpenTab(fixture.Options("no-commands"));
    app.SubmitChatTurn(tab, "first");
    REQUIRE(WaitForSession(app, tab));
    REQUIRE(WaitForAttached(app, tab));
    REQUIRE(WaitForDetails(app, tab, [](const SessionState::Snapshot& s) {
        return s.agent_preset == "main" && s.model == "main/test-model";
    }));
    REQUIRE(app.StageAgentPreset(tab, "alt"));
    REQUIRE(app.StageModel(tab, "main/other-model"));

    app.SubmitChatTurn(tab, "second");
    // Both switches ran ahead of the turn: the metadata says the session runs
    // the staged pair, the model kept across the agent switch.
    REQUIRE(WaitForDetails(app, tab, [](const SessionState::Snapshot& s) {
        return s.agent_preset == "alt" && s.model == "main/other-model" && !s.turn_in_flight &&
               s.turns_ended >= 2;
    }));
    const auto details = app.GetDetails(tab);
    CHECK(details.desired_agent_preset == "alt");   // sticky, and converged
    CHECK(details.desired_model == "main/other-model");
    // No unknown-command error: nothing went through the command path.
    if (details.latest_notice.has_value()) CHECK_FALSE(details.latest_notice->is_error);

    // Back to the default: the session's own choice is cleared.
    REQUIRE(app.StageModel(tab, "main/test-model", /*is_default=*/true));
    app.SendSetModel(SessionIdOf(app, tab), "");
    REQUIRE(WaitForDetails(app, tab, [](const SessionState::Snapshot& s) {
        return s.model == "main/test-model" && !s.turn_in_flight;
    }));
}

TEST_CASE("a core switch that cannot apply answers with an error and changes nothing",
          "[app_state][desired][core_switch]") {
    ClientFixture fixture;
    fixture.with_core_commands = false;
    fixture.Script("reply");
    fixture.Start();

    AppState app(fixture.client);
    const auto tab = app.OpenTab(fixture.Options("bad-switch"));
    app.SubmitChatTurn(tab, "first");
    REQUIRE(WaitForSession(app, tab));
    REQUIRE(WaitForAttached(app, tab));
    REQUIRE(WaitForDetails(app, tab, [](const SessionState::Snapshot& s) {
        return s.agent_preset == "main" && !s.turn_in_flight;
    }));
    const auto sid = SessionIdOf(app, tab);

    app.SendSetAgentPreset(sid, "nonexistent");
    REQUIRE(WaitForDetails(app, tab, [](const SessionState::Snapshot& s) {
        return s.latest_notice.has_value() && s.latest_notice->is_error && !s.turn_in_flight;
    }));
    CHECK(app.GetDetails(tab).agent_preset == "main");

    app.SendSetModel(sid, "main/nope");
    REQUIRE(WaitForDetails(app, tab, [](const SessionState::Snapshot& s) {
        return s.latest_notice.has_value() &&
               s.latest_notice->message.find("main/nope") != std::string::npos &&
               !s.turn_in_flight;
    }));
    CHECK(app.GetDetails(tab).latest_notice->is_error);
    CHECK(app.GetDetails(tab).model == "main/test-model");
}

// THE STARTUP-FLOW REGRESSION: a fresh client has ZERO tabs; a bare /agent
// (or /model) opens its picker before any tab exists, and the selection must
// land on the tab the first message will create -- not be silently dropped
// because FocusedTabId() is empty (the session then started on the configured
// default preset instead). This exercises the data path that lands the
// staged PAIR (agent + model, as the pickers stage them) on that tab.
TEST_CASE("agent and model staged on the first tab both reach the created session",
          "[app_state][desired]") {
    ClientFixture fixture;
    fixture.Write("agents/alt.md",
                  "---\nname: alt\nmodel: main/test-model\nplugins:\n"
                  "  tools-bash: {enabled_tools: [bash]}\n---\nAlt.\n");
    fixture.Script("hi");
    fixture.Start();

    AppState app(fixture.client);
    // The empty-startup sequence: no tab exists until one is created on
    // demand (what focused_or_new_tab does for the pickers).
    REQUIRE(app.FocusedTabId().empty());
    const auto tab = app.OpenTab(fixture.Options("pair"));
    REQUIRE(app.FocusedTabId() == tab);   // OpenTab focuses an empty app's first tab

    REQUIRE(app.StageAgentPreset(tab, "alt"));
    REQUIRE(app.StageModel(tab, "main/other-model"));

    app.SubmitChatTurn(tab, "hi");
    REQUIRE(WaitForSession(app, tab));
    REQUIRE(WaitForAttached(app, tab));
    // THE POINT: the session was BORN on both staged choices -- the agent
    // AND the model (the /agent-then-/model ordering keeps the model from
    // being re-resolved away by the preset switch).
    CHECK(app.GetDetails(tab).agent_preset == "alt");
    CHECK(app.GetDetails(tab).model == "main/other-model");
}

TEST_CASE("sends stacked before the create resolves land on ONE session",
          "[app_state][sessionless]") {
    // The single-flight guarantee the TUI leans on: typing a message and
    // immediately another (or a burst of queued submits) must produce ONE
    // CreateSession, with both turns on it -- not two sessions and not a
    // dropped message.
    ClientFixture fixture;
    fixture.ScriptTwo("first reply", "second reply");
    fixture.Start();

    AppState app(fixture.client);
    const auto tab = app.OpenTab(fixture.Options("stacked"));
    app.SubmitChatTurn(tab, "first");
    app.SubmitChatTurn(tab, "second");
    REQUIRE(WaitForSession(app, tab));
    const auto sid = SessionIdOf(app, tab);

    // Both turns completed on the created session (4 durable rows).
    const auto deadline = std::chrono::steady_clock::now() + 5s;
    bool settled = false;
    while (std::chrono::steady_clock::now() < deadline) {
        app.RequestScrollback(sid, /*newest=*/true);
        std::this_thread::sleep_for(50ms);
        if (app.GetDetails(tab).scrollback_page->size() >= 4) {
            settled = true;
            break;
        }
    }
    if (!settled) {
        // Stall forensics: the client window vs the SERVER-side durable
        // transcript. If the server also holds < 4 rows, the second turn
        // never completed (a dropped send -- product bug); if the server
        // has 4 but the window lags, the fetch/apply path stalled.
        const auto snap = app.GetDetails(tab);
        std::cerr << "[stall-diag] client page=" << snap.scrollback_page->size()
                  << " state=" << static_cast<int>(snap.state)
                  << " turn_in_flight=" << snap.turn_in_flight
                  << " turn_seq=" << snap.turn_seq
                  << " has_streaming=" << snap.has_streaming_text
                  << " pending_user=" << snap.pending_user_messages.size()
                  << " transcript_version=" << snap.transcript_version
                  << " last_loaded_seq=" << snap.last_loaded_seq
                  << " has_earlier=" << snap.has_earlier_messages;
        if (snap.latest_notice)
            std::cerr << " notice='" << snap.latest_notice->message << "'";
        std::cerr << "\n[stall-diag] client seqs:";
        for (const auto& row : *snap.scrollback_page) std::cerr << ' ' << row.seq();
        std::cerr << "\n";
        const auto server = fixture.db->GetMessagesPage(sid, std::nullopt, 100);
        std::cerr << "[stall-diag] server rows=" << server.messages.size() << " seqs:";
        for (const auto& row : server.messages) {
            std::cerr << ' ' << row.seq << ':'
                      << (row.message.role == llm::Role::User ? "U'" : "A'")
                      << llm::TextOf(row.message.content) << "'";
        }
        std::cerr << std::endl;
    }
    REQUIRE(settled);
    CHECK(fixture.sessions->size() == 1);
}

TEST_CASE("HandleGlobalKey: an open suggestion list gets Escape before "
          "turn-cancel claims it",
          "[app_state][keybinding_dispatch]") {
    // Regression: HandleGlobalKey sees every event before the prompt editor
    // does, and used to claim a busy tab's Escape for turn.cancel
    // unconditionally -- the editor's own Escape-closes-the-suggestion-list
    // handling (prompt_editor.cpp) never got a turn. This is the first
    // direct test of HandleGlobalKey itself (previously untested -- see
    // .claude/client-review/synthesis.md's test-harness-gaps note); AppState
    // has no seam to fake around, hence the e2e-weight ClientFixture.
    ClientFixture fixture;
    fixture.Script("hi");
    fixture.Start();

    AppState app(fixture.client);
    const auto tab = app.OpenTab(fixture.Options("first"));

    const auto keys = minimal::client::Keybindings::Parse(R"({"turn.cancel": "escape"})");
    const auto keymap = minimal::client::ResolvedKeymap::Build(keys);

    bool show_plugin_modal = false;
    std::vector<minimal::client::plugins::PluginViewEntry> plugin_views;
    std::shared_ptr<ftxui::Component> plugin_modal_child;
    bool suggestions_open_value = true;
    bool quit_requested = false;

    minimal::client::KeyContext ctx{
        app, keymap, tab, tab,
        show_plugin_modal,
        plugin_views, plugin_modal_child,
        [] {}, [] {}, [] {},
        [&] { quit_requested = true; },
        [](const std::string&) {},
        [](const std::string&, minimal::client::CloseAsk) {},
        {}, nullptr, nullptr,   // the chat surface's actions and mouse: none here
        // The editor claims keys while its list is open (PromptEditor::Claims).
        [&](const ftxui::Event&) { return suggestions_open_value; }};

    // Suggestions open: Escape must NOT be consumed here -- it falls through
    // to the editor's own CatchEvent.
    CHECK_FALSE(minimal::client::HandleGlobalKey(ctx, ftxui::Event::Escape));
    CHECK_FALSE(quit_requested);

    // No suggestions open: the idle tab's Escape is simply not cancel_pressed's
    // busy path (turn_in_flight is false) -- unconsumed either way, but for a
    // different reason, proving the new guard only fires when it should.
    suggestions_open_value = false;
    CHECK_FALSE(minimal::client::HandleGlobalKey(ctx, ftxui::Event::Escape));
}

TEST_CASE("HandleGlobalKey: an idle Escape clears a lingering notice, but only "
          "when there is one",
          "[app_state][keybinding_dispatch][notice]") {
    // THE BUG this guards against: a command-result notice ("theme switched
    // to 'x'", a /cost table) had exactly one clear path (submitting a chat
    // turn) and otherwise sat above the editor indefinitely. Idle Escape was
    // a dead key (see keybinding_dispatch.cpp's comment) -- this gives it a
    // job, on the same "closes the innermost transient thing" ladder the
    // modals already follow.
    ClientFixture fixture;
    fixture.Script("hi");
    fixture.Start();

    AppState app(fixture.client);
    const auto tab = app.OpenTab(fixture.Options("first"));
    app.TabNotice(tab, "theme switched to 'dark'");
    REQUIRE(app.GetDetails(tab).latest_notice.has_value());

    const auto keys = minimal::client::Keybindings::Parse(R"({"turn.cancel": "escape"})");
    const auto keymap = minimal::client::ResolvedKeymap::Build(keys);

    bool show_plugin_modal = false;
    std::vector<minimal::client::plugins::PluginViewEntry> plugin_views;
    std::shared_ptr<ftxui::Component> plugin_modal_child;
    bool quit_requested = false;

    minimal::client::KeyContext ctx{
        app, keymap, tab, tab,
        show_plugin_modal,
        plugin_views, plugin_modal_child,
        [] {}, [] {}, [] {},
        [&] { quit_requested = true; },
        [](const std::string&) {},
        [](const std::string&, minimal::client::CloseAsk) {},
        {}, nullptr, nullptr,   // the chat surface's actions and mouse: none here
        [](const ftxui::Event&) { return false; }};   // the editor claims nothing

    // A notice is showing: idle Escape claims the key and clears it.
    CHECK(minimal::client::HandleGlobalKey(ctx, ftxui::Event::Escape));
    CHECK_FALSE(quit_requested);
    CHECK_FALSE(app.GetDetails(tab).latest_notice.has_value());

    // Nothing left to clear: the SAME key now falls through, unconsumed --
    // proving the consumption above was conditional on the notice, not
    // unconditional on idle Escape.
    CHECK_FALSE(minimal::client::HandleGlobalKey(ctx, ftxui::Event::Escape));
}

TEST_CASE("HandleGlobalKey: with no tab open, Escape clears the welcome screen's notice",
          "[app_state][keybinding_dispatch][notice]") {
    AppState app(nullptr);
    app.AppNotice("theme: no theme named 'drakula'");
    const std::string no_tab;

    const auto keys = minimal::client::Keybindings::Parse(R"({"turn.cancel": "escape"})");
    const auto keymap = minimal::client::ResolvedKeymap::Build(keys);
    bool show_plugin_modal = false;
    std::vector<minimal::client::plugins::PluginViewEntry> plugin_views;
    std::shared_ptr<ftxui::Component> plugin_modal_child;
    minimal::client::KeyContext ctx{
        app, keymap, no_tab, no_tab,
        show_plugin_modal,
        plugin_views, plugin_modal_child,
        [] {}, [] {}, [] {}, [] {},
        [](const std::string&) {},
        [](const std::string&, minimal::client::CloseAsk) {},
        {}, nullptr, nullptr,
        [](const ftxui::Event&) { return false; }};

    CHECK(minimal::client::HandleGlobalKey(ctx, ftxui::Event::Escape));
    CHECK_FALSE(app.CurrentAppNotice().has_value());
    // Nothing left: the key falls through to the editor.
    CHECK_FALSE(minimal::client::HandleGlobalKey(ctx, ftxui::Event::Escape));
}

TEST_CASE("HandleGlobalKey: pause and the permission cycle on a sessionless tab say why "
          "nothing happened",
          "[app_state][keybinding_dispatch][notice]") {
    // Both used to return having done nothing, with nothing on screen: the
    // key read as broken.
    ClientFixture fixture;
    fixture.Script("hi");
    fixture.Start();

    AppState app(fixture.client);
    const auto tab = app.OpenTab(fixture.Options("first"));
    const auto keys = minimal::client::Keybindings::Parse(
        R"({"session.pause": "alt+p", "permission.cycle": "shift+tab"})");
    const auto keymap = minimal::client::ResolvedKeymap::Build(keys);
    bool show_plugin_modal = false;
    std::vector<minimal::client::plugins::PluginViewEntry> plugin_views;
    std::shared_ptr<ftxui::Component> plugin_modal_child;
    minimal::client::KeyContext ctx{
        app, keymap, tab, tab,
        show_plugin_modal,
        plugin_views, plugin_modal_child,
        [] {}, [] {}, [] {}, [] {},
        [](const std::string&) {},
        [](const std::string&, minimal::client::CloseAsk) {},
        {}, nullptr, nullptr,
        [](const ftxui::Event&) { return false; }};

    const auto notice = [&] {
        const auto details = app.GetDetails(tab);
        return details.latest_notice ? details.latest_notice->message : std::string();
    };
    CHECK(minimal::client::HandleGlobalKey(ctx, minimal::client::ParseKeySpec("alt+p").at(0)));
    CHECK(notice().find("nothing to pause") != std::string::npos);
    CHECK(minimal::client::HandleGlobalKey(ctx,
                                           minimal::client::ParseKeySpec("shift+tab").at(0)));
    CHECK(notice().find("no permission mode to cycle") != std::string::npos);
}

TEST_CASE("HandleGlobalKey: notice.dismiss and a click on [x] close the persistent notice",
          "[app_state][keybinding_dispatch][notice]") {
    ClientFixture fixture;
    fixture.Script("hi");
    fixture.Start();

    AppState app(fixture.client);
    // A refused resume errors the tab -- the OnError path, a persistent notice.
    const auto tab = app.ResumeTab("01ARZ3NDEKTSV4RRFFQ69G5FAV");
    REQUIRE(WaitForDetails(app, tab, [](const SessionState::Snapshot& s) {
        return s.persistent_notice.has_value();
    }));

    const auto keys = minimal::client::Keybindings::Parse(R"({"notice.dismiss": "alt+x"})");
    const auto keymap = minimal::client::ResolvedKeymap::Build(keys);
    bool show_plugin_modal = false;
    std::vector<minimal::client::plugins::PluginViewEntry> plugin_views;
    std::shared_ptr<ftxui::Component> plugin_modal_child;
    bool on_close = false;   // whether (x, y) is on the [x], as the renderer would say
    minimal::client::KeyContext ctx{
        app, keymap, tab, tab,
        show_plugin_modal,
        plugin_views, plugin_modal_child,
        [] {}, [] {}, [] {}, [] {},
        [](const std::string&) {},
        [](const std::string&, minimal::client::CloseAsk) {},
        {}, nullptr, nullptr,
        [](const ftxui::Event&) { return false; },
        nullptr,
        [&](int, int) { return on_close; }};

    // The key closes it, and is consumed only while there was one to close.
    const auto alt_x = ftxui::Event::Special("\x1b" "x");
    CHECK(minimal::client::HandleGlobalKey(ctx, alt_x));
    CHECK_FALSE(app.GetDetails(tab).persistent_notice.has_value());
    CHECK_FALSE(minimal::client::HandleGlobalKey(ctx, alt_x));

    // A left press on the [x] closes the next one; a press elsewhere does not.
    app.SendChatTurn("01ARZ3NDEKTSV4RRFFQ69G5FAV", "hello?");   // "cannot send": persistent
    REQUIRE(WaitForDetails(app, tab, [](const SessionState::Snapshot& s) {
        return s.persistent_notice.has_value();
    }));
    ftxui::Mouse mouse;
    mouse.button = ftxui::Mouse::Left;
    mouse.motion = ftxui::Mouse::Pressed;
    const auto press = ftxui::Event::Mouse("", mouse);
    on_close = false;
    minimal::client::HandleGlobalKey(ctx, press);
    CHECK(app.GetDetails(tab).persistent_notice.has_value());
    on_close = true;
    CHECK(minimal::client::HandleGlobalKey(ctx, press));
    CHECK_FALSE(app.GetDetails(tab).persistent_notice.has_value());
}

TEST_CASE("HandleGlobalKey: a focused panel holds the keyboard",
          "[app_state][keybinding_dispatch][panel_focus]") {
    // A focused panel is offered every key first -- ahead of core's
    // bindings and of the prompt editor's own claims -- and a control key it
    // declines is swallowed rather than reaching the prompt behind it.
    // ctrl+c, app.quit and the panel focus cycle still work; Escape it
    // declines gives the keyboard back to the prompt, and so does a
    // printable key, which goes on to the prompt.
    ClientFixture fixture;
    fixture.Script("hi");
    fixture.Start();

    AppState app(fixture.client);
    const auto tab = app.OpenTab(fixture.Options("first"));

    const auto keys = minimal::client::Keybindings::Load("/nonexistent/minimal-default-keys");
    const auto keymap = minimal::client::ResolvedKeymap::Build(keys);

    bool show_plugin_modal = false;
    std::vector<minimal::client::plugins::PluginViewEntry> plugin_views;
    plugin_views.push_back(ConsumingPanel("taker", /*visible=*/true, /*focused=*/true));
    plugin_views.push_back(
        ConsumingPanel("decliner", /*visible=*/true, /*focused=*/false, /*consumes=*/false));
    std::shared_ptr<ftxui::Component> plugin_modal_child;
    int quits = 0;

    minimal::client::KeyContext ctx{
        app, keymap, tab, tab,
        show_plugin_modal,
        plugin_views, plugin_modal_child,
        [] {}, [] {}, [] {}, [&] { ++quits; },
        [](const std::string&) {},
        [](const std::string&, minimal::client::CloseAsk) {},
        {}, nullptr, nullptr,   // the chat surface's actions and mouse: none here
        // An open suggestion list: the editor would claim every key.
        [](const ftxui::Event&) { return true; }};

    // The panel first, even over the editor's claim and a core binding.
    CHECK(minimal::client::HandleGlobalKey(ctx, ftxui::Event::Tab));
    // Its mouse events reach it too: panels are not in FTXUI's own tree --
    // once the frame has drawn it.
    plugin_views[0].drawn = true;
    ftxui::Mouse wheel;
    wheel.button = ftxui::Mouse::WheelDown;
    wheel.motion = ftxui::Mouse::Pressed;
    CHECK(minimal::client::HandleGlobalKey(ctx, ftxui::Event::Mouse("", wheel)));
    // session.pause on a sessionless tab says why on the notice line: not
    // here, the panel took the key.
    CHECK(minimal::client::HandleGlobalKey(ctx, minimal::client::ParseKeySpec("alt+p").at(0)));
    CHECK_FALSE(app.GetDetails(tab).latest_notice.has_value());   // the panel took it
    // ctrl+c is the app's, not the panel's: idle, it quits.
    CHECK(minimal::client::HandleGlobalKey(ctx, ftxui::Event::CtrlC));
    CHECK(quits == 1);

    // The focus cycle moves on to the declining panel.
    CHECK(minimal::client::HandleGlobalKey(ctx, minimal::client::ParseKeySpec("ctrl+alt+n").at(0)));
    REQUIRE(plugin_views[1].focused);
    CHECK_FALSE(plugin_views[0].focused);
    // A control key it declines never reaches the prompt; core's bindings
    // still run.
    CHECK(minimal::client::HandleGlobalKey(ctx, minimal::client::ParseKeySpec("ctrl+x").at(0)));
    CHECK(plugin_views[1].focused);
    CHECK(minimal::client::HandleGlobalKey(ctx, minimal::client::ParseKeySpec("alt+p").at(0)));
    CHECK(app.GetDetails(tab).latest_notice.has_value());   // core's binding ran
    // Escape it declines: back to the prompt.
    CHECK(minimal::client::HandleGlobalKey(ctx, ftxui::Event::Escape));
    CHECK_FALSE(plugin_views[1].focused);
    // A printable key it declines: the keyboard goes back to the prompt and
    // the key with it -- the prompt is the one text input, nothing typed is
    // lost (the editor, claiming every key here, takes it).
    plugin_views[1].focused = true;
    CHECK_FALSE(minimal::client::HandleGlobalKey(ctx, ftxui::Event::Character("x")));
    CHECK_FALSE(plugin_views[1].focused);
    plugin_views[1].focused = true;
    CHECK_FALSE(minimal::client::HandleGlobalKey(ctx, ftxui::Event::Character(" ")));
    CHECK_FALSE(plugin_views[1].focused);

    // No panel focused: the editor's claim stands, a plain key falls through.
    CHECK_FALSE(minimal::client::HandleGlobalKey(ctx, ftxui::Event::Tab));
    ctx.editor_claims = nullptr;
    CHECK_FALSE(minimal::client::HandleGlobalKey(ctx, ftxui::Event::Character("x")));
}

TEST_CASE("HandleGlobalKey: a focused side view is navigation only; typing goes to the prompt",
          "[app_state][keybinding_dispatch][panel_focus][side]") {
    // The prompt editor is the one text input: a side view that declines a
    // printable key hands the keyboard back with the key, Escape hands it
    // back, a control key it declines is swallowed -- like a panel's.
    AppState app(nullptr);
    const auto tab = app.OpenTab({});
    auto keys = minimal::client::Keybindings::Load("/nonexistent/minimal-default-keys");
    REQUIRE(keys.EnsureDefault("side", "alt+l"));
    const auto keymap = minimal::client::ResolvedKeymap::Build(keys);
    bool show_plugin_modal = false;
    std::vector<minimal::client::plugins::PluginViewEntry> plugin_views;
    plugin_views.push_back(ConsumingPanel("side", /*visible=*/true, /*focused=*/false,
                                          /*consumes=*/false,
                                          minimal::client::plugins::ViewPlacement::Side));
    std::shared_ptr<ftxui::Component> plugin_modal_child;
    minimal::client::KeyContext ctx{
        app, keymap, tab, tab,
        show_plugin_modal,
        plugin_views, plugin_modal_child,
        [] {}, [] {}, [] {}, [] {},
        [](const std::string&) {},
        [](const std::string&, minimal::client::CloseAsk) {},
        {}, nullptr, nullptr, nullptr};
    auto& side = plugin_views[0];

    // The focus cycle reaches it from the prompt, and leads back.
    const auto next = minimal::client::ParseKeySpec("ctrl+alt+n").at(0);
    CHECK(minimal::client::HandleGlobalKey(ctx, next));
    REQUIRE(side.focused);
    CHECK(minimal::client::HandleGlobalKey(ctx, next));
    CHECK_FALSE(side.focused);

    side.focused = true;
    CHECK(minimal::client::HandleGlobalKey(ctx, minimal::client::ParseKeySpec("ctrl+x").at(0)));
    CHECK(side.focused);
    CHECK_FALSE(minimal::client::HandleGlobalKey(ctx, ftxui::Event::Character("j")));
    CHECK_FALSE(side.focused);
    side.focused = true;
    CHECK(minimal::client::HandleGlobalKey(ctx, ftxui::Event::Escape));
    CHECK_FALSE(side.focused);

    // Its key on it open but off the screen (the narrow terminal's overlay,
    // put away when the keyboard left): brought back, not closed unseen.
    const auto own_key = minimal::client::ParseKeySpec("alt+l").at(0);
    side.drawn = false;
    CHECK(minimal::client::HandleGlobalKey(ctx, own_key));
    CHECK(side.visible);
    CHECK(side.focused);
    // On screen and focused, the key closes it.
    side.drawn = true;
    CHECK(minimal::client::HandleGlobalKey(ctx, own_key));
    CHECK_FALSE(side.visible);
    CHECK_FALSE(side.focused);
    // On screen with the keyboard at the prompt (the member tree opens so on
    // its own): the key focuses it, and only a second press closes it.
    side.visible = true;
    CHECK(minimal::client::HandleGlobalKey(ctx, own_key));
    CHECK(side.visible);
    CHECK(side.focused);
    CHECK(minimal::client::HandleGlobalKey(ctx, own_key));
    CHECK_FALSE(side.visible);
    CHECK_FALSE(side.focused);
}

TEST_CASE("HandleGlobalKey: a focused panel's own printable key closes it",
          "[app_state][keybinding_dispatch][panel_focus]") {
    // Review: a printable key the panel declines goes to the prompt with the
    // keyboard -- and, its own key, found it unfocused and focused it again.
    AppState app(nullptr);
    const auto tab = app.OpenTab({});
    auto keys = minimal::client::Keybindings::Load("/nonexistent/minimal-default-keys");
    REQUIRE(keys.EnsureDefault("panel", "x"));
    const auto keymap = minimal::client::ResolvedKeymap::Build(keys);
    bool show_plugin_modal = false;
    std::vector<minimal::client::plugins::PluginViewEntry> plugin_views;
    plugin_views.push_back(ConsumingPanel("panel", /*visible=*/true, /*focused=*/true,
                                          /*consumes=*/false));
    std::shared_ptr<ftxui::Component> plugin_modal_child;
    minimal::client::KeyContext ctx{
        app, keymap, tab, tab,
        show_plugin_modal,
        plugin_views, plugin_modal_child,
        [] {}, [] {}, [] {}, [] {},
        [](const std::string&) {},
        [](const std::string&, minimal::client::CloseAsk) {},
        {}, nullptr, nullptr, nullptr, nullptr, nullptr};
    CHECK(minimal::client::HandleGlobalKey(ctx, ftxui::Event::Character("x")));
    CHECK_FALSE(plugin_views[0].visible);
    CHECK_FALSE(plugin_views[0].focused);
    // Another printable key still goes on to the prompt.
    plugin_views[0].visible = true;
    plugin_views[0].focused = true;
    CHECK_FALSE(minimal::client::HandleGlobalKey(ctx, ftxui::Event::Character("y")));
    CHECK(plugin_views[0].visible);
    CHECK_FALSE(plugin_views[0].focused);
}

TEST_CASE("HandleGlobalKey: the mouse over a drawn side view is its, ahead of the chat",
          "[app_state][keybinding_dispatch][side]") {
    // On a narrow terminal the side view is drawn over the chat: a click on
    // it must not reach the chat beneath. One not drawn takes nothing.
    AppState app(nullptr);
    const auto tab = app.OpenTab({});
    const auto keymap = minimal::client::ResolvedKeymap::Build(minimal::client::Keybindings{});
    bool show_plugin_modal = false;
    std::vector<minimal::client::plugins::PluginViewEntry> plugin_views;
    plugin_views.push_back(ConsumingPanel("side", /*visible=*/true, /*focused=*/true,
                                          /*consumes=*/true,
                                          minimal::client::plugins::ViewPlacement::Side));
    std::shared_ptr<ftxui::Component> plugin_modal_child;
    int chat_clicks = 0;
    minimal::client::KeyContext ctx{
        app, keymap, tab, tab,
        show_plugin_modal,
        plugin_views, plugin_modal_child,
        [] {}, [] {}, [] {}, [] {},
        [](const std::string&) {},
        [](const std::string&, minimal::client::CloseAsk) {},
        {}, nullptr,
        [&chat_clicks](const std::string&, const ftxui::Event&) {
            ++chat_clicks;
            return true;
        },
        nullptr};
    auto& side = plugin_views[0];
    side.box = ftxui::Box{0, 31, 0, 22};
    const auto click = [](int x, int y) {
        ftxui::Mouse mouse;
        mouse.button = ftxui::Mouse::Left;
        mouse.motion = ftxui::Mouse::Pressed;
        mouse.x = x;
        mouse.y = y;
        return ftxui::Event::Mouse("", mouse);
    };

    // Not drawn (the overlay with the keyboard elsewhere): the chat's.
    CHECK(minimal::client::HandleGlobalKey(ctx, click(5, 5)));
    CHECK(chat_clicks == 1);
    side.drawn = true;
    CHECK(minimal::client::HandleGlobalKey(ctx, click(5, 5)));
    CHECK(chat_clicks == 1);
    // Beside it: the chat's.
    CHECK(minimal::client::HandleGlobalKey(ctx, click(40, 5)));
    CHECK(chat_clicks == 2);

    // With the side view holding the keyboard, a drawn panel still gets the
    // mouse over it (review: the side view counted as "the focused panel",
    // and every panel was skipped).
    ctx.chat_mouse = nullptr;
    plugin_views.push_back(ConsumingPanel("panel", /*visible=*/true, /*focused=*/false));
    CHECK_FALSE(minimal::client::HandleGlobalKey(ctx, click(40, 20)));   // not drawn yet
    plugin_views[1].drawn = true;
    CHECK(minimal::client::HandleGlobalKey(ctx, click(40, 20)));
}

TEST_CASE("HandleGlobalKey: a key a focused panel declines never drives the chat behind it",
          "[app_state][keybinding_dispatch][panel_focus][regression]") {
    // Review: the declined key ran every binding, the chat surface's actions
    // included -- a panel's unclaimed key scrolled or copied the chat.
    ClientFixture fixture;
    fixture.Script("hi");
    fixture.Start();
    AppState app(fixture.client);
    const auto tab = app.OpenTab(fixture.Options("first"));
    auto keys = minimal::client::Keybindings::Load("/nonexistent/minimal-default-keys");
    REQUIRE(keys.EnsureDefault("chat.test_action", "alt+y"));
    const auto keymap = minimal::client::ResolvedKeymap::Build(keys);

    bool show_plugin_modal = false;
    std::vector<minimal::client::plugins::PluginViewEntry> plugin_views;
    plugin_views.push_back(
        ConsumingPanel("decliner", /*visible=*/true, /*focused=*/true, /*consumes=*/false));
    std::shared_ptr<ftxui::Component> plugin_modal_child;
    std::vector<std::string> ran;
    minimal::client::KeyContext ctx{
        app, keymap, tab, tab,
        show_plugin_modal,
        plugin_views, plugin_modal_child,
        [] {}, [] {}, [] {}, [] {},
        [](const std::string&) {},
        [](const std::string&, minimal::client::CloseAsk) {},
        {"chat.test_action"},
        [&ran](const std::string&, std::string_view action) { ran.emplace_back(action); },
        nullptr, nullptr, nullptr, nullptr};

    const auto alt_y = minimal::client::ParseKeySpec("alt+y").at(0);
    CHECK(minimal::client::HandleGlobalKey(ctx, alt_y));   // swallowed, not typed
    CHECK(ran.empty());
    // With the keyboard back at the prompt, the chat's action runs.
    plugin_views[0].focused = false;
    CHECK(minimal::client::HandleGlobalKey(ctx, alt_y));
    CHECK(ran == std::vector<std::string>{"chat.test_action"});
}

TEST_CASE("MakeMentionSuggestor: a bare @ queries the root listing, and tabs "
          "do not clobber each other's answers",
          "[app_state][mention][regression]") {
    // TWO regressions in one e2e case, both from the suggestor's old shape:
    //
    // 1. BARE '@' NEVER LISTED ANYTHING. The lambda short-circuited an empty
    //    prefix to a synchronous empty vector ("nothing after @ yet"), so the
    //    list could never open -- while the SERVER's resolver already answers
    //    "" with the project-root entries (bash-completion shape; see
    //    mention_resolver_test.cpp "an empty fragment lists the project
    //    root"). Dropped: "" goes over the wire like any prefix.
    //
    // 2. ONE SHARED SLOT. The old in-flight tracking was a single struct for
    //    the whole app: tab A's answer was dropped whenever tab B (or A
    //    re-armed on refocus) superseded the slot before the answer was
    //    consumed -- "@ works sometimes". MakeMentionSuggestor keys a slot
    //    PER TAB, so two tabs can each hold an unanswered query.
    //
    // Through the real AppState + ClientFixture server (no seam around
    // RequestSuggestPaths), so the wire format and callback threading are
    // the production ones.
    ClientFixture fixture;
    fixture.Script("hi");
    fixture.Start();

    // Root listing fodder for BOTH tabs' queries.
    { std::ofstream out(fixture.dir / "work" / "README.md"); out << "y"; }
    std::filesystem::create_directories(fixture.dir / "work" / "src");
    { std::ofstream out(fixture.dir / "work" / "main.cpp"); out << "int main() {}"; }

    AppState app(fixture.client);
    const auto tab_a = app.OpenTab(fixture.Options("a"));
    const auto tab_b = app.OpenTab(fixture.Options("b"));
    REQUIRE(app.HasTab(tab_a));
    REQUIRE(app.HasTab(tab_b));

    minimal::client::MentionQuerySlots slots;
    auto suggest = minimal::client::MakeMentionSuggestor(
        &app, slots, [&](const std::string&) {
            return (fixture.dir / "work").string();   // sessionless scope
        });

    // --- bare '@' on tab A: empty prefix must reach the server -----------
    app.SetFocusedTab(tab_a);
    const auto first = suggest("");
    if (first.has_value()) {
        // A present result is only legal when it is the answer; the old code
        // returned an empty vector here, which is exactly what this case
        // forbids for a non-empty root.
        REQUIRE_FALSE(first->empty());
    }
    // Poll until the answer lands (the RPC runs on the async worker).
    std::optional<std::vector<std::string>> answer;
    const auto deadline = std::chrono::steady_clock::now() + 5s;
    while (std::chrono::steady_clock::now() < deadline) {
        answer = suggest("");
        if (answer.has_value()) break;
        std::this_thread::sleep_for(10ms);
    }
    REQUIRE(answer.has_value());
    REQUIRE(answer->size() == 3);
    CHECK((*answer)[0] == "README.md");
    CHECK((*answer)[1] == "main.cpp");
    CHECK((*answer)[2] == "src/");

    // --- tab B's query must not supersede A's unanswered one -------------
    // Arm a DIFFERENT prefix for B while A's "src" query is in flight, then
    // let A's answer arrive: with the shared slot it was dropped (the slot
    // now belonged to B) and A polled forever.
    app.SetFocusedTab(tab_b);
    CHECK_FALSE(suggest("R").has_value());   // B arms "R"; nothing yet
    app.SetFocusedTab(tab_a);
    CHECK_FALSE(suggest("src").has_value());   // A arms "src"; nothing yet
    // B polls ITS prefix -- must not consume A's eventual answer.
    app.SetFocusedTab(tab_b);
    std::optional<std::vector<std::string>> b_answer;
    const auto b_deadline = std::chrono::steady_clock::now() + 5s;
    while (std::chrono::steady_clock::now() < b_deadline) {
        b_answer = suggest("R");
        if (b_answer.has_value()) break;
        std::this_thread::sleep_for(10ms);
    }
    REQUIRE(b_answer.has_value());
    REQUIRE(b_answer->size() == 1);
    CHECK((*b_answer)[0] == "README.md");

    // A's own query still resolves under the per-tab slot: back on A, poll
    // the SAME "src" prefix and expect src/'s listing, not B's answer.
    app.SetFocusedTab(tab_a);
    std::optional<std::vector<std::string>> a_answer;
    const auto a_deadline = std::chrono::steady_clock::now() + 5s;
    while (std::chrono::steady_clock::now() < a_deadline) {
        a_answer = suggest("src");
        if (a_answer.has_value()) break;
        std::this_thread::sleep_for(10ms);
    }
    REQUIRE(a_answer.has_value());
    REQUIRE(a_answer->size() == 1);
    CHECK((*a_answer)[0] == "src/");
}

TEST_CASE("a command-catalog fetch survives a full RPC queue", "[app_state][rpc_queue]") {
    // RequestListCommands submitted droppable, and its completion is the
    // only thing that clears the catalog slot's in-flight flag: evicted
    // behind a slow worker, that scope's command list never refreshed again.
    ClientFixture fixture;
    fixture.Script("hi");
    fixture.Start();
    AppState app(fixture.client);

    std::promise<void> release;
    auto released = release.get_future().share();
    app.RunOnRpcQueue([released] { released.wait(); });   // holds the worker

    std::promise<void> listed;
    app.RequestListCommands("", (fixture.dir / "work").string(),
                            [&listed](std::optional<v1::ListCommandsResponse>) {
                                listed.set_value();
                            });
    // Enough droppable work to evict everything droppable twice over.
    for (std::size_t i = 0; i < 2 * minimal::client::kRpcQueueCapacity; ++i) {
        app.RunOnRpcQueue([] {}, /*must_run=*/false);
    }
    release.set_value();
    CHECK(listed.get_future().wait_for(kWaitTimeout) == std::future_status::ready);
}

TEST_CASE("MakeMentionSuggestor: no project root answers empty instead of waiting forever",
          "[app_state][mention]") {
    // A sessionless tab with no project root returned "still in flight"
    // without ever asking anything: the editor's query never completed and
    // the redraw pump posted a frame every tick while the caret sat in the
    // @-token.
    ClientFixture fixture;
    fixture.Script("hi");
    fixture.Start();
    AppState app(fixture.client);
    const auto tab = app.OpenTab(fixture.Options("rootless"));
    app.SetFocusedTab(tab);

    minimal::client::MentionQuerySlots slots;
    auto suggest = minimal::client::MakeMentionSuggestor(
        &app, slots, [](const std::string&) { return std::string(); });
    const auto answer = suggest("src");
    REQUIRE(answer.has_value());
    CHECK(answer->empty());
}

TEST_CASE("TabActivityFeed: a new snapshot only when something in it changed",
          "[app_state][tab_activity]") {
    ClientFixture fixture;
    fixture.Script("hi");
    fixture.Start();
    AppState app(fixture.client);
    client::TabActivityFeed feed;

    const auto empty = feed.Get(app);
    CHECK(empty->tabs.empty());
    CHECK(feed.Get(app) == empty);   // nothing changed: the same snapshot

    const auto tab = app.OpenTab(fixture.Options("first"));
    const auto opened = feed.Get(app);
    REQUIRE(opened->tabs.size() == 1);
    CHECK(opened->version > empty->version);
    CHECK(opened->tabs[0].tab_id == tab);
    CHECK(opened->tabs[0].state == "idle");
    CHECK(feed.Get(app) == opened);
}

TEST_CASE("HandleGlobalKey: turn.background with nothing that can move says so on the notice line",
          "[app_state][keybinding_dispatch][notice]") {
    // A press that silently does nothing reads as a broken key: with no
    // running backgroundable tool call the key is still claimed, nothing is
    // sent, and the tab says why. On the shipped default, ctrl+alt+b.
    ClientFixture fixture;
    fixture.Script("hi");
    fixture.Start();

    AppState app(fixture.client);
    const auto tab = app.OpenTab(fixture.Options("first"));

    const auto keys = minimal::client::Keybindings::Load("/nonexistent/minimal-default-keys");
    const auto keymap = minimal::client::ResolvedKeymap::Build(keys);
    REQUIRE(keymap.Unmapped().empty());

    bool show_plugin_modal = false;
    std::vector<minimal::client::plugins::PluginViewEntry> plugin_views;
    std::shared_ptr<ftxui::Component> plugin_modal_child;

    minimal::client::KeyContext ctx{
        app, keymap, tab, tab,
        show_plugin_modal,
        plugin_views, plugin_modal_child,
        [] {}, [] {}, [] {},
        [] {},
        [](const std::string&) {},
        [](const std::string&, minimal::client::CloseAsk) {},
        {}, nullptr, nullptr,
        [](const ftxui::Event&) { return false; }};

    CHECK(minimal::client::HandleGlobalKey(ctx, ftxui::Event::Special("\x1b\x02")));   // ESC ^B
    const auto details = app.GetDetails(tab);
    REQUIRE(details.latest_notice.has_value());
    CHECK(details.latest_notice->message == "no running tool call can move to the background");
}

TEST_CASE("HandleGlobalKey: the shipped defaults leave the prompt's word keys alone",
          "[app_state][keybinding_dispatch][word]") {
    // alt+b was turn.background, alt+f tab.filter_group and alt+left/right
    // group.previous/next: global actions dispatch before the editor, so
    // macOS Option+arrow (ESC b / ESC f, CSI 1;3D/C) never moved the caret.
    // The member moves sit on alt+, alt+. alt+- alt+= alt+0 instead -- and
    // fire there.
    ClientFixture fixture;
    fixture.Script("hi");
    fixture.Start();

    AppState app(fixture.client);
    const auto first = app.OpenTab(fixture.Options("first"));
    (void)app.OpenTab(fixture.Options("second"));
    app.SetFocusedTab(first);

    const auto keys = minimal::client::Keybindings::Load("/nonexistent/minimal-default-keys");
    const auto keymap = minimal::client::ResolvedKeymap::Build(keys);
    bool show_plugin_modal = false;
    std::vector<minimal::client::plugins::PluginViewEntry> plugin_views;
    std::shared_ptr<ftxui::Component> plugin_modal_child;
    std::string focused = first;
    minimal::client::KeyContext ctx{
        app, keymap, focused, focused,
        show_plugin_modal,
        plugin_views, plugin_modal_child,
        [] {}, [] {}, [] {}, [] {},
        [](const std::string&) {},
        [](const std::string&, minimal::client::CloseAsk) {},
        {}, nullptr, nullptr,
        [](const ftxui::Event&) { return false; }};

    for (const char* word_key : {"\x1b" "b", "\x1b" "f", "\x1b" "d", "\x1b\x7f", "\x1b[1;3D",
                                 "\x1b[1;3C", "\x1b[1;5D", "\x1b[1;5C"}) {
        INFO("key bytes: " << word_key + 1);
        CHECK_FALSE(minimal::client::HandleGlobalKey(ctx, ftxui::Event::Special(word_key)));
    }
    CHECK(app.FocusedTabId() == first);

    // The member keys are core's: taken (a sessionless tab has no member to
    // move to, so nothing moves), never left to the editor.
    for (const char* member_key : {"\x1b,", "\x1b.", "\x1b-", "\x1b=", "\x1b" "0"}) {
        INFO("key bytes: " << member_key + 1);
        CHECK(minimal::client::HandleGlobalKey(ctx, ftxui::Event::Special(member_key)));
    }
    CHECK(app.FocusedTabId() == first);
}

TEST_CASE("a run under a session this client drives attaches as a driver; under one it "
          "watches, as an observer",
          "[app_state][unit][observer]") {
    // #116's rule for members: the runs under a unit top this tab drives are
    // its own work -- shown, they take part from the start, as the top does.
    // Under a top the tab only watches (another client's), they watch too.
    UnitFixture unit;
    AppState& app = *unit.app;
    const auto child = unit.NewRun("driven child");
    app.OnSessionLaunched(Launch(child, unit.parent_sid));
    REQUIRE(app.SelectMember(unit.parent_tab, child));
    REQUIRE(WaitFor(app, unit.parent_tab, [](const AppState::TabSnapshot& t) { return t.has_session; }));
    const auto driven = unit.fixture.sessions->Find(child);
    REQUIRE(driven != nullptr);
    // Server side, a driver is what counts as a subscriber (an observer never does).
    CHECK(testing::WaitForDeadline(30s, [&] { return driven->has_subscribers(); }));
    CHECK_FALSE(TabSnap(app, unit.parent_tab)->watching);

    // A session this client did not start in a tab of its own (nothing here
    // drives it), opened here: its tab watches, and so does a run under it,
    // shown.
    const auto stranger = unit.Stranger();
    const auto watched_tab = app.AttachTab(stranger);
    REQUIRE_FALSE(watched_tab.empty());
    REQUIRE(WaitFor(app, watched_tab, [](const AppState::TabSnapshot& t) { return t.watching; }));
    const auto watched_child = unit.NewRunUnder(stranger, "watched child");
    app.OnSessionLaunched(Launch(watched_child, stranger));
    REQUIRE(app.SelectMember(watched_tab, watched_child));
    REQUIRE(WaitFor(app, watched_tab, [](const AppState::TabSnapshot& t) {
        return t.has_session && t.watching;
    }));
    const auto watched = unit.fixture.sessions->Find(watched_child);
    REQUIRE(watched != nullptr);
    // Its stream is attached server-side (an event published there reaches
    // the tab), and does not count as a driver.
    watched->SetPaused(true);
    REQUIRE(WaitForDetails(app, watched_tab,
                           [](const SessionState::Snapshot& s) { return s.paused; }));
    CHECK_FALSE(watched->has_subscribers());
}

TEST_CASE("a tab opened on a live session watches until its first input, which drives",
          "[app_state][observer]") {
    ClientFixture fixture;
    fixture.Script("driven now");
    fixture.Start();
    const auto created = fixture.client->CreateSession(fixture.Options("someone else's"));
    REQUIRE(created.status.ok());
    const auto session = fixture.sessions->Find(created.session_id);
    REQUIRE(session != nullptr);

    AppState app(fixture.client);
    const auto tab = app.AttachTab(created.session_id);
    REQUIRE_FALSE(tab.empty());
    // Watching: the tab says so, and the server does not count it as a driver
    // (a resume elsewhere is not refused for it).
    REQUIRE(WaitFor(app, tab, [](const AppState::TabSnapshot& t) { return t.watching; }));
    CHECK_FALSE(session->has_subscribers());

    // The first message promotes the stream on the spot and runs.
    app.SubmitChatTurn(tab, "hello");
    REQUIRE(WaitFor(app, tab, [](const AppState::TabSnapshot& t) { return !t.watching; }));
    CHECK(testing::WaitForDeadline(30s, [&] { return session->has_subscribers(); }));
    CHECK(testing::WaitForDeadline(30s, [&] {
        return fixture.db->LoadMessages(created.session_id).size() == 2;
    }));
}

TEST_CASE("a tab this client started drives from the start", "[app_state][observer]") {
    ClientFixture fixture;
    fixture.Script("hi");
    fixture.Start();
    AppState app(fixture.client);
    const auto tab = app.OpenTab(fixture.Options("mine"));
    app.SubmitChatTurn(tab, "hello");
    REQUIRE(WaitForSession(app, tab));
    for (const auto& snapshot : app.GetAllTabs()) {
        if (snapshot.tab_id == tab) CHECK_FALSE(snapshot.watching);
    }
}

// --- Reconnecting after the transport died ------------------------------------

namespace {

// The server side of a reconnect: the fixture's server stopped under the
// tabs' streams, and one started again on its socket by the recovery hook --
// over the same registry (the sessions outlived the transport) or, `crashed`,
// over a new one (the server went down with them; the store has them).
struct ServerRestarts {
    explicit ServerRestarts(ClientFixture& f) : fixture(f) {}
    ServerRestarts(const ServerRestarts&) = delete;
    ServerRestarts& operator=(const ServerRestarts&) = delete;
    ~ServerRestarts() {
        if (fixture.server) fixture.server->Shutdown();
        fixture.server.reset();
        if (registry) registry->TerminateAll();
    }

    // Every open stream dies on the transport.
    void Stop() {
        fixture.server->Shutdown();
        fixture.server.reset();
    }

    // AppState::SetServerRecovery's hook: a server when none runs, then the
    // channel and the hold, as the TUI's does.
    grpc::Status Recover() {
        ++recoveries;
        if (fail) return grpc::Status(grpc::StatusCode::UNAVAILABLE, "no server (test)");
        if (!fixture.server) {
            ++starts;
            const plugins::HostRegistries registries{.tools = &fixture.tools,
                                                     .providers = &fixture.providers,
                                                     .commands = &fixture.commands,
                                                     .observers = fixture.observers.get()};
            agent::SessionRegistry* sessions = fixture.sessions.get();
            if (crashed) {
                registry = std::make_unique<agent::SessionRegistry>(
                    *fixture.presets, rpc::FinishSessionWiring, registries, *fixture.db,
                    agent::LoopConfig{}, common::DefaultLogger(), fixture.attach_guard);
                sessions = registry.get();
            }
            rpc::SessionServiceImpl::Options options;
            options.presets = fixture.presets.get();
            services.push_back(std::make_unique<rpc::SessionServiceImpl>(
                *sessions, *fixture.db, config::SettingsConfig{}, common::DefaultLogger(),
                registries, std::move(options)));
            fixture.server = std::make_unique<rpc::Server>(*services.back(), fixture.socket,
                                                           fixture.shutdown_grace);
            if (!fixture.server->listening()) {
                return grpc::Status(grpc::StatusCode::UNAVAILABLE, "did not listen (test)");
            }
        }
        return fixture.client->Reconnect(10s);
    }

    ClientFixture& fixture;
    std::atomic<bool> fail{false};
    bool crashed = false;
    std::atomic<int> recoveries{0};
    std::atomic<int> starts{0};
    std::unique_ptr<agent::SessionRegistry> registry;   // a crash's
    std::vector<std::unique_ptr<rpc::SessionServiceImpl>> services;
};

// Past every backoff: a pass at this time finds each waiting attempt due.
std::chrono::steady_clock::time_point Later() {
    return std::chrono::steady_clock::now() + std::chrono::hours(1);
}

std::string NoticeText(AppState& app, const std::string& tab) {
    const auto details = app.GetDetails(tab);
    if (details.persistent_notice) return details.persistent_notice->message;
    return details.latest_notice ? details.latest_notice->message : "";
}

// The notice is raised just after the state a test waits on: waited for too.
bool WaitForNotice(AppState& app, const std::string& tab, const std::string& part) {
    return testing::WaitForDeadline(kWaitTimeout, [&] {
        return NoticeText(app, tab).find(part) != std::string::npos;
    });
}

bool WaitForStored(ClientFixture& fixture, const std::string& session_id, std::size_t n) {
    return testing::WaitForDeadline(kWaitTimeout, [&] {
        return fixture.db->LoadMessages(session_id).size() >= n;
    });
}

// A tab with a session whose first turn ran to its end.
std::string TabWithSession(AppState& app, ClientFixture& fixture, const std::string& name) {
    const auto tab = app.OpenTab(fixture.Options(name));
    REQUIRE(app.SubmitChatTurn(tab, "hello from " + name));
    REQUIRE(WaitForSession(app, tab));
    REQUIRE(WaitForStored(fixture, SessionIdOf(app, tab), 2));
    REQUIRE(WaitFor(app, tab, [](const AppState::TabSnapshot& t) {
        return t.state == SessionStateKind::Idle || t.state == SessionStateKind::Done;
    }));
    return tab;
}

bool HasStream(AppState& app, const std::string& tab) {
    for (const auto& snapshot : app.GetAllTabs()) {
        if (snapshot.tab_id == tab) return snapshot.has_session;
    }
    return false;
}

bool Reconnected(AppState& app, const std::string& tab) {
    return testing::WaitForDeadline(kWaitTimeout, [&] {
        return !app.TabReconnecting(tab) && HasStream(app, tab);
    });
}

}  // namespace

TEST_CASE("a tab whose stream died under a live server re-attaches and drives again",
          "[app_state][reconnect]") {
    ClientFixture fixture;
    fixture.shutdown_grace = 0ms;
    fixture.ScriptTwo("first reply", "second reply");
    fixture.Start();
    ServerRestarts restarts(fixture);
    AppState app(fixture.client);
    app.SetServerRecovery([&restarts] { return restarts.Recover(); });

    const auto tab = TabWithSession(app, fixture, "a");
    const auto sid = SessionIdOf(app, tab);
    const auto session = fixture.sessions->Find(sid);
    REQUIRE(session != nullptr);

    restarts.Stop();
    REQUIRE(testing::WaitForDeadline(kWaitTimeout, [&] { return app.TabReconnecting(tab); }));
    CHECK(WaitForNotice(app, tab, "reconnecting"));
    CHECK_FALSE(HasStream(app, tab));

    REQUIRE(app.ReconnectSlots(Later()));
    REQUIRE(Reconnected(app, tab));
    REQUIRE(WaitForNotice(app, tab, "reconnected"));
    CHECK(restarts.starts == 1);
    CHECK(SessionIdOf(app, tab) == sid);
    // Attached, not resumed: the session that ran is the one it reached.
    CHECK(fixture.sessions->Find(sid) == session);
    CHECK(NoticeText(app, tab).find("resumed") == std::string::npos);
    // It drove before, so it drives again: promoted at once, no input needed.
    CHECK(testing::WaitForDeadline(kWaitTimeout, [&] { return session->has_subscribers(); }));
    CHECK(WaitFor(app, tab, [](const AppState::TabSnapshot& t) { return !t.watching; }));

    REQUIRE(app.SubmitChatTurn(tab, "second message"));
    CHECK(WaitForStored(fixture, sid, 4));
}

TEST_CASE("tabs whose server went down start one server and resume each session",
          "[app_state][reconnect]") {
    ClientFixture fixture;
    fixture.shutdown_grace = 0ms;
    fixture.ScriptSteps({testing::TextResponse("a reply"), testing::TextResponse("b reply"),
                         testing::TextResponse("c reply")});
    fixture.Start();
    ServerRestarts restarts(fixture);
    restarts.crashed = true;
    AppState app(fixture.client);
    app.SetServerRecovery([&restarts] { return restarts.Recover(); });

    std::vector<std::string> tabs;
    std::vector<std::string> sessions;
    for (const char* name : {"a", "b", "c"}) {
        tabs.push_back(TabWithSession(app, fixture, name));
        sessions.push_back(SessionIdOf(app, tabs.back()));
    }

    restarts.Stop();
    for (const auto& tab : tabs) {
        REQUIRE(testing::WaitForDeadline(kWaitTimeout, [&] { return app.TabReconnecting(tab); }));
    }
    REQUIRE(app.ReconnectSlots(Later()));
    for (std::size_t i = 0; i < tabs.size(); ++i) {
        INFO("tab " << i);
        REQUIRE(Reconnected(app, tabs[i]));
        CHECK(SessionIdOf(app, tabs[i]) == sessions[i]);
        CHECK(WaitForNotice(app, tabs[i], "resumed"));
        // Live again, in the server that came back.
        CHECK(restarts.registry->Find(sessions[i]) != nullptr);
    }
    // One job for the three, one server for the three.
    CHECK(restarts.recoveries == 1);
    CHECK(restarts.starts == 1);
}

TEST_CASE("a reconnect that keeps failing gives up after its attempts; input starts it over",
          "[app_state][reconnect]") {
    ClientFixture fixture;
    fixture.shutdown_grace = 0ms;
    fixture.ScriptTwo("first reply", "second reply");
    fixture.Start();
    ServerRestarts restarts(fixture);
    restarts.fail = true;
    AppState app(fixture.client);
    app.SetServerRecovery([&restarts] { return restarts.Recover(); });
    const auto tab = TabWithSession(app, fixture, "a");
    const auto sid = SessionIdOf(app, tab);

    restarts.Stop();
    REQUIRE(testing::WaitForDeadline(kWaitTimeout, [&] { return app.TabReconnecting(tab); }));
    for (int attempt = 1; attempt < client::kReconnectMaxAttempts; ++attempt) {
        INFO("attempt " << attempt);
        REQUIRE(app.ReconnectSlots(Later()));
        REQUIRE(WaitForNotice(app, tab, "attempt " + std::to_string(attempt) + " of"));
        // The job let it go: due again once its wait is over.
        REQUIRE(testing::WaitForDeadline(kWaitTimeout, [&] { return app.ReconnectDue(Later()); }));
    }
    REQUIRE(app.ReconnectSlots(Later()));
    REQUIRE(WaitForNotice(app, tab, "could not reconnect"));
    CHECK(restarts.recoveries == client::kReconnectMaxAttempts);
    CHECK(WaitFor(app, tab, [](const AppState::TabSnapshot& t) {
        return t.state == SessionStateKind::Error;
    }));
    CHECK_FALSE(app.ReconnectDue(Later()));
    CHECK_FALSE(app.ReconnectSlots(Later()));

    // The manual retry: the message is refused (kept by the caller), and the
    // attempts start over.
    CHECK_FALSE(app.SubmitChatTurn(tab, "are you back?"));
    CHECK(app.ReconnectDue(std::chrono::steady_clock::now()));
    restarts.fail = false;
    REQUIRE(app.ReconnectSlots(Later()));
    REQUIRE(Reconnected(app, tab));
    REQUIRE(app.SubmitChatTurn(tab, "second message"));
    CHECK(WaitForStored(fixture, sid, 4));
    // The refused message never went out.
    for (const auto& row : fixture.db->LoadMessages(sid)) {
        CHECK(llm::TextOf(row.message.content) != "are you back?");
    }
}

TEST_CASE("a turn in flight when the stream died is neither sent again nor joined by input "
          "typed meanwhile",
          "[app_state][reconnect]") {
    ClientFixture fixture;
    fixture.shutdown_grace = 0ms;
    auto release = std::make_shared<std::promise<void>>();
    std::shared_future<void> released = release->get_future().share();
    auto provider_calls = std::make_shared<std::atomic<int>>(0);
    fixture.providers.Register("fake", [released, provider_calls](const llm::ProviderConfig&) {
        auto provider = std::make_unique<testing::FakeLlmProvider>();
        provider->PushResponseDuring(testing::TextResponse("the reply"),
                                     [released, provider_calls] {
                                         ++*provider_calls;
                                         released.wait();
                                     });
        return provider;
    });
    fixture.Start();
    ServerRestarts restarts(fixture);
    // Whatever happens below, the turn's worker is let go before the
    // servers and the sessions are torn down.
    struct Release {
        std::shared_ptr<std::promise<void>> promise;
        bool done = false;
        void Now() {
            if (!done) promise->set_value();
            done = true;
        }
        ~Release() { Now(); }
    } let_go{release};
    AppState app(fixture.client);
    app.SetServerRecovery([&restarts] { return restarts.Recover(); });

    const auto tab = app.OpenTab(fixture.Options("mid-turn"));
    REQUIRE(app.SubmitChatTurn(tab, "the question"));
    REQUIRE(WaitForSession(app, tab));
    const auto sid = SessionIdOf(app, tab);
    REQUIRE(testing::WaitForDeadline(kWaitTimeout, [&] { return *provider_calls == 1; }));

    restarts.Stop();
    REQUIRE(testing::WaitForDeadline(kWaitTimeout, [&] { return app.TabReconnecting(tab); }));
    // Refused, not queued behind the reconnect.
    CHECK_FALSE(app.SubmitChatTurn(tab, "typed while disconnected"));
    CHECK(WaitForNotice(app, tab, "reconnecting"));

    REQUIRE(app.ReconnectSlots(Later()));
    REQUIRE(Reconnected(app, tab));
    // The server's word on the re-attach: the turn still runs.
    REQUIRE(WaitFor(app, tab, [](const AppState::TabSnapshot& t) {
        return t.state == SessionStateKind::Working || t.state == SessionStateKind::Thinking;
    }));
    let_go.Now();
    REQUIRE(WaitForStored(fixture, sid, 2));
    REQUIRE(WaitFor(app, tab, [](const AppState::TabSnapshot& t) {
        return t.state == SessionStateKind::Idle || t.state == SessionStateKind::Done;
    }));
    CHECK(*provider_calls == 1);
    const auto rows = fixture.db->LoadMessages(sid);
    REQUIRE(rows.size() == 2);
    CHECK(llm::TextOf(rows[0].message.content) == "the question");
    CHECK(llm::TextOf(rows[1].message.content) == "the reply");
}

TEST_CASE("a client's hold is taken again on the server a reconnect reaches",
          "[app_state][reconnect]") {
    ClientFixture fixture;
    fixture.shutdown_grace = 0ms;
    fixture.Start();
    ServerRestarts restarts(fixture);
    REQUIRE(fixture.client->HoldServer(10s).ok());
    CHECK(fixture.client->HoldServer(10s).error_code() == grpc::StatusCode::FAILED_PRECONDITION);

    restarts.Stop();
    REQUIRE(restarts.Recover().ok());
    REQUIRE(restarts.services.size() == 1);
    CHECK(testing::WaitForDeadline(kWaitTimeout, [&] {
        return restarts.services.back()->attached_clients() == 1;
    }));
    // A hold still live is left as it is.
    CHECK(fixture.client->Reconnect(10s).ok());
    CHECK(restarts.services.back()->attached_clients() == 1);
}

TEST_CASE("a question open when the stream died comes back on the re-attach and is answered there",
          "[app_state][reconnect][permission]") {
    ClientFixture fixture;
    fixture.shutdown_grace = 0ms;
    fixture.tools.Register(std::make_unique<testing::FakeTool>("bash", "ran it"));
    fixture.ScriptSteps({testing::ToolUseResponse("call-1", "bash", {{"command", "make"}}),
                         testing::TextResponse("done")});
    fixture.Start();
    ServerRestarts restarts(fixture);
    AppState app(fixture.client);
    app.SetServerRecovery([&restarts] { return restarts.Recover(); });

    const auto tab = app.OpenTab(fixture.Options("asked"));
    REQUIRE(app.SubmitChatTurn(tab, "build it"));
    REQUIRE(WaitForDetails(app, tab, [](const SessionState::Snapshot& s) {
        return s.pending_permission.has_value();
    }));
    const auto sid = SessionIdOf(app, tab);

    // Nothing can answer it on the dead stream: it goes with it...
    restarts.Stop();
    REQUIRE(testing::WaitForDeadline(kWaitTimeout, [&] { return app.TabReconnecting(tab); }));
    REQUIRE(WaitForDetails(app, tab, [](const SessionState::Snapshot& s) {
        return !s.pending_permission.has_value();
    }));

    // ... and the server, still waiting on it, asks again on the new one.
    REQUIRE(app.ReconnectSlots(Later()));
    REQUIRE(Reconnected(app, tab));
    REQUIRE(WaitForDetails(app, tab, [](const SessionState::Snapshot& s) {
        return s.pending_permission.has_value();
    }));
    const auto pending = app.GetDetails(tab).pending_permission;
    REQUIRE(pending.has_value());
    app.AnswerPermission(sid, pending->request_id, v1::PERMISSION_DECISION_ALLOW, {});
    CHECK(WaitForStored(fixture, sid, 4));
}
