#pragma once

// Per-session UI caches and the frame's maintenance pass, factored out of
// RunTui (app.cpp). TabUi is genuinely UI-plumbing data (a streaming view,
// grant-checkbox state, a ChatView instance) that RunTui's still-inline
// render body indexes directly by VIEW id (AppState::TabSnapshot::view_id:
// one per session shown, shared by every tab showing it) -- it stays a plain
// std::map<std::string, TabUi> RunTui owns, the same as before; only the
// LOGIC that maintains it (TabMaintenance) moves into a class here.
//
// TabMaintenance does NOT own `tab_ui`: it takes it by reference in
// Dependencies, the same pattern KeyContext and PickerController::
// Dependencies already use for everything else RunTui owns. This matters
// for declaration ORDER, not just style -- close_tab (RunTui, defined
// before TabMaintenance can be constructed: it needs open_picker/
// plugin_modal_child, which are built later) erases from `tab_ui` directly,
// so the map itself must exist as an ordinary RunTui local from the point
// TabUi's type is known, not appear only once every dependency of the
// maintenance logic is available.

#include <atomic>
#include <chrono>
#include <cstdint>
#include <functional>
#include <map>
#include <memory>
#include <optional>
#include <set>
#include <string>
#include <string_view>
#include <vector>

#include <ftxui/component/component.hpp>

#include <nlohmann/json.hpp>

#include "minimal/client/plugins/attention_state.hpp"
#include "minimal/client/plugins/plugin_view_entry.hpp"
#include "minimal/client/sdk/client_registries.hpp"
#include "minimal/client/sdk/theme.hpp"
#include "minimal/client/scrollback_refresh.hpp"
#include "minimal/client/state.hpp"
#include "minimal/client/ui_config.hpp"
#include "minimal/client/view/modal_reveal_gate.hpp"

namespace minimal::client {

// Core's side of the consent prompts ("permission", "permission_batch",
// "confirmation"): plugin renderers draw them (consent-prompts, bundled; the
// three kinds required at startup), core builds the payload and reads the
// answer, failing closed.
//
// The renderer registered for `kind`, built over `payload`; nullptr (logged)
// when none is registered or it throws -- the caller answers "no" at once.
// `origin`: which member of the tab's unit asks (empty: the TUI's own).
ftxui::Component MakeConsentModal(const plugins::PromptRendererRegistry& registry,
                                  std::string_view kind, const nlohmann::json& payload,
                                  const std::string& asker, const Theme& theme,
                                  std::function<void(plugins::PromptReply)> reply,
                                  const plugins::PromptOrigin& origin = {});
nlohmann::json PermissionPayload(const PendingPermission& request);
// The origin as a batch item carries it: {"session_id", "path":
// [{"session_id", "title"}], "elsewhere"}.
nlohmann::json OriginPayload(const plugins::PromptOrigin& origin);
// Which member of the tab's unit asks `prompt`.
plugins::PromptOrigin OriginOf(const AppState::UnitPrompt& prompt);

// The "permission_batch" kind: a unit's pending permissions as ONE list
// (docs/EXTENSIBILITY.md §4.2). Each item is a "permission" payload plus its
// "id" (UnitPrompt::key: unique in the unit, which a request id alone is
// not), "asker" and "origin". `engaged`: the list replaces one the user was
// answering in -- "engaged": true, and the renderer may carry the old
// list's state over (its cursor, arming, typing rule and ticks).
nlohmann::json PermissionBatchPayload(const std::vector<AppState::UnitPrompt>& items,
                                      bool engaged = false);

// What a batch's replies have done so far, shared by its modal's reply and
// the maintenance pass that decides whether the modal still stands.
struct PermissionBatch {
    std::map<std::string, AppState::UnitPrompt> items;   // by UnitPrompt::key
    // Sent, or handed to the item's own prompt (`opened`) -- or, for a
    // `failed` batch, denied whatever the stream said: a request that leaves
    // the unit's pending set from here does not unmake the batch.
    std::set<std::string> answered;
    // An item the user opened in its own "permission" prompt (to deny with
    // a message, stop the turn, read its whole preview); "" none. Set by the
    // reply; the next maintenance pass takes it over (UnitPromptUi::opened).
    std::string opened;
    // A send the stream refused: the item still waits, and the list (which
    // marked it answered) must be rebuilt to show it.
    bool refused = false;
    // No renderer drew the list: its items were answered no at once -- each
    // once, a send the stream refused too (nothing shows it to retry).
    bool failed = false;
};
// Applies one "permission_batch" reply: {"answers": [{"id", "decision":
// "allow" | "deny", "granted_keys"}]} answers those items (each once,
// granting only what it offered); {"open": id} hands that item to its own
// prompt. Anything else -- not ANSWERED (a dismissal, a renderer fault), or
// an answer of neither shape -- denies every item not answered yet: the
// workers are parked on them. Returns true when the prompt layer must be
// looked at again: an item opened, or a send the stream refused (the batch
// is then `refused`, and rebuilt).
// `send` answers one item as a "permission" reply (AnswerPermissionFromReply)
// and says whether it went out; one that did not stays to answer.
using PermissionSend = std::function<bool(const std::string& session_id,
                                          const PendingPermission& request,
                                          const plugins::PromptReply& reply)>;
bool ApplyPermissionBatchReply(const PermissionSend& send, PermissionBatch& batch,
                               const plugins::PromptReply& reply);
// What the user is shown of a prompt: its request, and whether its asker is
// the member the tab shows -- the marking (PromptOrigin::elsewhere) follows
// that. A new one waits for the user's typing to settle (ModalRevealGate),
// so a modal is not taken for the chat's -- or the shown member's own
// question for another's -- mid-keystroke.
std::string PromptRevealKey(const AppState::UnitPrompt& prompt);
// What a single prompt's modal is built for: what it shows (PromptRevealKey)
// and who asks. A new key rebuilds the modal rather than leave a child's
// question unmarked once another member is shown, or the shown member's own
// marked as another's. The asker's name lands late only when nothing had
// said it yet (UnitPrompt::asker): the modal is rebuilt naming it, the same
// question still shown (what was typed in it goes, as with a marking
// change) -- unless the user has worked in it already: then it stays as it
// is, their input with it, the name not taken. One no renderer could draw
// was answered no already, and is not built again for a name.
std::string PromptUiKey(const AppState::UnitPrompt& prompt);
// Whether `batch` still stands over `permissions`, the unit's waiting ones
// it asks (MaintainModals leaves out an opened item and the settled ones):
// it holds every one, each marked as it is now, still holds one, and none
// it held left except through it (answered or opened). Else it is rebuilt
// -- a new request, one answered elsewhere, a marking changed, a send the
// stream refused.
bool PermissionBatchStands(const PermissionBatch& batch,
                           const std::vector<AppState::UnitPrompt>& permissions);
// Takes each held item's asker as `permissions` now name it; true when one
// changed. A standing batch whose asker was named late is rebuilt in place:
// the same list and key, still shown, its answers and opened item kept --
// unless the user has worked in it (UnitPromptUi::batch_touched): it stays
// as it is, the name not taken.
bool RenameBatchItems(PermissionBatch& batch,
                      const std::vector<AppState::UnitPrompt>& permissions);
// `safe_option`: the option that backs out (one of `options`), or empty when
// every option acts -- the renderer focuses it first and maps Escape to it.
nlohmann::json ConfirmationPayload(const std::string& kind, const std::string& title,
                                   const std::string& detail,
                                   const std::vector<std::string>& options,
                                   const std::string& safe_option);
// Answers `request` from a "permission" reply: allow only on an ANSWERED
// {"decision":"allow"}, granting only offered keys; deny otherwise. Returns
// whether the answer went out (a refused send keeps the request pending).
bool AnswerPermissionFromReply(AppState& app, const std::string& session_id,
                               const PendingPermission& request, const plugins::PromptReply& reply);
// Wraps a modal's answer: `send` reports whether the answer went out, and
// once one has, every later reply is dropped -- the modal stays up until the
// next maintenance pass, and keys already queued could answer again. A
// refused send does not latch: the next reply is the retry.
std::function<void(plugins::PromptReply)> SendOnce(
    std::function<bool(const plugins::PromptReply&)> send);
// A "confirmation" reply's choice: one of `options`, or "" (do not proceed).
std::string ConfirmationChoice(const std::vector<std::string>& options,
                               const plugins::PromptReply& reply);

// One tab's prompt layer: the questions of every member of its unit, one
// modal at a time (TabMaintenance::MaintainModals). Kept per TAB, not per
// shown session: the app's modal slots are shared, and focus A -> B -> A, or
// showing another member, used to rebuild the modal from scratch -- a
// half-typed deny message or partial answers were lost. The shared slot is
// pointed at the focused tab's own component instead.
struct UnitPromptUi {
    // The single prompt up now (or the opened batch item's), the key it was
    // last seen under ("<kind>:<PromptUiKey>": what it was built for, or a
    // late name it was kept through) and what it shows
    // ("<kind>:<PromptRevealKey>"); "" none. Rebuilt only for a NEW key --
    // and not for a new asker alone when none could be built, or once the
    // user has worked in it (single_touched).
    std::string single_key;
    std::string single_question;
    // The UnitPrompt::key the single prompt was built for ("" none).
    std::string single_prompt;
    ftxui::Component single;
    // Set once the single prompt takes an event (MakeFailClosedModal): what
    // the user did in it would go with a rebuild, so a new asker's name
    // alone no longer rebuilds it.
    std::shared_ptr<bool> single_touched;
    // Set once the single prompt's modal faulted (a render or event threw)
    // and answered no: it draws nothing from then on, so the pass settles it.
    std::shared_ptr<bool> single_faulted;
    // What the single prompt was last SHOWN for (ModalRevealGate): built
    // when it arrives, shown once the user's typing settles.
    std::string single_revealed_for;
    // The batched list, while several permissions wait: what it answered so
    // far, its modal, a key minted per build, and the key last shown.
    std::shared_ptr<PermissionBatch> batch;
    ftxui::Component batch_modal;
    std::string batch_key;
    std::string batch_revealed_for;
    // As single_touched, for the list.
    std::shared_ptr<bool> batch_touched;
    // The list replaces one the user was working in (shown, and a key it
    // took -- or itself such a list): it is shown at once and says so (the
    // payload's `engaged`, for the renderer to carry the old list's cursor,
    // arming and typing over), so a key meant for the list is neither spent
    // re-arming it nor sent to the prompt while a reveal waits.
    bool batch_engaged = false;
    // The list last replaced, held until the next one is built: a renderer
    // may carry state across from it (the payload's `engaged` says how
    // much), and nothing else holds it -- the slot not once another tab's
    // prompt was presented, the tab not once a single prompt (an opened
    // item, or one left alone) showed between the two lists. A single
    // prompt shown at all ends the engagement (batch_engaged and
    // batch_touched reset): the user's keys go to it.
    ftxui::Component batch_replaced;
    // A single prompt showed over the list, which still stands: shown again,
    // it is rebuilt unengaged -- its ticks carried, its arming not.
    bool batch_disarm = false;
    // Items a batch that is gone answered and that still wait (a failed
    // batch's refused sends), and a question asked on its own (an opened
    // item, a lone one) none could be drawn for or whose prompt faulted:
    // never asked again here until they go. Keyed by UnitPrompt::key with
    // the arrival it was settled at -- the same request arriving again (a
    // replay after a reattach) is a new question.
    std::map<std::string, std::uint64_t> settled;
    // The item the user opened from a batch (PermissionBatch::opened, taken
    // over by the pass after the reply), or a lone permission they worked in
    // when another arrived: answered in its own prompt, kept open across the
    // batch's rebuilds -- a new batch asks the rest -- until it is answered.
    // "" none.
    std::string opened;
};

struct TabUi {
    // The tab's chat pane (the chat surface's, one per tab): a view's row
    // cache keyed by a per-session transcript_version served tab A's rows as
    // tab B's whenever the versions collided -- one pane per tab makes that
    // impossible by construction. Null until the tab first needs one.
    std::unique_ptr<plugins::ChatPane> chat;
    // How often the chat surface failed to make `chat` (threw, or gave
    // none): at kMaxPluginThrows it is asked no more for this tab.
    int chat_make_failures = 0;
    // VIEW-display notice side-effects fire ONCE per notice, keyed on the
    // notice's sequence number (see TabMaintenance::HandleNotice).
    uint64_t handled_notice_seq = 0;
    // Each slot's own finalized_for_turn fires that segment's one
    // authoritative reparse (see TabMaintenance::Maintain); slots live and
    // die with their segment ids, so no turn-boundary wholesale recreation
    // is needed.
    // The newest-slice refresh state machine (T2, reworked): submitted on a
    // version mismatch, resolved via Snapshot::refresh_seq, with the
    // submit/latch/mark-current decision in AdvanceScrollbackRefresh
    // (chat_model.hpp) -- the pure seam where the "user prompt seen only on
    // the first message" bug is now unit-tested.
    ScrollbackRefreshState refresh;
};

// THE MAINTENANCE PASS: everything the frame needs but must not do from
// Render -- a fresh focused-tab snapshot, the per-tab streaming/refresh
// bookkeeping, and the once-per-notice VIEW side-effects (a View-display
// CommandResult may stage a modal and run a bounded RPC; doing that inside
// the renderer made the frame stall and the staged modal unclosable). Run()
// is meant to be called from the event path (RunTui's root CatchEvent),
// never from a Renderer.
class TabMaintenance {
public:
    struct Dependencies {
        AppState& app;
        plugins::ViewRegistry& view_registry;
        std::vector<plugins::PluginViewEntry>& plugin_views;
        std::shared_ptr<ftxui::Component>& plugin_modal_child;
        bool& show_plugin_modal;
        // Drains PickerController's async fetch completions and rebuilds
        // whichever picker's component they belong to (PickerController::Poll).
        // Called every pass BEFORE the version-gate below can skip it: a
        // completion's own NotifyExternalUpdate() is what bumps UiVersion()
        // and gets Run() past that gate in the first place, so placing this
        // call anywhere else would either miss it or need its own separate
        // wake path. A picker fetch that runs on AppState's RPC worker
        // (session/agent/model lists, previously synchronous RPCs up to 15 s
        // on the loop thread -- ARCHITECTURE.md review) must never touch its
        // modal's Component slot from that thread; this is the loop-thread
        // side of that handoff.
        // (It also applies plugins' queued HostUi view requests: the same
        // "loop-thread side of a cross-thread handoff" shape.)
        std::function<void()> drain_loop_work;
        // NOT owned -- see the file comment on declaration ordering.
        std::map<std::string, TabUi>& tab_ui;

        // Part 3.2: the ChatView construction, and the permission/
        // confirmation modal rebuild-on-new-request logic, both moved here
        // from FrameRenderer::Render() -- see tab_ui.cpp's MaintainModals
        // for why (Render() must stay a pure read; deciding "is this a NEW
        // request" and rebuilding a modal component are event-path
        // decisions, not render-path ones).
        const Theme& theme;
        // Plugin prompts are drawn by the renderer registered for their kind;
        // an unclaimed kind is answered UNAVAILABLE (see MaintainModals).
        const plugins::PromptRendererRegistry& prompt_registry;
        std::shared_ptr<ftxui::Component>& permission_child;
        bool& show_permission;
        std::shared_ptr<ftxui::Component>& confirmation_child;
        bool& show_confirmation;
        std::shared_ptr<ftxui::Component>& prompt_child;
        bool& show_prompt;
        // Makes view `view_id`'s chat pane (the chat surface's Make,
        // contained: null when it threw).
        std::function<std::unique_ptr<plugins::ChatPane>(const std::string& view_id)> make_chat_pane;
        // A view's caches are about to go (its session's slot is gone):
        // whatever else keys on them lets go first. Optional.
        std::function<void(TabUi& ui)> forget_view;
    };

    explicit TabMaintenance(Dependencies deps);

    // Gated on AppState::UiVersion(): every AppState mutation bumps it at
    // its own entry point, so "unchanged since the last pass" is a sound
    // proxy for "nothing Maintain()/HandleNotice() would read has changed
    // either" -- skips the light GetAllTabs() plus the full deep
    // GetDetails() protobuf copy otherwise paid on every event, including
    // every keystroke and mouse move that never touches AppState at all.
    void Run();

    // What the last successful pass settled on: the focused tab's TAB id
    // (AppState's tab handle -- valid for sessionless tabs too). References
    // into this object's own members -- valid as long as this TabMaintenance
    // is (RunTui declares one plain local and never relocates it, same
    // requirement as PickerController/KeyContext's dependents).
    // THE chat pane builder for a tab (no-op when `ui` already has one): the
    // maintenance pass calls it for the focused tab, and FrameRenderer for
    // the race where a frame renders a tab this pass has not processed yet.
    void EnsureChatPane(const std::string& view_id, TabUi& ui);

    const std::string& Focused() const { return focused_; }
    // The focused tab's shown member's VIEW id: what `tab_ui` is keyed by.
    const std::string& FocusedView() const { return focused_view_; }
    const SessionState::Snapshot& FocusedDetails() const { return focused_details_; }
    // The chat surface's view of FocusedDetails(), built with it -- once per
    // pass, not per render (ftxui renders on every event, mouse moves too).
    const plugins::ChatFrame& FocusedChatFrame() const { return focused_frame_; }

    // True once a scrollback refresh held back by the failure backoff is due
    // to retry. Nothing else wakes an idle frame for it (a failed fetch moves
    // no UiVersion once it has resolved), so the render pump polls this.
    // Safe from the pump thread, as RerunDue and ModalRevealDue below are;
    // nothing else here is.
    bool RefreshRetryDue(std::chrono::steady_clock::time_point now =
                             std::chrono::steady_clock::now()) const;

    // A key went to the frame: a modal arriving now waits for typing to
    // settle (ModalRevealGate). Loop thread, before Run().
    void NoteKeystroke(std::chrono::steady_clock::time_point at = std::chrono::steady_clock::now()) {
        reveal_gate_.NoteKeystroke(at);
    }
    // The last one NoteKeystroke noted (none yet: nullopt) -- HostUi::LastKeyAt.
    // Loop thread.
    std::optional<std::chrono::steady_clock::time_point> LastKeyAt() const {
        return reveal_gate_.last_key();
    }
    // True once a batch reply asked for another pass (an item opened in its
    // own prompt, a refused send): the pump wakes a frame for it, as for
    // RefreshRetryDue. Safe from the pump thread.
    bool RerunDue() const { return rerun_->load(std::memory_order_acquire); }
    // True once a modal held back for typing may show: the pump wakes a
    // frame for it, as for RefreshRetryDue. Safe from the pump thread.
    bool ModalRevealDue(std::chrono::steady_clock::time_point now =
                            std::chrono::steady_clock::now()) const;

    // The prompt layer for the focused tab's unit (unit_prompts.hpp's
    // rules): the oldest question first; several permissions as one batched
    // list. Run() calls it with the focused tab's questions, and only when
    // a tab is focused (it hides every prompt itself in the no-tab case);
    // a test drives it with questions of its own.
    void MaintainModals(const std::vector<AppState::UnitPrompt>& prompts);

private:
    SessionState::Snapshot Maintain(const std::string& view_id, SessionState::Snapshot snap);
    void HandleNotice(const SessionState::Snapshot& snap);
    // The modal for one question, built when its key is new.
    void ShowSingle(UnitPromptUi& ui, const AppState::UnitPrompt& prompt);
    // `refuse`, as the single modal's fault handler: marks it faulted first.
    std::function<void()> Faulting(UnitPromptUi& ui, std::function<void()> refuse);
    // A single modal is up and not faulted.
    static bool SingleDrawn(const UnitPromptUi& ui);
    // The host's three prompt slots: the permission one (the batch's too),
    // the confirmation one, and the plugin prompts'.
    enum class PromptSlot { kPermission, kConfirmation, kPlugin };
    // Points `slot` at `modal`, shown or held back, hiding the others.
    void Present(PromptSlot slot, const ftxui::Component& modal, bool shown);
    void HideAll();

    Dependencies deps_;
    std::string focused_;
    std::string focused_view_;
    SessionState::Snapshot focused_details_;
    plugins::ChatFrame focused_frame_;
    // Sentinel, not 0: forces the first call (before the loop starts) to
    // run regardless of whatever OpenTab's own bumps left UiVersion at.
    uint64_t last_ui_version_ = static_cast<uint64_t>(-1);
    // The focused tab's backoff-held refresh deadline (steady_clock ticks
    // since epoch), 0 when none is waiting. Atomic: read by the pump thread
    // through RefreshRetryDue.
    std::atomic<int64_t> refresh_retry_at_{0};
    // Each open tab's prompt layer, by tab id (pruned with the tabs).
    std::map<std::string, UnitPromptUi> unit_prompts_;
    // Mints batch keys: a rebuilt list is a new modal to the reveal gate.
    std::uint64_t next_batch_ = 0;
    // A batch reply opened an item or had a send refused: the next pass must
    // run whatever UiVersion says (neither moved AppState). Set on the loop
    // thread by the reply, read by the pump (RerunDue).
    std::shared_ptr<std::atomic<bool>> rerun_ = std::make_shared<std::atomic<bool>>(false);
    ModalRevealGate reveal_gate_;
    // When the earliest held modal may show (steady_clock ticks), 0 when
    // none is held. Atomic: read by the pump thread through ModalRevealDue.
    std::atomic<int64_t> modal_reveal_at_{0};
    // Shows a built modal unless the gate holds it, arming the wake if so.
    bool Reveal(std::string& revealed_for, const std::string& request_id);
};

}  // namespace minimal::client
