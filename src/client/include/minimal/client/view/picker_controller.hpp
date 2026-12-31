#pragma once

// What core still does for the pickers, now that the pickers themselves are
// plugin views ("sessions", "subagents", "agents", "models",
// "subagent-models"): the orchestration behind the HostActions verbs they
// call -- staging a tab's desired agent or model, opening a stored or a
// subagent session -- and the first-message flow that needs a choice made
// before the message can create its session (EnsureSelectionThen), which
// opens those views by role and waits on them.
//
// ASYNC: the RPCs here (ListAgentPresets/ListModels for the first-message
// check, AttachTab/ResumeTab on open) run on AppState's
// RPC worker via RunOnRpcQueue, never the FTXUI loop thread. Their results
// come back to the loop thread through QueueApply, drained by Poll() from
// TabMaintenance::Run().

#include <cstdint>
#include <deque>
#include <functional>
#include <map>
#include <mutex>
#include <string>
#include <vector>

#include "minimal/client/session_client.hpp"
#include "minimal/client/state.hpp"

namespace minimal::client {

class PickerController {
public:
    struct Dependencies {
        SessionClient& client;
        AppState& app;
        // The desired-state choices stage onto the FOCUSED tab -- which may
        // not EXIST: a bare /agent typed on the empty startup app opens its
        // view with zero tabs, and staging onto FocusedTabId() then silently
        // dropped the choice, so the first message created the session on
        // the configured default instead. Same action typing takes: the
        // focused tab, or a fresh sessionless one.
        std::function<std::string()> focused_or_new_tab;
        // Shows the view registered under a role id ("agents", "models":
        // the server's view_hint names) -- a plugin's picker. False, with a
        // notice saying so, when no view answers to it.
        std::function<bool(const std::string& role)> open_role_view;
        // A plugin modal is up, a role view or any other (null: none ever
        // is). A waiting message is not asked over one the user opened.
        std::function<bool()> modal_up{};
    };

    explicit PickerController(Dependencies deps);

    // The first message on a sessionless tab: when the tab has no agent (or
    // no model) chosen and the server has no default for it -- several to
    // choose from and no usable settings.json value -- opens the "agents"
    // view, then the "models" view, and runs `send` once both are chosen.
    // The picks are staged like any choice, so they are remembered for the
    // project. A view closed without a choice runs `cancel` instead.
    // Everything chosen, a default available, or an already-sessioned tab:
    // `send` without asking -- after an older message for the same tab
    // still waiting on its choice or its listings, which goes first, so the
    // two keep their order. Loop thread only.
    // Several tabs' first messages waiting on a choice queue, oldest first:
    // the views serve one at a time, focused on its tab, and the next opens
    // once the last one's view has closed (WatchPendingView). None cancels
    // another.
    // Until it is sent or cancelled the message is queued work -- through
    // its listings and its wait for a choice alike: the tab's close and quit
    // ask first (AppState::NoteSelectionCheck), and their answer settles it
    // (SettleChecksAtClose).
    void EnsureSelectionThen(const std::string& tab, std::function<void()> send,
                             std::function<void()> cancel);

    // `tabs` close (quit's included): each first message there still
    // waiting -- on its selection check, or on a choice, asked or queued --
    // goes now, oldest first, when `send` (a detach), with the choice in
    // effect: none, so the server's default or the project's remembered
    // pick. Not `send` ("close anyway", "stop all"): dropped, as a backlog
    // not yet sent is. Other tabs' waits are untouched. The check's own
    // answer, landing later, finds nothing to do. Loop thread.
    void SettleChecksAtClose(const std::vector<std::string>& tabs, bool send);

    // The bare /agent and /model (and their keys): the "agents" / "models"
    // role views.
    void OpenAgentPicker();
    void OpenModelPicker();

    // HostActions, from the role views: stage the tab's desired agent or
    // model (with the tab notice), then continue a waiting first message.
    void ChooseAgent(const std::string& name);
    void ChooseModel(const std::string& ref);
    void ChooseDefaultModel(const std::string& default_ref);
    void ChooseDefaultAgent(const std::string& default_name);
    // `/subagent-model <ref|inherit>` on the focused tab.
    void SetSubagentModel(const std::string& ref);
    // HostActions::OpenSession / SelectMember (see host.hpp). OpenSession
    // opens the session's UNIT: a tab already holding it shows it; a run
    // group's member opens in the group's tab; a run under a unit top in
    // the top's tab (one open here, else the top attached when live), shown
    // there; anything else in a tab rooted at it --
    // attached when live, resumed when stored. Off the loop thread.
    void OpenSession(const std::string& session_id, bool is_live);
    // Shows `session_id` in the focused tab when it is in its unit -- asking
    // the store where it sits when the member index does not know it -- and
    // opens its own unit (OpenSession) otherwise.
    void SelectMember(const std::string& session_id);
    // HostActions::PopOut / StopMember / TerminateMember: the focused tab's
    // member -- asking the store where it sits when the member index does
    // not know it; one outside the unit is refused with a notice.
    void PopOut(const std::string& session_id);
    void StopMember(const std::string& session_id, bool terminate);

    // Every pump pass, after the plugins' view requests, with the role of
    // the plugin modal showing ("" = none, or one with no role): a waiting
    // first message whose role view is gone without a choice is cancelled
    // (Escape closes a plugin modal in the host, unseen by the plugin); and
    // with no plugin modal up (Dependencies::modal_up), the next waiting one
    // is asked.
    void WatchPendingView(const std::string& shown_modal);

    // Drains completed async work onto the loop thread. Call every pass,
    // unconditionally -- cheap (one lock, an empty check) when nothing is
    // pending. See TabMaintenance::Run.
    void Poll();

private:
    // Queues `apply` to run on the LOOP THREAD from the next Poll(), and
    // wakes the pump so that Poll() actually gets called.
    void QueueApply(std::function<void()> apply);
    // A live session attaches, a stored one resumes (see the definition for
    // why the split is load-bearing). RPC worker.
    std::string AttachOrResume(const std::string& session_id, bool is_live);
    // OpenSession's body, on the RPC worker.
    void OpenSessionNow(const std::string& session_id, bool is_live);

    // A first message waiting on EnsureSelectionThen's views.
    struct PendingSelection {
        std::string tab{};
        std::function<void()> send{};
        std::function<void()> cancel{};
        bool need_agent = false;
        bool need_model = false;
        std::string awaiting{};  // the role view it waits on ("" = none open)
    };
    // After a choice (`chosen`) or a view closed without one, for the wait
    // the open view serves: opens the next view it still needs, or sends /
    // cancels it. The next wait is not asked here: the answered view's own
    // close is still queued, and would close the view opened for it.
    void ContinuePendingSelection(bool chosen);
    // Asks the oldest wait no view serves yet, then the next, until one
    // waits on an open view or none is left -- not while a plugin modal is
    // up, unless it is the view of a wait just settled (`over_own_view`):
    // the next wait's view replaces it.
    void ServeWaiting(bool over_own_view = false);
    // Takes the waits whose tab `match`es out of the queue, oldest first.
    // `view_left`: the asked one is among them, its view still up -- the
    // caller hands it to the next wait (ServeWaiting(true)) once it has
    // settled them.
    std::vector<PendingSelection> TakeWaits(const std::function<bool(const std::string&)>& match,
                                            bool& view_left);
    // The front wait's next step: its next view, or its send (cancel when
    // its tab is gone, or no view opens).
    void StepFront();
    // Before a newer message for `tab` goes ahead without a choice: sends
    // (or, the tab gone, cancels) the older ones still waiting there.
    void SettlePendingFor(const std::string& tab, bool tab_exists);
    // The tab a choice is staged on (see ChooseAgent).
    std::string ChoiceTab();

    Dependencies deps_;
    // The first messages waiting on a choice, oldest first. The front one is
    // the one a view is open for (`awaiting`), or the next to be asked; the
    // rest wait their turn. A deque: it is pushed at the back and served from
    // the front. Loop thread only.
    std::deque<PendingSelection> waiting_;
    // The first messages whose listings are still out, by check id: the bulk
    // lane's FIFO, then QueueApply's, so oldest first. A newer message for a
    // tab waits behind its checks (Asking). Held here, not in the queued job:
    // the job is discarded at quit, and the close's answer settles the
    // message (SettleChecksAtClose). Loop thread only.
    struct Check {
        std::string tab{};
        std::function<void()> send{};
        std::function<void()> cancel{};
    };
    std::map<std::uint64_t, Check> checks_;
    std::uint64_t next_check_ = 0;
    bool Asking(const std::string& tab) const;
    std::mutex async_mtx_;
    std::vector<std::function<void()>> pending_apply_;
};

}  // namespace minimal::client
