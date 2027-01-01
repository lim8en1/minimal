#pragma once

// The interactive TUI as an object (private to the `minimal` executable).
//
// Run() builds the environment, the frame, the modal stack and the key
// dispatch, then runs the FTXUI loop; the destructor undoes what Run started,
// in the order the members below document. RunTui (client_entry.hpp) is
// TuiApp(args).Run().
//
// MEMBER ORDER IS DESTRUCTION ORDER, and it is load-bearing: members are
// declared in the order RunTui once declared its locals, so they are
// destroyed in the reverse -- the frame before the state it reads, `app_`
// before `env_` (the plugin registries; see Shutdown()), `env_` before
// `client_`. Several members are std::optional only because they are built
// in a later phase than their declaration slot (their dependencies are
// members declared before them, but filled in by an earlier phase).
//
// Not movable or copyable: the views, pickers and key dispatch hold
// references into this object's own members.

#include <atomic>
#include <condition_variable>
#include <functional>
#include <future>
#include <map>
#include <memory>
#include <mutex>
#include <optional>
#include <string>
#include <thread>
#include <vector>

#include <ftxui/component/component.hpp>
#include <ftxui/component/screen_interactive.hpp>

#include "minimal/client/startup_trust.hpp"
#include "minimal/client/last_selection.hpp"
#include "minimal/client/cli_args.hpp"
#include "minimal/client/command_catalog.hpp"
#include "minimal/client/command_router.hpp"
#include "minimal/client/keybinding_dispatch.hpp"
#include "minimal/client/plugins/observer_events.hpp"
#include "minimal/client/session_client.hpp"
#include "minimal/client/state.hpp"
#include "minimal/client/tui_bootstrap.hpp"
#include "minimal/client/view/frame_renderer.hpp"
#include "minimal/client/view/modal_stack.hpp"
#include "minimal/client/view/picker_controller.hpp"
#include "minimal/client/view/prompt_host.hpp"
#include "minimal/client/view/tab_activity.hpp"
#include "minimal/client/view/tab_ui.hpp"

namespace minimal::client::app {

// Also the TUI's own HostActions: what plugins queue (HostActionQueue) is
// applied to it on the UI thread.
class TuiApp final : private plugins::HostActions,
                     private plugins::PromptEditorHost,
                     private plugins::ChatHost {
public:
    explicit TuiApp(const ParsedArgs& args) : args_(args) {}
    ~TuiApp() { Shutdown(); }

    TuiApp(const TuiApp&) = delete;
    TuiApp& operator=(const TuiApp&) = delete;

    // The whole TUI session; returns the process exit code.
    int Run();

private:
    // What a quit / tab-close confirmation will act on, when answered: the
    // confirm modal chooses TERMINATE (destroy the sessions and everything in
    // flight) or DETACH (end only the streams; work finishes unattended and
    // /sessions reattaches).
    struct PendingClose {
        bool quit = false;
        // A tab close's question (CloseAskFor): what its unit may do. Quit
        // asks its own.
        CloseAsk ask = CloseAsk::kNone;
        // Render order. Each tab is a unit: ending it ends (or detaches) its
        // members with it (AppState::EndTabSessions).
        std::vector<std::string> tab_ids;
    };

    // --- startup phases, in Run()'s order ---
    // Connects and runs the startup --resume probe and the seed catalog fetch.
    int Connect();
    // Config, plugins, theme, keymap (tui_bootstrap.hpp). False: report and
    // exit.
    bool BuildEnvironment();
    // AppState, the command catalog cache, the startup resume, prompt
    // history, the focus seam.
    void BuildState();
    // The client-side /-command table (tui_commands.cpp).
    void RegisterClientCommands();
    void BuildEditor();
    void BuildModals();
    void BuildFrame();
    // The pump thread, and bracketed paste. (The server is held by the
    // client's presence call, not a heartbeat: SessionClient::HoldServer.)
    void StartBackground();
    // Undoes whatever the phases built, in the order the body documents --
    // from the normal return, the loop's catch, and the destructor (so an
    // exception out of ANY phase still joins the threads and detaches the
    // seams before members unwind). Idempotent.
    void Shutdown();

    // --- operations (what RunTui's lambdas were) ---
    CommandCatalogCache::Snapshot CurrentCatalog();

    // HostActions, applied on the UI thread.
    void InsertPrompt(const std::string& text) override;
    void SetTheme(const std::string& name) override { ApplyTheme(name); }
    void ChooseAgent(const std::string& name) override;
    void ChooseModel(const std::string& ref) override;
    void ChooseDefaultModel(const std::string& default_ref) override;
    void ChooseDefaultAgent(const std::string& default_name) override;
    void SetSubagentModel(const std::string& ref) override;
    // The "+ new session" row: a sessionless tab, focused.
    void NewTab() override;
    void OpenSession(const std::string& session_id, bool is_live) override;
    void SelectMember(const std::string& session_id) override;
    void PopOut(const std::string& session_id) override;
    void StopMember(const std::string& session_id) override;
    void TerminateMember(const std::string& session_id) override;
    void SetClientPluginEnabled(const std::string& id, bool enabled,
                                std::function<void(const std::string&)> done) override;
    // Shows the plugin view registered as `role` ("agents", ...); false, with
    // a notice, when none is.
    bool OpenRoleView(const std::string& role);
    // The role of the plugin modal showing ("" for none, or a modal with no
    // role): what a first message waiting on a choice watches.
    std::string ShownPluginModalRole() const;
    // HostUi's reads (HostFocusProvider::AttachReads).
    std::vector<plugins::KeyBindingInfo> KeyBindingsForPlugins() const;
    std::vector<CommandCatalogEntry> CatalogForPlugins();
    AppState::CommandScope CommandScope() const;
    void CloseTab(const std::string& id);
    std::string FocusedOrNewTab();
    // True (and the text kept in the editor, with a notice) while the
    // startup resume would be overtaken by a submission -- see
    // startup_resume_pending_.
    bool HeldForStartupResume(const std::string& text);
    // Puts text a reconnecting tab refused (AppState::SubmitChatTurn) back in
    // its prompt.
    void RestoreRefusedDraft(const std::string& tab, const std::string& text);
    // The create options every new tab starts from: the cwd's project root,
    // plus --agent/--model when given, else this project's remembered last
    // pick (a soft preference the server may fall back from).
    SessionClient::CreateOptions NewTabOptions() const;
    // PromptEditorHost (the focused tab's editor calls these).
    void SubmitChat(const std::string& text) override;
    void SubmitCommand(const std::string& line) override;
    std::shared_ptr<const std::vector<CommandCatalogEntry>> Commands() override;
    std::optional<std::vector<std::string>> Mentions(const std::string& prefix) override;
    plugins::PromptTimeline& History() override { return prompt_history_; }
    bool Matches(std::string_view action, const ftxui::Event& event) const override;
    void RequestRedraw() override;
    // ChatHost (every tab's chat pane).
    const plugins::MessageRendererRegistry& MessageRenderers() const override;
    const plugins::ToolResultRendererRegistry& ToolRenderers() const override;
    const plugins::DisplayRendererRegistry& DisplayRenderers() const override;
    const plugins::MarkdownEngine& Markdown() const override;
    std::string KeyFor(std::string_view action) const override;
    void CancelQueued(const std::string& tab_id, std::uint64_t turn_id) override;
    void Notice(const std::string& tab_id, const std::string& text) override;
    // A view's pane (the chat surface's Make, contained); the view's existing
    // one; a contained call into one.
    std::unique_ptr<plugins::ChatPane> MakeChatPane(const std::string& view_id);
    plugins::ChatPane* PaneOf(const std::string& view_id);
    static void GuardChat(const std::function<void()>& call);
    void ApplyTheme(const std::string& name);
    std::vector<std::string> ListThemeNames() const;
    void ClearFocusedNotice();
    void FocusedNotice(const std::string& text);
    void RequestQuit();
    void StageClose(std::vector<std::string> ids, bool quit, CloseAsk ask = CloseAsk::kNone);
    // The close/quit confirmation, through the "confirmation" prompt kind.
    ftxui::Component MakeQuitConfirm();
    // The startup "trust this directory?" question, same prompt kind.
    ftxui::Component MakeTrustConfirm(const TrustQuestion& question);
    void AnswerTrust(const std::string& root, const std::string& chosen);
    KeyContext MakeKeyContext();
    void RunPump();
    // Ends the pump and joins it; before the loop ends (quit_) and again in
    // Shutdown (idempotent).
    void StopPump();

    // --- members, in dependency (= declaration) order ---
    const ParsedArgs& args_;
    std::shared_ptr<SessionClient> client_;
    std::string server_target_;   // what Connect reached, and a reconnect reaches again
    std::optional<v1::SessionSummary> startup_resume_;
    // Started by Connect, collected by BuildEditor / BuildModals: both run
    // while the client plugins load. A future left uncollected (an early
    // return) blocks in its destructor until the call's own deadline; each
    // holds its own reference to the client.
    std::future<SessionClient::ListCommandsResult> seed_catalog_fetch_;
    std::future<std::optional<TrustQuestion>> startup_trust_fetch_;
    // Asked once the modals exist (Connect fetches it; BuildModals shows it).
    std::optional<TrustQuestion> startup_trust_;
    // MUST stay in place for the object's lifetime: several of its fields
    // hold pointers into ITS OWN other fields (tui_bootstrap.hpp's
    // address-stability contract).
    TuiEnvironment env_;

    std::shared_ptr<AppState> app_;
    // The pull-model catalog (see Connect's seed fetch). Destroyed before
    // `app_`; a fetch landing after that is dropped (the cache's completion
    // holds only a weak reference).
    std::optional<CommandCatalogCache> command_catalog_cache_;

    ftxui::ScreenInteractive screen_ = ftxui::ScreenInteractive::FullscreenAlternateScreen();
    std::function<void()> quit_;

    // --- frame state (loop thread only) ---
    PerTabPromptEditors prompt_editors_;
    PromptHistory prompt_history_;
    // The last agent/model picked per project (data dir); unset when the data
    // dir cannot be resolved -- picks are then not remembered.
    // Shared: AppState's hooks (run on the RPC worker too) keep it alive.
    std::shared_ptr<const LastSelectionStore> last_selection_;
    MentionQuerySlots mention_slots_;
    // HostUi::Activity's snapshot, rebuilt on change.
    TabActivityFeed activity_feed_;
    // HostUi::ModelCatalog's answer, from the presence stream: written on the
    // presence reader's thread (SessionClient::SetPresenceListener), read on
    // the UI thread. Shared with the listener, which Shutdown removes.
    struct ModelCatalogFeed {
        std::mutex mutex;
        plugins::ModelCatalogStatus status;
    };
    std::shared_ptr<ModelCatalogFeed> model_catalog_ = std::make_shared<ModelCatalogFeed>();
    // Every modal's visibility flag lives in the stack (view/modal_stack.hpp);
    // these names are references into it.
    ModalStack modals_;
    bool& show_quit_confirm_ = modals_.Flag(ModalId::kQuitConfirm);
    bool& show_trust_confirm_ = modals_.Flag(ModalId::kTrustConfirm);
    bool& show_permission_ = modals_.Flag(ModalId::kPermission);
    bool& show_confirmation_ = modals_.Flag(ModalId::kConfirmation);
    bool& show_plugin_modal_ = modals_.Flag(ModalId::kPluginModal);
    bool& show_prompt_ = modals_.Flag(ModalId::kPluginPrompt);
    PendingClose pending_close_;
    // Per-session UI caches, keyed by VIEW id (AppState::TabSnapshot::view_id
    // -- one per session shown, a sessionless tab's included). The
    // maintenance pass prunes a view whose slot is gone.
    std::map<std::string, TabUi> tab_ui_;

    MentionSuggestor suggest_;
    CommandRouter command_router_;
    // Commands()'s answer and what it was built from.
    struct EditorCatalog {
        CommandCatalogCache::Snapshot source;
        bool sessioned = false;
        std::shared_ptr<const std::vector<CommandCatalogEntry>> usable;
    } editor_catalog_;
    // The editor's and the chat surface's declared actions, for the keymap
    // listing; the chat surface's ids, for the dispatch.
    std::vector<plugins::DeclaredAction> editor_actions_;
    std::vector<std::string> chat_action_ids_;
    ftxui::Component editor_;

    // --- modal slots: stable hosts whose inner component is swapped ---
    std::shared_ptr<ftxui::Component> permission_child_ = std::make_shared<ftxui::Component>();
    std::shared_ptr<ftxui::Component> confirmation_child_ = std::make_shared<ftxui::Component>();
    std::shared_ptr<ftxui::Component> prompt_child_ = std::make_shared<ftxui::Component>();
    std::shared_ptr<ftxui::Component> plugin_modal_child_ = std::make_shared<ftxui::Component>();
    std::shared_ptr<ftxui::Component> quit_confirm_child_ = std::make_shared<ftxui::Component>();
    std::shared_ptr<ftxui::Component> trust_confirm_child_ = std::make_shared<ftxui::Component>();
    std::optional<PickerController> picker_controller_;
    // The modal host the plugin modals render in (ModalHost over the slot).
    ftxui::Component plugin_modal_host_;

    // --- frame ---
    std::optional<plugins::ObserverPump> observer_pump_;
    // Never moved once built: Focused()/FocusedDetails() return references
    // into its own members, which the renderer and key dispatch hold.
    std::optional<TabMaintenance> tab_maintenance_;
    std::optional<FrameRenderer> frame_renderer_;
    std::optional<KeyContext> key_ctx_;
    // Coalescing for the pump's Event::Custom posts, cleared by the frame's
    // outermost CatchEvent (the one handler that sees every consumed event).
    std::atomic<bool> custom_event_in_flight_{false};
    ftxui::Component final_tree_;

    // --- background ---
    // The pump's run flag: it polls this every tick.
    std::atomic<bool> running_{false};
    // The startup --resume is queued and has not finished (BuildState): a
    // submission on the still-empty app would open a fresh tab instead of
    // landing in the session being opened, so it is held back meanwhile.
    std::atomic<bool> startup_resume_pending_{false};
    // The last trust answer's record call, queued on the RPC worker; whoever
    // flips `claimed` first -- the job, or Shutdown after the queue stopped --
    // runs it (AnswerTrust).
    struct PendingTrustDecide {
        std::shared_ptr<std::atomic<bool>> claimed;
        std::function<void()> run;
    };
    std::optional<PendingTrustDecide> pending_trust_decide_;
    std::thread pump_;
    bool bracketed_paste_ = false;
    bool shut_down_ = false;
};

}  // namespace minimal::client::app
