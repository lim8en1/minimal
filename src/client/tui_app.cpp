// The interactive TUI (TuiApp, tui_app.hpp): builds the environment, the
// frame, the modal stack and the key dispatch, then runs the FTXUI loop. The
// client-side /-command table lives in tui_commands.cpp.

#include "tui_app.hpp"

#include <algorithm>
#include <chrono>
#include <cstdio>
#include <filesystem>
#include <type_traits>

#include <ftxui/component/component.hpp>
#include <ftxui/component/event.hpp>
#include <ftxui/dom/elements.hpp>

#include "client_entry.hpp"
#include "minimal/client/config_file_io.hpp"
#include "minimal/client/plugins/plugin_discovery.hpp"
#include "minimal/client/sdk/chat_model.hpp"
#include "minimal/client/sdk/policy.hpp"
#include "minimal/client/plugins/host_seams.hpp"
#include "minimal/client/sdk/theme.hpp"
#include "minimal/client/server_spawn.hpp"
#include "minimal/client/ui_config.hpp"
#include "minimal/client/keymap_help_model.hpp"
#include "minimal/client/startup_warnings.hpp"
#include "minimal/client/view/modal_host.hpp"
#include "minimal/common/config_paths.hpp"
#include "minimal/common/logger.hpp"
#include "minimal/common/read_file.hpp"
#include "minimal/client/ui_policy.hpp"

namespace minimal::client::app {

namespace {
// --- TUI --------------------------------------------------------------------
//
// Frame assembly (ARCHITECTURE.md "TUI layout"): tab bar / session view /
// optional running-tools panel / status bar, plus a modal layer.
//
// THE BRIDGE: gRPC reader threads never touch FTXUI objects. They mutate
// SessionState/AppState (plain, mutex-guarded state), and a 20 Hz pump posts a
// custom event into the screen loop so it redraws from a snapshot. Every
// component below READS state; nothing on the loop thread waits on the
// reader, and nothing on the reader waits on the loop. Unary RPCs that used
// to run ON the loop thread (RequestScrollback -- née RefreshScrollback,
// SuggestPaths) instead go through AppState's async RPC worker
// (rpc_queue.hpp): Submit() returns immediately, the job runs off-thread and
// publishes into SessionState/AppState the same way a reader thread does.
// That worker is joined explicitly (app_->StopRpcQueue(), in Shutdown, right
// after the pump) rather than left detached, for the same teardown-ordering
// reason the reader/writer threads are joined rather than detached: a job's
// completion touches state that DetachAllTabs() is about to tear down.
//
// Keybindings: every action is dispatched through keybindings.json (the file
// is the config); the table below only maps a key NAME to the byte sequences a
// terminal may send for it. A name the terminal cannot encode matches nothing,
// which is exactly what remapping exists for -- and what the startup warning
// names.

std::vector<CommandCatalogEntry> ToCatalogEntries(const v1::ListCommandsResponse& response) {
    std::vector<CommandCatalogEntry> entries;
    for (const auto& info : response.commands()) {
        entries.push_back({info.name(), info.summary(), info.runs_beside_turn(),
                           info.kind() == v1::COMMAND_KIND_PROMPT_SHORTHAND,
                           info.requires_session(), info.sensitive_args()});
    }
    return entries;
}

}  // namespace

int RunTui(const ParsedArgs& args) { return TuiApp(args).Run(); }

SessionClient::CreateOptions TuiApp::NewTabOptions() const {
    auto opts = DefaultCreateOptions();
    if (!args_.headless.agent_preset.empty() || !args_.headless.model.empty()) {
        // Explicit flags are a decision made now: sent as such, never
        // softened, and the remembered pick is not consulted.
        opts.agent_preset = args_.headless.agent_preset;
        opts.model = args_.headless.model;
        return opts;
    }
    if (last_selection_) {
        const auto last = last_selection_->For(opts.project_root);
        opts.agent_preset = last.agent;
        opts.model = last.model;
        opts.remembered_selection = !last.agent.empty() || !last.model.empty();
    }
    return opts;
}

int TuiApp::Run() {
    // Startup's logged warnings (startup_warnings.hpp) go to stderr before
    // the screen is taken, below -- or, on a start that fails first, before
    // the exit: they may say why.
    struct ReleaseOnExit {
        ~ReleaseOnExit() { ReleaseStartupWarnings(); }
    } release_on_exit;
    if (const int code = Connect(); code != kOk) return code;
    if (!BuildEnvironment()) {
        Shutdown();
        return kUnavailable;
    }
    BuildState();
    RegisterClientCommands();
    BuildEditor();
    BuildModals();
    BuildFrame();
    StartBackground();

    ReleaseStartupWarnings();
    try {
        screen_.Loop(final_tree_);
    } catch (const std::exception& error) {
        Shutdown();
        common::DefaultLogger().error("tui: escaping exception: {}", error.what());
        std::fprintf(stderr, "minimal: internal error: %s\n", error.what());
        return kInternalError;
    } catch (...) {
        Shutdown();
        common::DefaultLogger().error("tui: escaping non-standard exception");
        std::fprintf(stderr, "minimal: internal error (non-standard exception)\n");
        return kInternalError;
    }
    Shutdown();
    return kOk;
}

// --- startup ------------------------------------------------------------------

int TuiApp::Connect() {
    server_target_ =
        args_.headless.server.empty() ? DefaultServerTarget() : args_.headless.server;
    const std::string& target = server_target_;

    // The same connect (auto-spawn first, 5 s wait) as the headless paths.
    client_ = ConnectOrReport(target, args_.headless.autospawn,
                              args_.headless.allow_version_mismatch);
    if (!client_) return kUnavailable;

    // The startup --resume probe: resolve the target session BEFORE the UI is
    // built, so a bad id fails fast with a clear line instead of an empty TUI.
    // What is kept from the summary is exactly what the attach step needs:
    // liveness (attach vs revive). A child session opens like any other.
    if (!args_.headless.resume_session_id.empty()) {
        const auto found = client_->GetSession(args_.headless.resume_session_id);
        if (found.status.error_code() == grpc::StatusCode::NOT_FOUND) {
            std::fprintf(stderr, "no such session: %s\n",
                         args_.headless.resume_session_id.c_str());
            std::fprintf(stderr, "list stored sessions with: minimal sessions list\n");
            return kUnavailable;
        }
        if (!found.status.ok()) {
            std::fprintf(stderr, "could not look up session %s: %s\n",
                         args_.headless.resume_session_id.c_str(),
                         found.status.error_message().c_str());
            return kUnavailable;
        }
        startup_resume_ = found.summary;
    }

    // The /-command catalog: SEEDED with one fetch at connect (the startup
    // project root), so the very first `/` has something to show; from then
    // on PULLED per tab scope by CommandCatalogCache (BuildState) -- every
    // read answers from the last known list and, at most every 2 s,
    // refetches in the background. So a command file added to the project
    // mid-run appears the next time autocomplete or /help opens, and a tab in
    // a different project lists that project's commands. Started only once
    // the resume probe has passed (an early return would otherwise wait out
    // the call in ~TuiApp), it runs concurrently with the trust status and
    // the client plugin load and is collected in BuildEditor: those used to
    // run one after another before the first frame.
    seed_catalog_fetch_ = std::async(std::launch::async,
                                     [client = client_, root = CurrentProjectRootOrEmpty()] {
                                         return client->ListCommands(root);
                                     });

    // "Trust this directory?" -- for the project the first session will run
    // in: a resumed session keeps its stored root. A server without the
    // endpoint (another build) or a failed call asks nothing: the question
    // is a convenience over /trust-directory, never a gate. Fetched alongside
    // the plugin load and collected in BuildModals -- still before the first
    // frame, so the question is up before anything can be sent.
    const std::string trust_root = startup_resume_ ? startup_resume_->project_root()
                                                   : CurrentProjectRootOrEmpty();
    // A root that JSON cannot carry (not UTF-8) is not asked about: a
    // replaced path would ask about -- and record -- a different directory,
    // and a throw here would abort startup over a convenience question.
    std::string trust_request;
    if (!trust_root.empty()) {
        try {
            trust_request = nlohmann::json{{"project_root", trust_root}}.dump();
        } catch (const nlohmann::json::exception& error) {
            common::DefaultLogger().warn("tui: not asking about trust for {}: {}", trust_root,
                                         error.what());
        }
    }
    if (!trust_request.empty()) {
        startup_trust_fetch_ = std::async(
            std::launch::async,
            [client = client_, trust_request]() -> std::optional<TrustQuestion> {
                const auto status = client->PluginCall("trust", "status", trust_request);
                if (!status.status.ok()) return std::nullopt;
                return TrustQuestionFrom(status.payload);
            });
    }
    return kOk;
}

bool TuiApp::BuildEnvironment() {
    // ORDER MATTERS -- see tui_bootstrap.hpp/.cpp for the full sequence
    // (ui.json -> grammars -> plugin load -> collisions -> theme ->
    // keybindings -> status format -> highlighter/renderer/engine -> chat
    // surface). On failure, plugins loaded before it may already hold
    // subscribe streams on worker threads: Shutdown() cancels them so
    // `env_`'s teardown (its feeds join those workers) cannot wait on a
    // stream nobody ends.
    return BuildTuiEnvironment(*client_, env_);
}

void TuiApp::BuildState() {
    app_ = std::make_shared<AppState>(client_);
    app_->SetPluginAttention(&env_.attention_state);
    // A tab whose stream died on the transport reconnects on its own
    // (AppState::ReconnectSlots); this brings a server back first, once for
    // every tab due: the startup's auto-spawn when none is running, then
    // the channel and the hold.
    app_->SetServerRecovery([client = client_, target = server_target_,
                             autospawn = args_.headless.autospawn] {
        SpawnOptions spawn;
        spawn.enabled = autospawn;
        return ReconnectServer(*client, target, spawn, [](const std::string& line) {
            common::DefaultLogger().info("reconnect: {}", line);
        });
    });

    command_catalog_cache_.emplace(
        CommandCatalogCache::Entries{},   // the client's own: SetClientSide, once the router is built
        [app = app_](const std::string& session_id, const std::string& project_root,
                     std::function<void(std::optional<CommandCatalogCache::Entries>)> done) {
            app->RequestListCommands(
                session_id, project_root,
                [done = std::move(done)](std::optional<v1::ListCommandsResponse> response) {
                    if (!response) return done(std::nullopt);
                    done(ToCatalogEntries(*response));
                });
        });

    // Memory bounds (track R2): ui.json's values, or the built-in defaults
    // (SetUiBounds treats 0 as "keep the default"). Applied before any tab can
    // open -- the startup resume below included -- so every SessionState
    // starts bounded: bounds are taken at tab construction.
    app_->SetUiBounds(env_.ui.scrollback_window_max_messages, env_.ui.tool_output_buffer_bytes);

    // THE STARTUP RESUME, on the probed session (Connect's probe, before the
    // UI was built). LIVE opens the whole tab group -- the session plus every
    // live subagent child (AttachSessionGroup); anything else REVIVES the
    // stored transcript into a fresh root group (ResumeTab), the picker's own
    // stale-liveness fallthrough. "" from the live path means the session
    // ended between probe and attach; resume is then the remaining option,
    // and its failure is visible as an Error tab, never silent. Either way
    // the tab focuses itself (focus-if-empty), so no separate SetFocusedTab
    // is needed here.
    //
    // On the RPC worker, like the picker's opens: the attach/revive RPCs
    // (CreateSession, a paged ListSessions) carry multi-second deadlines, and
    // the first frame no longer waits for them -- the tab appears when they
    // land. A message or command submitted before then would open a fresh
    // tab instead of reaching the resumed session, so it is held back
    // (HeldForStartupResume) until the job ends.
    if (startup_resume_) {
        startup_resume_pending_.store(true, std::memory_order_release);
        app_->RunOnRpcQueue([this, app = app_.get(), resume = *startup_resume_] {
            // Cleared however the job ends: the queue logs and swallows a
            // throw, and a flag left set would hold every later submission.
            struct ClearPending {
                std::atomic<bool>& pending;
                ~ClearPending() { pending.store(false, std::memory_order_release); }
            } clear{startup_resume_pending_};
            const std::string& session_id = resume.session_id();
            if (!resume.is_live() ||
                app->AttachSessionGroup(session_id, resume.root_session_id()).empty()) {
                (void)app->ResumeTab(session_id);
            }
        });
        startup_resume_ = std::nullopt;
    }
    // The server serves model lists from its persisted discovery cache and
    // fetches nothing on its own; an interactive start is what asks it to
    // refresh the stale ones, in the background (headless runs never do, so
    // a burst of them neither waits on nor rate-limits a catalog). The
    // answer is not needed: the picker lists afresh when opened.
    app_->RunOnRpcQueue(
        [client = client_] {
            (void)client->ListModels({.refresh_discovery_in_background = true});
        },
        /*must_run=*/false, AppState::RpcLane::kBulk);
    // The focus seam's target, now that AppState exists (host_seams.hpp:
    // plugin load ran before app construction, so the provider attaches here).
    // Plugins captured the provider POINTER at registration; anything they
    // read through it happens later, so the attach is never raced.
    env_.host_focus_provider->Attach(app_.get());
    // Its reads too: they answer from TUI state built from here on, and are
    // only ever called on the UI thread.
    env_.host_focus_provider->AttachReads(
        {.key_bindings = [this] { return KeyBindingsForPlugins(); },
         .command_catalog = [this] { return CatalogForPlugins(); },
         .theme_names = [this] { return ListThemeNames(); },
         .activity = [this] { return activity_feed_.Get(*app_); },
         .client_plugins = [this] { return env_.client_plugins; },
         .model_catalog =
             [feed = model_catalog_] {
                 const std::lock_guard lock(feed->mutex);
                 return feed->status;
             },
         .last_key =
             [this] {
                 return tab_maintenance_ ? tab_maintenance_->LastKeyAt()
                                         : std::optional<std::chrono::steady_clock::time_point>{};
             }});
    // The server-wide state its presence stream reports: what the status
    // bar's model-metadata indicator and an open model picker read. A change
    // asks for a frame. Removed in Shutdown, before the provider it redraws
    // through goes away.
    client_->SetPresenceListener([feed = model_catalog_,
                                  provider = env_.host_focus_provider.get()](
                                     const v1::PresenceEvent& event) {
        {
            const std::lock_guard lock(feed->mutex);
            feed->status.fetches.assign(event.model_metadata_fetches().begin(),
                                        event.model_metadata_fetches().end());
            feed->status.generation = event.model_catalog_generation();
        }
        provider->RequestRedraw();
    });

    // FULLSCREEN ALTERNATE SCREEN (screen_), not TerminalOutput: the
    // alternate buffer is repaint-safe on terminal resize. TerminalOutput
    // repaints the PRIMARY screen by cursor arithmetic over the previous
    // frame, and a resize reflows the text ftxui still thinks it owns --
    // every repaint then re-stamps stale frame fragments (old tab-bar lines,
    // typed text) as "junk" above the live frame. Any out-of-band
    // stdout/stderr write would desync it the same way.
    //
    // ftxui 7 force-handles Ctrl+C by default -- it exits the loop and
    // re-raises SIGINT EVEN when a component consumes the event -- which
    // defeats this client's busy-cancel and quit confirmation. The client's
    // own dispatch (keybinding_dispatch.cpp) must see Ctrl+C first.
    screen_.ForceHandleCtrlC(false);
    // The pump stops before the loop is told to end: once Loop returns,
    // FTXUI's uninstall closes the wakeup pipe a PostEvent from the pump
    // writes to (a data race, and a byte into whatever reuses the fd). Quit
    // is asked on the UI thread, never the pump's.
    quit_ = [this, exit = screen_.ExitLoopClosure()] {
        StopPump();
        exit();
    };

    // Up-arrow recall survives restarts (data dir, beside the client log).
    try {
        prompt_history_.PersistTo(common::DataDir() / "prompt_history.json");
    } catch (const std::exception& error) {   // no $HOME: recall stays per-run
        common::DefaultLogger().warn("prompt history not persisted: {}", error.what());
    }

    // The last agent/model pick, per project: recorded whenever the user
    // stages one (picker or /agent, /model), applied to every new tab, and
    // forgotten when the server can no longer honor it.
    try {
        last_selection_ =
            std::make_shared<const LastSelectionStore>(common::DataDir() / "last_selection.json");
    } catch (const std::exception& error) {
        common::DefaultLogger().warn("last agent/model pick not remembered: {}", error.what());
    }
    if (last_selection_) {
        const std::string root = CurrentProjectRootOrEmpty();
        std::shared_ptr<const LastSelectionStore> store = last_selection_;
        app_->SetSelectionHooks(AppState::SelectionHooks{
            [store, root](const std::optional<std::string>& agent,
                          const std::optional<std::string>& model) {
                store->Record(root, agent, model);
            },
            [store = std::move(store), root](bool agent, bool model) {
                store->Forget(root, agent, model);
            },
        });
    }

    // T2: @-mention suggestions used to run SuggestPaths synchronously, on
    // the loop thread, from inside the prompt editor's own Renderer -- a
    // merely slow server stalled every keystroke after '@' for up to the
    // RPC's 250 ms deadline. The suggestor's contract (prompt_editor.hpp's
    // MentionSuggestor) is "nullopt = still waiting, poll again next frame";
    // the mechanics live in MakeMentionSuggestor (prompt_editor.cpp): one
    // in-flight slot PER TAB (MentionQuerySlots). Sessioned tabs query by
    // session id (the server resolves the root); a sessionless tab scopes to
    // the TUI's cwd, the root its first message would create the session
    // with.
    suggest_ = MakeMentionSuggestor(app_.get(), mention_slots_, [](const std::string&) {
        return CurrentProjectRootOrEmpty();
    });
}

void TuiApp::BuildEditor() {
    // The catalog lists the table's own commands after every server list;
    // seeded only now that the table is complete.
    command_catalog_cache_->SetClientSide(command_router_.CatalogEntries());
    if (seed_catalog_fetch_.valid()) {
        const auto listed = seed_catalog_fetch_.get();
        if (listed.status.ok()) {
            command_catalog_cache_->Seed({}, CurrentProjectRootOrEmpty(),
                                         ToCatalogEntries(listed.response));
        } else {
            // Not fatal -- the cache refetches on the first read -- but said:
            // until a list lands, a server command typed on a sessionless tab
            // can only be answered "not listed yet".
            common::DefaultLogger().warn("tui: listing the server's commands at startup failed: {}",
                                         listed.status.error_message());
        }
    }

    // Per-tab prompt editors (prompt_host.hpp): the slot's factory makes one
    // per tab -- a draft, its suggestion list and debounce are THAT tab's --
    // all over this one host (every call acts on the focused tab) and the
    // ONE shared recall timeline. The host component swaps the focused tab's
    // editor in live, at render AND event time (a key in the same frame as a
    // tab switch lands in the tab focused at event time -- the rule the
    // submit paths follow via FocusedOrNewTab); "" serves the empty app.
    prompt_history_.SetCatalog([this] { return CurrentCatalog(); });
    editor_actions_ = env_.registries.prompt_editor.get()->Actions();
    for (auto& action : env_.chat_surface->Actions()) {
        chat_action_ids_.push_back(action.id);
        editor_actions_.push_back(std::move(action));
    }
    prompt_editors_.SetBuilder([this] {
        return env_.registries.prompt_editor.get()->Make(*this, *env_.theme);
    });
    editor_ = MakePerTabPromptEditor(prompt_editors_, [this] { return app_->FocusedTabId(); });
}

// --- PromptEditorHost ---------------------------------------------------------

std::shared_ptr<const std::vector<CommandCatalogEntry>> TuiApp::Commands() {
    const auto catalog = CurrentCatalog();
    if (catalog == nullptr) return nullptr;
    const bool sessioned = !app_->FocusedSessionId().empty();
    // Rebuilt only when an input changed: the editor polls this per frame
    // and reads a new pointer as a new list.
    if (catalog != editor_catalog_.source || sessioned != editor_catalog_.sessioned ||
        editor_catalog_.usable == nullptr) {
        editor_catalog_ = {catalog, sessioned,
                           std::make_shared<const std::vector<CommandCatalogEntry>>(
                               CatalogForPlugins())};
    }
    return editor_catalog_.usable;
}

std::optional<std::vector<std::string>> TuiApp::Mentions(const std::string& prefix) {
    return suggest_(prefix);
}

bool TuiApp::Matches(std::string_view action, const ftxui::Event& event) const {
    return env_.keymap.Matches(action, event);
}

void TuiApp::RequestRedraw() { env_.host_focus_provider->RequestRedraw(); }

// --- ChatHost -------------------------------------------------------------------

const plugins::MessageRendererRegistry& TuiApp::MessageRenderers() const {
    return env_.registries.message_renderers;
}
const plugins::ToolResultRendererRegistry& TuiApp::ToolRenderers() const {
    return env_.registries.tool_renderers;
}
const plugins::DisplayRendererRegistry& TuiApp::DisplayRenderers() const {
    return env_.registries.display_renderers;
}
const plugins::MarkdownEngine& TuiApp::Markdown() const { return *env_.engine; }
std::string TuiApp::KeyFor(std::string_view action) const {
    return env_.keybindings.KeyFor(std::string(action));
}
// A pane's id is its VIEW id (one per session shown): the AppState calls
// below resolve a view id as they do a tab id (SlotForLocked).
void TuiApp::CancelQueued(const std::string& view_id, std::uint64_t turn_id) {
    // 0 is a message the server has not acknowledged yet: no turn to name
    // (ChatHost::CancelQueued). Sent, it came back "not removed" and the
    // tab showed an error for a message never cancelled.
    if (turn_id == 0) return;
    // The view's session, resolved at click time (a pane may predate it).
    app_->SendCancelQueuedTurnByTab(view_id, turn_id);
}
void TuiApp::Notice(const std::string& view_id, const std::string& text) {
    app_->TabNotice(view_id, text);
}

std::unique_ptr<plugins::ChatPane> TuiApp::MakeChatPane(const std::string& view_id) {
    std::unique_ptr<plugins::ChatPane> pane;
    GuardChat([&] { pane = env_.chat_surface->Make(*this, view_id, *env_.theme); });
    return pane;
}

plugins::ChatPane* TuiApp::PaneOf(const std::string& view_id) {
    const auto it = tab_ui_.find(view_id);
    return it != tab_ui_.end() ? it->second.chat.get() : nullptr;
}

void TuiApp::GuardChat(const std::function<void()>& call) {
    // Plugin code: a throw is logged and that one call dropped, never the TUI.
    try {
        call();
    } catch (const std::exception& error) {
        common::DefaultLogger().error("chat view threw: {}", error.what());
    } catch (...) {
        common::DefaultLogger().error("chat view threw a non-standard exception");
    }
}

void TuiApp::BuildModals() {
    using namespace ftxui;

    // --- permission / confirmation / plugin prompt ------------------------------
    // Each host is a STABLE component in the tree; its inner component is
    // rebuilt (TabMaintenance) when a new request_id arrives. Checkbox state
    // lives in GrantToggles (keyed by request in tab_ui_), so it survives the
    // rebuild. MakeModalHost binds the show flag by reference -- a by-value
    // capture latched `false` forever once: the prompt rendered but no key
    // ever reached it (the "frozen UI" class). Same for the picker hosts.
    //
    // The server confirmation modal (/clear asks through the
    // ConfirmationBroker, which BLOCKS the session worker until answered) and
    // the model's ask modal (tool-ask plugin) nest directly below the
    // permission prompt in the stack -- the three pending kinds are mutually
    // exclusive in SessionState, so they never compete for the layer.
    modals_.Set(ModalId::kPermission, MakeModalHost(permission_child_, show_permission_));
    modals_.Set(ModalId::kConfirmation, MakeModalHost(confirmation_child_, show_confirmation_));
    modals_.Set(ModalId::kPluginPrompt, MakeModalHost(prompt_child_, show_prompt_));

    // --- quit / close confirmation --------------------------------------------
    // A stable host; StageClose builds a fresh modal into it each time.
    modals_.Set(ModalId::kQuitConfirm, MakeModalHost(quit_confirm_child_, show_quit_confirm_));

    // --- startup trust question -------------------------------------------------
    // Above the quit confirmation's layer only by declaration order; they never
    // compete (this one is up before any work can be in flight).
    modals_.Set(ModalId::kTrustConfirm, MakeModalHost(trust_confirm_child_, show_trust_confirm_));
    if (startup_trust_fetch_.valid()) startup_trust_ = startup_trust_fetch_.get();
    if (startup_trust_) {
        *trust_confirm_child_ = MakeTrustConfirm(*startup_trust_);
        show_trust_confirm_ = true;
    }

    // The pickers are plugin views (sessions, subagents, agents, models,
    // subagent-models); core keeps what their choices do.
    picker_controller_.emplace(PickerController::Dependencies{
        *client_, *app_,
        // The desired-state choices stage onto this -- the focused tab, or
        // (the empty startup app, zero tabs) a fresh sessionless one, so a
        // /agent //model choice made before any tab exists lands on the tab
        // the first message will use.
        [this] { return FocusedOrNewTab(); },
        [this](const std::string& role) { return OpenRoleView(role); },
        [this] { return show_plugin_modal_; }});

    // --- plugin views (panel region + modal layer) -----------------------------
    // Panels: rendered in the frame beside the tools panel; one shared
    // CatchEvent (over the frame) routes events to visible ones. Modals: one
    // host in the modal stack BELOW the quit confirmation -- a plugin modal
    // can never preempt the security UI, which is the invariant the nesting
    // itself enforces (view/modal_stack.hpp).
    //
    // The host closes it on Escape (ClosePluginModal) and contains the
    // plugin's throws -- see MakePluginModalHost.
    plugin_modal_host_ = MakePluginModalHost(plugin_modal_child_, show_plugin_modal_, [this] {
        ClosePluginModal(env_.plugin_views, plugin_modal_child_, show_plugin_modal_);
    });
    modals_.Set(ModalId::kPluginModal, plugin_modal_host_);
}

void TuiApp::BuildFrame() {
    using namespace ftxui;
    Theme& theme = *env_.theme;
    auto& registries = env_.registries;

    // Plugin observers' events, derived between frames (observer_events.hpp).
    observer_pump_.emplace(*app_, registries.observers);

    // THE MAINTENANCE PASS: everything the frame needs but must not do from
    // Render -- a fresh focused-tab snapshot, the per-tab streaming/refresh
    // bookkeeping, and the once-per-notice VIEW side-effects (a View-display
    // notice may stage a modal and run a bounded ListSessions RPC; doing
    // that inside the renderer made the frame stall and the staged modal
    // unclosable).
    tab_maintenance_.emplace(TabMaintenance::Dependencies{
        *app_, registries.views, env_.plugin_views, plugin_modal_child_,
        show_plugin_modal_,
        // Loop-thread work queued from other threads: picker fetch results,
        // plugins' HostUi view requests (show/close/focus), and the plugin
        // observers' events.
        [this] {
            picker_controller_->Poll();
            env_.host_actions->ApplyTo(*this);
            for (const auto& request : env_.host_focus_provider->TakeViewRequests()) {
                const bool was_modal = show_plugin_modal_;
                ApplyViewRequest(env_.plugin_views, request, *plugin_modal_child_,
                                 show_plugin_modal_);
                // An overlay opening sets no notice of its own: a stale one
                // (the last command's) must not sit under it and after it.
                if (show_plugin_modal_ && !was_modal) ClearFocusedNotice();
            }
            picker_controller_->WatchPendingView(ShownPluginModalRole());
            observer_pump_->Run();
            // The unit bookkeeping that needs the UI thread: a blocking run
            // is shown only over an empty prompt (the editor is this
            // thread's), and a member nothing needs lets its stream go once
            // its grace is up.
            app_->ApplyFollows([this](const std::string& tab_id) {
                return prompt_editors_.DraftEmpty(tab_id);
            });
            app_->SweepSlots();
            app_->ReconnectSlots();
        },
        tab_ui_, theme, registries.prompt_renderers, permission_child_, show_permission_,
        confirmation_child_, show_confirmation_, prompt_child_, show_prompt_,
        [this](const std::string& view_id) { return MakeChatPane(view_id); },
        [this](TabUi& ui) {
            if (frame_renderer_) frame_renderer_->ForgetPluginCall(ui.chat.get());
        }});

    // FrameRenderer owns the tab body / status-bar / plugin-panel assembly.
    const int panel_height =
        env_.ui.panel_height > 0 ? env_.ui.panel_height : kDefaultPanelRows;   // ui.json
    FrameRenderer::Dependencies frame_deps{
        *app_, theme, tab_maintenance_->Focused(), tab_maintenance_->FocusedView(),
        tab_maintenance_->FocusedDetails(), tab_maintenance_->FocusedChatFrame(), tab_ui_,
        registries.start_views, registries.status_segments, registries.tab_bar,
        registries.notice_line, panel_height,
        editor_, env_.status_bar.format, env_.status_segment_ids, env_.plugin_views,
        // The key the empty state names: the user's keymap decides it.
        env_.keybindings.KeyFor("session.picker"),
        [this](const std::string& view_id, TabUi& ui) {
            tab_maintenance_->EnsureChatPane(view_id, ui);
        }};
    // What a panel reads while it renders (HostUi::PanelRows).
    frame_deps.panel_rows = [provider = env_.host_focus_provider.get()](int rows) {
        provider->SetPanelRows(rows);
    };
    frame_deps.side_width = env_.ui.side_panel.width;
    // What the editor and the start views wrap at (HostUi::MainColumns).
    frame_deps.main_columns = [provider = env_.host_focus_provider.get()](int columns) {
        provider->SetMainColumns(columns);
    };
    frame_renderer_.emplace(std::move(frame_deps));
    // ui.json side_panel.shown: the side column starts open, with the first
    // side view registered. It appears on its own: the prompt keeps the
    // keyboard.
    if (env_.ui.side_panel.shown) {
        for (auto& entry : env_.plugin_views) {
            if (entry.view->spec().placement != plugins::ViewPlacement::Side ||
                entry.component == nullptr) {
                continue;
            }
            ShowPluginView(env_.plugin_views, entry, *plugin_modal_child_, show_plugin_modal_,
                           /*take_focus=*/false);
            break;
        }
    }
    auto session_view = Renderer(editor_, [this] { return frame_renderer_->Render(); });

    // --- global keybindings -----------------------------------------------------
    // The dispatch body lives in keybinding_dispatch.cpp (HandleGlobalKey);
    // the context is built ONCE, not per event.
    key_ctx_.emplace(MakeKeyContext());
    auto with_keys = CatchEvent(session_view, [this](const Event& event) {
        return HandleGlobalKey(*key_ctx_, event);
    });

    // The modal stack (view/modal_stack.hpp owns the order: the security
    // prompts topmost, plugin modals lowest). Rooted at with_keys, NOT raw
    // session_view: E5's refactor once re-rooted it at session_view and
    // silently dropped every global keybinding.
    const Component with_modals = modals_.Build(with_keys);

    // The maintenance pass rides the event path ABOVE the whole stack: this
    // handler sees every event the loop processes (including the pump's
    // Event::Custom, even while a modal would consume ordinary keys), runs
    // the maintenance pass, and consumes NOTHING -- a pure pre-render
    // observation point. This is what keeps side-effects out of Render().
    final_tree_ = CatchEvent(with_modals, [this](const Event& event) {
        // This event is consumed and its frame is about to render -- the
        // pump may queue its next post. Set here (not at post time) so at
        // most one un-consumed Custom is ever outstanding: a frame render
        // that cannot keep pace must not find a fresh post queued every 50ms
        // tick (each queued Custom renders one FULL frame).
        // Only the pump's own Custom clears it: a key or mouse event landing
        // while that Custom is still queued would let a second one be posted.
        if (event == Event::Custom) custom_event_in_flight_.store(false, std::memory_order_release);
        // A key the user typed holds back a security/ask modal arriving in
        // this same pass (ModalRevealGate): noted BEFORE Run() decides.
        if (event != Event::Custom && !event.is_mouse()) tab_maintenance_->NoteKeystroke();
        tab_maintenance_->Run();
        // A paste can only be IN PROGRESS while the editor is the stack's
        // active leaf; any modal grabbing exclusive routing (FTXUI Modal()'s
        // own contract) swallows the rest of the paste, including its own
        // end marker, before the editor's CatchEvent (prompt_editor.cpp)
        // ever sees it to clear this itself. Self-heal here, the one place
        // that watches every event above the whole stack: the first event
        // after a modal opens mid-paste clears the flag, rather than leaving
        // it stuck true (every later Return silently inserting a newline
        // instead of submitting). tab_maintenance_->Run() above already
        // applied this tick's snapshot, so a permission/confirmation/ask
        // modal that just became due is reflected in its show flag by now.
        if (modals_.AnyOpen() && prompt_editors_.Built(app_->FocusedTabId())) {
            prompt_editors_.FocusLost(app_->FocusedTabId());
        }
        return false;
    });
    // The theme's optional canvas color, outermost so it reaches every modal
    // too. Read per frame: /theme swaps the theme in place. A theme without
    // `background` leaves the terminal's own (possibly transparent) bg.
    final_tree_ = Renderer(final_tree_, [inner = final_tree_, &theme] {
        return inner->Render() | FillBackground(theme.ColorFor("background"));
    });
    tab_maintenance_->Run();   // the first frame must not render an empty snapshot
}

KeyContext TuiApp::MakeKeyContext() {
    return KeyContext{
        *app_, env_.keymap, tab_maintenance_->Focused(), tab_maintenance_->FocusedView(),
        show_plugin_modal_,
        env_.plugin_views, plugin_modal_child_,
        [this] { OpenRoleView("sessions"); },
        [this] { picker_controller_->OpenAgentPicker(); },
        [this] { picker_controller_->OpenModelPicker(); },
        [this] { RequestQuit(); },
        [this](const std::string& id) { CloseTab(id); },
        // tab.close with work in flight: ONE confirmation for the unit, its
        // choices what the unit may do (CloseAskFor).
        [this](const std::string& id, CloseAsk ask) {
            StageClose({id}, /*quit=*/false, ask);
        },
        chat_action_ids_,
        [this](const std::string& view_id, std::string_view action) {
            if (auto* pane = PaneOf(view_id)) GuardChat([&] { pane->OnAction(action); });
        },
        [this](const std::string& view_id, const ftxui::Event& event) {
            auto* pane = PaneOf(view_id);
            bool consumed = false;
            if (pane != nullptr) GuardChat([&] { consumed = pane->OnMouse(event); });
            return consumed;
        },
        // The focused editor's own keys outrank every binding (Claims).
        [this](const ftxui::Event& event) {
            return prompt_editors_.Claims(app_->FocusedTabId(), event);
        },
        [this](int x, int y) { return frame_renderer_->TabAt(x, y); },
        [this](int x, int y) { return frame_renderer_->NoticeCloseAt(x, y); }};
}

void TuiApp::StartBackground() {
    running_.store(true, std::memory_order_release);
    pump_ = std::thread([this] { RunPump(); });

    // Bracketed paste (DECSET 2004): enabled for the duration of the loop, the
    // terminal wraps a paste in ESC[200~ ... ESC[201~ markers. ftxui 7 has no
    // paste support, but it forwards the markers verbatim as Event::Special
    // (unknown CSI -> Special, full bytes preserved), which the prompt editor
    // consumes to treat a multi-line paste as ONE turn instead of one
    // submission per line. Shutdown turns it off, on every exit path.
    std::fputs("\x1b[?2004h", stdout);
    std::fflush(stdout);
    bracketed_paste_ = true;
}

// THE PUMP: reader threads wake nothing by themselves; this loop redraws at up
// to 20 Hz from snapshots. Redraws are gated on the app's UI revision -- an
// idle TUI used to repaint the full frame 20x per second no matter what. The
// 50ms wake itself is not optional (nothing else can notice a UiVersion()
// change or the shutdown flag). The forced-redraw floor is gated on what
// actually needs time to pass with no version bump: the editor's @-mention
// debounce (query_pending_hint -- it fires FROM a render pass), the streaming
// frames plugins asked for ahead of time (HostUi::RequestRedrawAfter -- the
// markdown engine's debounce: a burst of deltas that PAUSES wakes this pump
// once for the last delta, and nothing bumps the version when the debounce
// window closes), a quiet running tool's
// elapsed counter, a busy tab's spinner through a silent stretch, and a due
// scrollback retry.
void TuiApp::RunPump() {
    uint64_t last_version = app_->UiVersion();
    // Running-tool forced redraws are bucketed to whatever FormatDuration can
    // actually display (tool_status.hpp) instead of firing every 50ms tick: a
    // repaint pass is a full FTXUI tree walk + full-screen terminal write, so
    // forcing it 20x/s for the whole life of a long tool call paid real CPU
    // for ticks the display couldn't show. Sentinel far in the past so the
    // very first running tick fires immediately.
    auto last_running_redraw = std::chrono::steady_clock::now() - std::chrono::hours(1);
    // When a frame last went out, for any reason. The spinner heartbeat only
    // fills SILENT gaps: streaming deltas and running-tool redraws already
    // repaint, and each repaint pushes this forward.
    auto last_post = std::chrono::steady_clock::now();
    while (running_.load(std::memory_order_acquire)) {
        std::this_thread::sleep_for(kUiTick);
        const uint64_t version = app_->UiVersion();
        // A foreground tool that goes quiet (a long `sleep`, a silent build
        // step) produces no wire events, so nothing bumps UiVersion -- without
        // this, both the spinner and the elapsed counter would freeze. <1s
        // shows whole ms (the full 50ms cadence), 1s-60s tenths (100ms),
        // >=60s whole seconds (1000ms).
        bool running_tool_redraw_due = false;
        if (const auto elapsed = app_->FocusedTabFastestRunningToolElapsedMs()) {
            const auto interval = *elapsed < std::chrono::milliseconds(1000)
                                       ? std::chrono::milliseconds(50)
                                   : *elapsed < std::chrono::milliseconds(60000)
                                       ? std::chrono::milliseconds(100)
                                       : std::chrono::milliseconds(1000);
            const auto now_steady = std::chrono::steady_clock::now();
            if (now_steady - last_running_redraw >= interval) {
                running_tool_redraw_due = true;
                last_running_redraw = now_steady;
            }
        }
        // A thinking model streams nothing through its prefill, so nothing
        // bumps UiVersion and the spinner (status line, tab bar) would freeze
        // exactly when "still alive?" is the question. One frame per spinner
        // step, and only once nothing else repainted for that long -- the time
        // check first, so the tab scan runs only when a frame is due.
        const bool spinner_redraw_due =
            std::chrono::steady_clock::now() - last_post >= client::kSpinnerFrameInterval &&
            app_->AnyTabBusy();
        // Taken every tick, not behind the || below: left latched while the
        // editor wanted frames, it fired a frame of its own later.
        const bool timer_due = env_.host_focus_provider->TakeRedrawDue();
        const bool debounce_pending =
            prompt_editors_.WantsFrames(app_->FocusedTabId()) || timer_due ||
            running_tool_redraw_due || spinner_redraw_due ||
            tab_maintenance_->RefreshRetryDue() || tab_maintenance_->ModalRevealDue() ||
            tab_maintenance_->RerunDue() || app_->SlotSweepDue() || app_->ReconnectDue();
        if (version != last_version || debounce_pending) {
            // Coalesce: skip the post while the previous Custom is still
            // unconsumed. last_version moves ONLY on a successful post, so a
            // skipped tick re-posts (with the newer version) on the next one
            // -- worst case one pump tick of extra latency, never a stale
            // frame.
            if (!custom_event_in_flight_.exchange(true, std::memory_order_acq_rel)) {
                last_version = version;
                last_post = std::chrono::steady_clock::now();
                screen_.PostEvent(ftxui::Event::Custom);
            }
        }
    }
}

void TuiApp::StopPump() {
    running_.store(false, std::memory_order_release);
    if (pump_.joinable()) pump_.join();
}

void TuiApp::Shutdown() {
    if (shut_down_) return;
    shut_down_ = true;

    StopPump();

    if (app_) {
        // Join the async RPC worker BEFORE tearing down tabs: a job's
        // completion (RequestScrollback et al.) publishes into
        // SessionState/AppState the same way a reader thread's dispatch does,
        // and DetachAllTabs() below destroys the very tabs a straggling job
        // would publish into. The join is unbounded against whatever job is
        // currently running (a blocking RPC with its own multi-second
        // deadline), so say so rather than sit there looking hung.
        if (app_->RpcQueueBusy()) {
            std::fprintf(stderr, "minimal: waiting for a pending request to finish...\n");
        }
        // A connect the join below waits out and that fails must say so on
        // the terminal: no frame will show its notice.
        app_->BeginQuit();
        app_->StopRpcQueue();
        // A trust answer still queued was discarded with the queue: record it
        // now rather than lose it (AnswerTrust).
        if (pending_trust_decide_ && !pending_trust_decide_->claimed->exchange(true)) {
            pending_trust_decide_->run();
        }
        // So were the connects of tabs whose first messages were still
        // queued: sent now, before the detach below, so the server runs them
        // as quit's "detach" promises (a closed tab's slot stays while it
        // has a backlog; "close anyway" dropped it, see EndTabSessions). The
        // terminal is back by now, so the wait and what could not be sent
        // are said on it.
        if (app_->HasQueuedWork()) {
            std::fprintf(stderr, "minimal: sending what was typed before quit...\n");
        }
        for (const auto& failure : app_->SendBacklogsBeforeDetach()) {
            std::fprintf(stderr, "minimal: %s\n", failure.c_str());
        }

        // S5.4: quitting the TUI DETACHES every remaining tab rather than
        // terminating it -- a session outlives the client that opened it, so
        // closing the terminal must not destroy in-flight work. The close
        // confirmation's "close anyway" already TERMINATEd its sessions and
        // erased those tabs; DetachAllTabs is the catch-all for whatever
        // remains (sessionless tabs contribute nothing).
        app_->DetachAllTabs();
    }

    // Detach the focus seam BEFORE `app_` unwinds: `app_` is declared after
    // `env_` (owning the plugin registries and this provider), so it is
    // destroyed FIRST -- a plugin poller thread still calling
    // Tabs()/FocusedSessionId() during env_'s own teardown would otherwise
    // dereference a freed AppState. See HostFocusProvider::Detach().
    // The presence listener redraws through the provider: gone first (no
    // call is in flight once this returns).
    if (client_) client_->SetPresenceListener({});
    if (env_.host_focus_provider) env_.host_focus_provider->Detach();
    // The highlighter proxy forwards into env_.highlighter, which unwinds
    // before the registries (and the plugin threads they join) do: plain
    // text from here on.
    if (env_.host_highlighter) env_.host_highlighter->Attach(nullptr);
    // The same for the markdown and action-key proxies: they outlive the
    // registry and the keymap they forward into (tui_bootstrap.hpp), so a
    // plugin object using them while env_ unwinds must not reach either.
    if (env_.host_markdown) env_.host_markdown->Detach();
    if (env_.host_action_keys) env_.host_action_keys->Attach({}, {});

    // Cancel subscribe streams BEFORE the members unwind: `env_` is declared
    // after `client_`, so it is destroyed FIRST, and a subscribing plugin
    // that joins its worker in its destructor would deadlock on a stream
    // nobody has cancelled -- the client's own destructor sweep only runs
    // after env_ is already gone.
    if (client_) client_->CancelSubscriptions();

    if (bracketed_paste_) {
        std::fputs("\x1b[?2004l", stdout);
        std::fflush(stdout);
        bracketed_paste_ = false;
    }
}

// --- operations ----------------------------------------------------------------

AppState::CommandScope TuiApp::CommandScope() const {
    // The focused tab's scope: its session, else its pending project root (a
    // tab-less app scopes like a fresh tab would, to the TUI's cwd).
    auto scope = app_->FocusedCommandScope();
    if (scope.session_id.empty() && scope.project_root.empty()) {
        scope.project_root = CurrentProjectRootOrEmpty();
    }
    return scope;
}

bool TuiApp::OpenRoleView(const std::string& role) {
    // By role, never by name: an alias renaming the view must not break
    // /agent, /model or a first message waiting on a choice.
    bool registered = false;
    for (auto& entry : env_.plugin_views) {
        if (entry.view->spec().role != role) continue;
        registered = true;
        // Shown, or said why not: a true for a modal that never opened left
        // a first message waiting on a picker no one could see.
        if (ShowPluginView(env_.plugin_views, entry, *plugin_modal_child_, show_plugin_modal_)) {
            return true;
        }
    }
    if (registered) {
        FocusedNotice("nothing to choose with: the '" + role + "' view could not open");
        return false;
    }
    FocusedNotice("nothing to choose with: no view is registered as '" + role +
                  "' (a bundled plugin provides it -- is it disabled in client-plugins.json?)");
    return false;
}

std::string TuiApp::ShownPluginModalRole() const {
    if (!show_plugin_modal_) return {};
    for (const auto& entry : env_.plugin_views) {
        if (entry.visible && entry.view->spec().placement == plugins::ViewPlacement::Modal) {
            return entry.view->spec().role;
        }
    }
    return {};
}

void TuiApp::ChooseAgent(const std::string& name) { picker_controller_->ChooseAgent(name); }
void TuiApp::ChooseModel(const std::string& ref) { picker_controller_->ChooseModel(ref); }
void TuiApp::ChooseDefaultModel(const std::string& default_ref) {
    picker_controller_->ChooseDefaultModel(default_ref);
}
void TuiApp::ChooseDefaultAgent(const std::string& default_name) {
    picker_controller_->ChooseDefaultAgent(default_name);
}
void TuiApp::SetSubagentModel(const std::string& ref) { picker_controller_->SetSubagentModel(ref); }
void TuiApp::OpenSession(const std::string& session_id, bool is_live) {
    picker_controller_->OpenSession(session_id, is_live);
}
void TuiApp::SelectMember(const std::string& session_id) {
    picker_controller_->SelectMember(session_id);
}
void TuiApp::PopOut(const std::string& session_id) { picker_controller_->PopOut(session_id); }
void TuiApp::StopMember(const std::string& session_id) {
    picker_controller_->StopMember(session_id, /*terminate=*/false);
}
void TuiApp::TerminateMember(const std::string& session_id) {
    picker_controller_->StopMember(session_id, /*terminate=*/true);
}

void TuiApp::SetClientPluginEnabled(const std::string& id, bool enabled,
                                    std::function<void(const std::string&)> done) {
    // Every refusal is said twice: the focused tab's notice, and to the
    // caller (a view open over the tabs hides the notice).
    const auto refuse = [this, &done](const std::string& why) {
        FocusedNotice(why);
        if (done) done(why);
    };
    const auto info = std::find_if(env_.client_plugins.begin(), env_.client_plugins.end(),
                                   [&id](const auto& plugin) { return plugin.id == id; });
    if (info == env_.client_plugins.end()) {
        refuse("no client plugin '" + id + "'");
        return;
    }
    if (!enabled && !info->required.empty()) {
        // Swapping in a replacement is one file edit, both entries at once:
        // two claimants of a required slot refuse the next start, and no
        // claimant does too, so neither half can go through here alone.
        refuse("cannot turn " + info->name + " off: " + info->required +
               " -- the TUI would not start without it. To replace it, in client-plugins.json "
               "set \"enabled\": false for the " + info->provenance + " entry \"" + info->file +
               "\" and true for your replacement, then restart");
        return;
    }
    // Re-read: the file may have been edited since startup. One that cannot
    // be read, or used as written, is not rewritten over the user's bytes --
    // "could not read it" must never become "it was empty".
    const auto path = env_.config_dir / "client-plugins.json";
    // The bounded reader, whose "not found" is the only absent: a stat error
    // ignored read as no file, and the write replaced the user's.
    auto read = common::ReadFile(path);
    if (!read.ok() && read.status != common::ReadFileResult::Status::kNotFound) {
        refuse("client-plugins.json could not be read (" + read.error + ") -- not changed");
        return;
    }
    const std::string contents = read.ok() ? std::move(read.contents) : std::string();
    plugins::ClientPluginConfig file = plugins::ParseClientPluginConfig(contents);
    if (file.malformed || !file.problems.empty()) {
        refuse("client-plugins.json cannot be used as written -- fix it first" +
               (file.problems.empty() ? std::string() : ": " + file.problems.front()));
        return;
    }
    const auto entry = env_.client_plugin_entries.find(id);
    if (entry == env_.client_plugin_entries.end()) {
        refuse("no client plugin '" + id + "'");
        return;
    }
    const auto& target = entry->second;
    // The row discovery reads, alone: stamping every row for the file wrote
    // a duplicate the next parse refuses (GoverningEntry).
    if (auto* row = common::GoverningEntry(file, target.file, target.provenance)) {
        row->provenance = target.provenance;
        row->enabled = enabled;
    } else {
        file.plugins.push_back({target.file, target.provenance, enabled});
    }
    if (!WriteConfigFileAtomic(path, plugins::SerializeClientPluginConfig(file))) {
        refuse("could not write " + path.string());
        return;
    }
    info->enabled_in_file = enabled;
    FocusedNotice(info->name + (enabled ? " is on" : " is off") +
                  (enabled == info->enabled ? "" : " from the next TUI start"));
    if (done) done("");
}

void TuiApp::InsertPrompt(const std::string& text) {
    // The focused tab's editor (CurrentState("") on an empty app = the
    // pre-tab editor, the same resolution the host itself uses).
    prompt_editors_.SetText(app_->FocusedTabId(), text);
}

std::vector<plugins::KeyBindingInfo> TuiApp::KeyBindingsForPlugins() const {
    std::vector<plugins::KeyBindingInfo> out;
    for (const auto& [id, key] : env_.keybindings.all()) {
        // Unbound on purpose ("" in keybindings.json): no key to list.
        if (key.empty()) continue;
        // From 1 within the declaring slot's own list (the editor's, then the
        // chat surface's -- one vector, split at chat_action_ids_).
        std::optional<std::size_t> rank;
        const std::size_t chat_start = editor_actions_.size() - chat_action_ids_.size();
        for (std::size_t i = 0; i < editor_actions_.size(); ++i) {
            if (editor_actions_[i].id == id) rank = (i < chat_start ? i : i - chat_start) + 1;
        }
        KeyActionInfo info = DescribeKeyAction(id, rank);
        // A plugin view's toggle: its own title says what it opens; a view's
        // declared action, in its own words.
        for (const auto& entry : env_.plugin_views) {
            if (entry.surface_id == id) info.description = "open " + entry.view->spec().title;
            if (env_.view_actions.count(id) == 0) continue;   // not one startup took
            for (const auto& action : entry.view->spec().actions) {
                if (action.id == id && !action.description.empty()) {
                    info.description = action.description;
                }
            }
        }
        // The prompt editor's actions: its own words.
        for (const auto& action : editor_actions_) {
            if (action.id == id) info.description = action.description;
        }
        // A prompt's own keys (the batched approvals'): its words, when it
        // gave any.
        if (const auto it = env_.prompt_actions.find(id);
            it != env_.prompt_actions.end() && !it->second.empty()) {
            info.description = it->second;
        }
        out.push_back({id, key, std::move(info.description), std::move(info.group), info.order});
    }
    return out;
}

std::vector<CommandCatalogEntry> TuiApp::CatalogForPlugins() {
    // The autocomplete's own filter: without a session only what runs
    // without one. A subagent's tab offers everything, as any session's.
    const bool sessioned = !app_->FocusedSessionId().empty();
    std::vector<CommandCatalogEntry> out;
    if (const auto catalog = CurrentCatalog()) {
        for (const auto& entry : *catalog) {
            if (!sessioned && !UsableWithoutSession(entry)) continue;
            out.push_back(entry);
        }
    }
    return out;
}

CommandCatalogCache::Snapshot TuiApp::CurrentCatalog() {
    const auto scope = CommandScope();
    return command_catalog_cache_->Get(scope.session_id, scope.project_root);
}

// Tab close, for every caller (keybinding, quit confirmation, quit,
// /detach-session): the per-tab UI caches must die WITH the tab -- the
// editor here; the per-session caches (tab_ui) with the slots the tab alone
// needed, in the next maintenance pass's prune.
void TuiApp::CloseTab(const std::string& id) {
    // A close no "stop all" answered detaches (/detach-session, an idle
    // close): a first message still waiting on its selection check goes,
    // as the tab's backlog does. The answered close settled it already.
    if (picker_controller_) picker_controller_->SettleChecksAtClose({id}, /*send=*/true);
    app_->CloseTab(id);
    // The tab's editor dies WITH the tab (state AND component together -- the
    // component's closures captured the state's address; neither may outlive
    // the other). The "" pre-tab entry is never forgotten.
    prompt_editors_.ForgetTab(id);
    mention_slots_.Forget(id);
}

// Tabs are sessionless until the first message: OpenTab mints a TAB (a
// client-side container, no RPC, no server row); the session comes into
// existence only when a message is submitted (SubmitChatTurn ->
// AppState::ConnectSlot, single-flight per tab on the RPC worker). Nothing
// reaches the server until there is something to say, and a tab abandoned
// before that leaves no row at all.
std::string TuiApp::FocusedOrNewTab() {
    if (std::string tab = app_->FocusedTabId(); !tab.empty()) return tab;
    return app_->OpenTab(NewTabOptions());   // local-only; focuses itself
}

bool TuiApp::HeldForStartupResume(const std::string& text) {
    if (!startup_resume_pending_.load(std::memory_order_acquire) ||
        !app_->FocusedTabId().empty()) {
        return false;
    }
    // Put back AFTER the editor's own clear: it empties its buffer once the
    // submit returns, so a SetText here would be wiped.
    // Into the editor shown when it runs: the resumed tab may have taken
    // focus by then, and the pre-tab editor ("") is no longer on screen.
    screen_.Post([this, text] {
        prompt_editors_.RestoreDraft(app_->FocusedTabId(), text);
    });
    FocusedNotice("still opening the resumed session -- send again in a moment");
    return true;
}

void TuiApp::RestoreRefusedDraft(const std::string& tab, const std::string& text) {
    // After the editor's own clear, as HeldForStartupResume's; only into a
    // tab still open (EntryFor builds an editor for any id).
    screen_.Post([this, tab, text] {
        if (app_->HasTab(tab)) prompt_editors_.RestoreDraft(tab, text);
    });
}

void TuiApp::SubmitChat(const std::string& text) {
    if (HeldForStartupResume(text)) return;
    const std::string tab = FocusedOrNewTab();
    // A new session with no agent/model chosen and no default to fall back
    // on asks first (the pickers), then sends; dismissing a picker puts the
    // message back in the prompt.
    picker_controller_->EnsureSelectionThen(
        tab,
        [this, tab, text] {
            // Sending a turn returns the view to the newest row: scrolled-up
            // content would otherwise sit frozen while the reply streams in
            // somewhere below the visible viewport. Same for a row cursor left
            // over from browsing. (A sessionless tab has no chat view yet.)
            if (auto* pane = PaneOf(app_->ViewOf(tab))) GuardChat([&] { pane->OnSubmitted(); });
            if (!app_->SubmitChatTurn(tab, text)) RestoreRefusedDraft(tab, text);
        },
        [this, tab, text] {
            // Only into a tab still open: EntryFor builds an editor for any
            // id, and one made for a closed tab was never forgotten.
            if (app_->HasTab(tab)) prompt_editors_.RestoreDraft(tab, text);
        });
}

// Everything the client's own table does not handle. SESSIONLESS TABS: a
// command the server catalog marks requires_session is refused client-side,
// visibly, without creating a session; the genuinely sessionless ones ride
// RunSessionlessCommand, and prompt-submitting ones (markdown commands) start
// the session themselves.
void TuiApp::SubmitCommand(const std::string& line) {
    // A lone '/' names no command: "unknown command: / (try /help)" read
    // like a command called "/" that does not exist.
    if (SplitCommand(line).name.empty()) {
        FocusedNotice("type a command name after '/' -- /help lists them");
        return;
    }
    if (command_router_.Dispatch(line)) return;
    if (!app_->FocusedSessionId().empty()) {
        const std::string tab = app_->FocusedTabId();
        if (!app_->SubmitCommand(tab, line)) RestoreRefusedDraft(tab, line);
        return;
    }
    // A name ABSENT from the catalog is reported as what it is -- unknown --
    // rather than riding the session notice (a removed command reading as
    // "start a session first" was exactly the /providers confusion). Only
    // when the catalog actually arrived, though: after a failed ListCommands
    // it is empty and knows nothing.
    if (HeldForStartupResume(line)) return;
    const auto parsed = SplitCommand(line);
    bool known = false;
    bool sessionless = false;
    bool submits_prompt = false;
    const auto scope = CommandScope();
    const bool commands_listed = command_catalog_cache_->Listed(scope.session_id, scope.project_root);
    // Held by name: a range-for over `*CurrentCatalog()` drops the temporary
    // owner before the body runs, and a catalog fetch landing meanwhile frees
    // the vector it walks.
    const auto catalog = CurrentCatalog();
    for (const auto& entry : *catalog) {
        if (entry.name == parsed.name) {
            known = true;
            sessionless = !entry.requires_session;
            submits_prompt = entry.submits_prompt;
            break;
        }
    }
    const std::string tab = FocusedOrNewTab();
    if (tab.empty()) return;
    if (!known && commands_listed) {
        app_->TabNotice(tab, "unknown command: /" + parsed.name + " (try /help)");
    } else if (!known) {
        // No list yet (the startup fetch failed; the read above started a
        // refetch): whether this name needs a session is not known, so do
        // not claim it does.
        app_->TabNotice(tab, "/" + parsed.name +
                                 ": the server's command list has not arrived yet -- try again "
                                 "in a moment");
    } else if (known && !sessionless && submits_prompt) {
        // A prompt command starts the session, like a first message: the
        // command parks on the tab, ConnectSlot creates the session with
        // the staged model/agent, then the command runs on the new stream.
        app_->SubmitCommand(tab, line);
    } else if (!sessionless) {
        app_->TabNotice(tab, "/" + parsed.name + " needs a session; send a message to start one first");
    } else {
        app_->RunSessionlessCommand(tab, line);
    }
}

// THE THEME SWAP PATH, shared by "/theme <name>" and the picker's Enter:
// replace the theme's CONTENTS in place (the object keeps its address -- every
// view, the syntax highlighter and the markdown renderer hold references to it
// and re-read ColorFor per frame, so the next paint is already the new
// palette), drop the highlighter's color-baked cache, re-push OnTheme to the
// theme-aware plugins, and record the choice in ui.json for the next launch. A
// failed load changes nothing and reports the error through the tab notice --
// a typo'd name must not blank the UI.
void TuiApp::ApplyTheme(const std::string& name) {
    Theme loaded;
    try {
        loaded = Theme::Load(env_.config_dir / "themes", name, env_.depth, &env_.loaded_plugins);
    } catch (const std::exception& error) {
        FocusedNotice("theme: " + std::string(error.what()));
        return;
    }
    *env_.theme = std::move(loaded);
    env_.highlighter->OnThemeChanged();
    const auto failures = PushThemeToPlugins(env_);
    // Said, not only logged (the log is file-only): a choice not saved is
    // lost at the next launch, and a view that refused the theme keeps the
    // old colors.
    std::string notice = "theme switched to '" + name + "'";
    if (!SaveThemePreference(env_.config_dir, name)) {
        notice += " -- not saved for the next launch (ui.json could not be updated; the log "
                  "says why)";
    }
    if (!failures.empty()) {
        notice += " -- " + failures.front() +
                  (failures.size() > 1 ? " (+" + std::to_string(failures.size() - 1) + " more)" : "");
    }
    FocusedNotice(notice);
}

// The picker's row set: the stems of <config_dir>/themes/*.json. Sorted so the
// menu is stable across opens; a missing/unreadable dir yields an empty list
// (the picker's empty_message covers it).
std::vector<std::string> TuiApp::ListThemeNames() const {
    std::vector<std::string> names;
    std::error_code ec;
    // Stepped with an error code: a range-for's ++ throws on an error mid-
    // listing, out of the plugin render that asked, ending the TUI.
    for (std::filesystem::directory_iterator it(env_.config_dir / "themes", ec), end;
         !ec && it != end; it.increment(ec)) {
        std::error_code entry_ec;
        if (!it->is_regular_file(entry_ec) || it->path().extension() != ".json") continue;
        names.push_back(it->path().stem().string());
    }
    std::sort(names.begin(), names.end());
    return names;
}

void TuiApp::ClearFocusedNotice() {
    if (const std::string tab = app_->FocusedTabId(); !tab.empty()) {
        app_->ClearTabNotice(tab);
    } else {
        app_->ClearAppNotice();
    }
}

// No tab open (the welcome screen, a trust question at startup): the
// tab-less screen's own line says it -- dropped, a refusal or a failed save
// left no trace on screen at all.
void TuiApp::FocusedNotice(const std::string& text) {
    if (const std::string tab = app_->FocusedTabId(); !tab.empty()) {
        app_->TabNotice(tab, text);
    } else {
        app_->AppNotice(text);
    }
}

// The picker's "+ new session" row: the same action as typing on an empty
// app, reached from inside the modal with no text to send yet. The tab it
// opens is SESSIONLESS, so an abandoned "+ new" tab leaves no row behind.
void TuiApp::NewTab() {
    if (const auto tab = app_->OpenTab(NewTabOptions()); !tab.empty()) {
        app_->SetFocusedTab(tab);
    }
}

// Quit = close every tab, with ONE confirmation if any work is in flight
// (ARCHITECTURE.md "Session lifetime"). Shared by ctrl+q and
// ctrl+c-when-idle (raw mode means ctrl+c reaches the loop as a key event,
// not as SIGINT).
void TuiApp::RequestQuit() {
    const auto tabs = app_->GetAllTabs();
    std::vector<std::string> ids;
    for (const auto& tab : tabs) ids.push_back(tab.tab_id);
    // HasQueuedWork: a sessionless tab's ConnectSlot job can still be
    // QUEUED (not yet started, so its state hasn't moved off Idle --
    // AnyWorkInFlight can't see it) when quit is pressed. StopRpcQueue
    // DISCARDS the queue rather than draining it, so without this check a
    // message typed moments before quit was silently dropped.
    if (!AnyWorkInFlight(tabs, ids) && !app_->HasQueuedWork()) {
        quit_();
    } else {
        StageClose(std::move(ids), /*quit=*/true);
    }
}

ftxui::Component TuiApp::MakeQuitConfirm() {
    using namespace ftxui;
    // Quit asks THREE answers, not two (the close-vs-detach split): "close
    // anyway" destroys the sessions and everything in flight
    // (EndSession{TERMINATE}); "detach" ends only the streams -- the sessions
    // keep running server-side, work finishes unattended, the server shuts
    // itself down once nothing is busy; "cancel" (esc) backs out.
    // A tab's close asks what its unit may do (CloseAskFor): a session unit
    // detach / stop all (its root ends, and the runs it owns with it, on the
    // server) / cancel; a run group detach / cancel -- its members are other
    // runs, never this tab's to stop.
    // Drawn by the "confirmation" prompt renderer like the server's own
    // confirmations, built fresh per ask (a renderer answers once); anything
    // but one of the options is "cancel".
    static const std::vector<std::string> kQuitOptions = {"close anyway", "cancel", "detach"};
    static const std::vector<std::string> kUnitOptions = {"detach", "stop all", "cancel"};
    static const std::vector<std::string> kGroupOptions = {"detach", "cancel"};
    const bool quit = pending_close_.quit;
    const bool group = !quit && pending_close_.ask == CloseAsk::kDetachOnly;
    const std::vector<std::string>& options = quit ? kQuitOptions : group ? kGroupOptions
                                                                          : kUnitOptions;
    const auto on_quit_choice = [this](const std::string& chosen) {
        const bool terminate = chosen == "close anyway" || chosen == "stop all";
        if (!terminate && chosen != "detach") {
            show_quit_confirm_ = false;
            pending_close_ = PendingClose{};
            return;
        }
        // State the intent on the wire FIRST, while the streams are still
        // open: DETACH or TERMINATE per the answer (per unit: only a session
        // unit's root is ever terminated, see EndTabSessions). Then close the
        // tabs; each Close() lands on an already-ended stream and degrades to
        // a no-op.
        // A first message still waiting on its selection check goes first:
        // "detach" queues it on its slot with the server's defaults, which
        // the close keeps (and quit sends, SendBacklogsBeforeDetach); a
        // terminate drops it, as it drops the slot's backlog.
        picker_controller_->SettleChecksAtClose(pending_close_.tab_ids, !terminate);
        app_->EndTabSessions(pending_close_.tab_ids,
                             terminate ? EndSessionMode::kTerminate : EndSessionMode::kDetach);
        for (const auto& id : pending_close_.tab_ids) CloseTab(id);
        if (pending_close_.quit) quit_();
        show_quit_confirm_ = false;
        pending_close_ = PendingClose{};
    };
    const std::string detail =
        quit ? "a session still has work in flight. close: destroy it now. "
               "detach: keep it running in the background (/sessions reattaches)."
        : group ? "this group's runs are still working. detach: keep them running in the "
                  "background (/sessions reattaches) -- they are other runs, not this tab's "
                  "to stop."
                : "this tab's runs are still working. detach: keep them running in the "
                  "background (/sessions reattaches). stop all: end the session and every "
                  "run it owns.";
    auto modal = MakeConsentModal(
        env_.registries.prompt_renderers, "confirmation",
        ConfirmationPayload(quit ? "app_quit" : "tab_close", "work is still running", detail,
                            options, /*safe_option=*/"cancel"),
        "", *env_.theme, [on_quit_choice, &options](const plugins::PromptReply& reply) {
            on_quit_choice(ConfirmationChoice(options, reply));
        });
    // A modal that throws when drawn or keyed is "cancel", not the end of
    // the TUI (MakeFailClosedModal: it draws nothing from then on).
    modal = MakeFailClosedModal(std::move(modal), [on_quit_choice] { on_quit_choice("cancel"); });
    // Startup refuses without a "confirmation" renderer; if it threw here,
    // a bare layer that Escape still cancels -- never one that traps input.
    if (modal == nullptr) {
        modal = CatchEvent(Renderer([] {
                                        return text("quit confirmation unavailable -- esc: cancel") |
                                               border;
                                    }),
                                    [on_quit_choice](const Event& event) {
                                        if (event != Event::Escape) return true;
                                        on_quit_choice("cancel");
                                        return true;
                                    });
    }
    return modal;
}

ftxui::Component TuiApp::MakeTrustConfirm(const TrustQuestion& question) {
    using namespace ftxui;
    const std::string root = question.root;
    auto modal = MakeConsentModal(
        env_.registries.prompt_renderers, "confirmation",
        // No safe option: every answer decides something (quit exits), and
        // the question is meant to be answered, not backed out of.
        ConfirmationPayload("project_trust", question.title, question.detail, TrustOptions(),
                            /*safe_option=*/""),
        "",
        *env_.theme, [this, root](const plugins::PromptReply& reply) {
            AnswerTrust(root, ConfirmationChoice(TrustOptions(), reply));
        });
    // One that throws when drawn or keyed leaves the question undecided
    // (asked again next start), not the TUI ended.
    modal = MakeFailClosedModal(std::move(modal), [this, root] { AnswerTrust(root, ""); });
    // Startup refuses without a "confirmation" renderer; if it threw here,
    // a bare layer that Escape dismisses (undecided) -- never one that traps
    // input.
    if (modal == nullptr) {
        modal = CatchEvent(Renderer([] {
                               return text("trust question unavailable -- esc: dismiss") | border;
                           }),
                           [this, root](const Event& event) {
                               if (event == Event::Escape) AnswerTrust(root, "");
                               return true;
                           });
    }
    return modal;
}

void TuiApp::AnswerTrust(const std::string& root, const std::string& chosen) {
    show_trust_confirm_ = false;
    if (chosen == "quit") {
        // The normal quit: a resumed session's work in flight still asks.
        RequestQuit();
        return;
    }
    // Escape (or anything unexpected): undecided, asked again next start.
    if (chosen != "yes" && chosen != "no") return;
    // Recorded on the RPC worker: the server writes the trust file under a
    // lock, and the call's 5 s deadline must not freeze rendering and input
    // (quit included) on the UI thread. The queue's FIFO keeps it ahead of
    // the first message's session creation. Every AppState method is safe
    // from there; the outcome only ever surfaces as a notice. A quit before
    // the job ran would drop it with the queue, so Shutdown runs it then
    // (pending_trust_decide_) -- whichever claims it first.
    std::string request;
    try {   // the root was asked about, so JSON carried it once already
        request = nlohmann::json{{"project_root", root}, {"trust", chosen == "yes"}}.dump();
    } catch (const nlohmann::json::exception& error) {
        common::DefaultLogger().warn("tui: not recording the trust answer for {}: {}", root,
                                     error.what());
        return;
    }
    auto decide = [client = client_, app = app_.get(), root, request] {
        const auto answer = client->PluginCall("trust", "decide", request);
        const auto doc = nlohmann::json::parse(answer.payload, nullptr, /*allow_exceptions=*/false);
        std::string problem;
        if (!answer.status.ok()) {
            problem = answer.status.error_message();
        } else if (doc.is_object() && doc.contains("error")) {
            problem = doc["error"].is_string() ? doc["error"].get<std::string>()
                                               : doc["error"].dump();
        }
        if (problem.empty()) return;
        common::DefaultLogger().warn("tui: recording the trust answer for {}: {}", root, problem);
        const std::string notice = "could not record the trust answer: " + problem;
        if (const std::string tab = app->FocusedTabId(); !tab.empty()) {
            app->TabNotice(tab, notice);
        } else {
            app->AppNotice(notice);
        }
    };
    pending_trust_decide_ = PendingTrustDecide{std::make_shared<std::atomic<bool>>(false), decide};
    app_->RunOnRpcQueue([claimed = pending_trust_decide_->claimed, decide = std::move(decide)] {
        if (!claimed->exchange(true)) decide();
    });
}

void TuiApp::StageClose(std::vector<std::string> ids, bool quit, CloseAsk ask) {
    pending_close_ = PendingClose{quit, ask, std::move(ids)};
    *quit_confirm_child_ = MakeQuitConfirm();
    show_quit_confirm_ = true;
}


}  // namespace minimal::client::app
