#include "minimal/client/view/picker_controller.hpp"

#include <algorithm>
#include <optional>
#include <set>
#include <utility>

#include "minimal/common/logger.hpp"

namespace minimal::client {

PickerController::PickerController(Dependencies deps) : deps_(std::move(deps)) {}

// The picker's open action, decided per ROW: a LIVE session (is_live -- a
// Session object still exists server-side, attached or detached) ATTACHES to
// the running instance, the way the row's label has always claimed; a stored
// one RESUMES from the transcript. Routing a live session through ResumeTab
// instead made the server refuse the resume with "already open" -- the exact
// "resume failed" a user saw after quitting with ctrl+c (which detaches, and
// leaves every session live) and reopening the client.
//
// Runs on AppState's RPC worker (see the file comment) -- AttachTab/ResumeTab
// carry 5 s deadlines, which used to block the loop thread on every open.
// `is_live` is resolved by the CALLER, on the loop thread, before this is
// queued -- `is_live` false (not found in the fetched pages: a stale picker,
// or the picker was never asked) falls straight through to resume, the only
// meaningful try when there is nothing to attach to that the list knows of.
std::string PickerController::AttachOrResume(const std::string& session_id, bool is_live) {
    if (is_live) {
        // The unit rooted at it, its members listed: the ones that ended
        // before this client looked announce nothing.
        if (std::string attached = deps_.app.AttachSessionGroup(session_id, /*unit_root=*/"");
            !attached.empty()) {
            return attached;
        }
        // is_live was stale -- the session ended between the list fetch and
        // this click (or this client already had the tab, which both paths
        // handle). Resume is the remaining option, and its failure is
        // visible (an Error-state tab), never silent.
    }
    return deps_.app.ResumeTab(session_id);
}

// HostActions::OpenSession, from the "sessions" view. Off the loop thread:
// the attach/resume RPCs carry 5 s deadlines.
void PickerController::OpenSession(const std::string& session_id, bool is_live) {
    deps_.app.RunOnRpcQueue([this, session_id, is_live] { OpenSessionNow(session_id, is_live); });
}

void PickerController::OpenSessionNow(const std::string& session_id, bool is_live) {
    // In a tab already: shown there (one place per session).
    if (const std::string open = deps_.app.TabOfSession(session_id); !open.empty()) {
        deps_.app.SetFocusedTab(open);
        deps_.app.SelectMember(open, session_id);
        return;
    }
    // Where it sits decides which unit it opens in.
    const std::uint64_t stamp = deps_.app.ListingStamp();
    const auto row = deps_.client.GetSession(session_id);
    if (row.status.ok()) {
        const auto& summary = row.summary;
        deps_.app.NoteListed(summary, stamp);
        is_live = summary.is_live();
        // A group's member opens in the group's tab (USER DECISIONS 6).
        if (!summary.group_id().empty() && summary.depth() == 0) {
            if (const std::string tab = deps_.app.OpenGroup(summary.group_id(), session_id);
                !tab.empty()) {
                deps_.app.SetFocusedTab(tab);
                return;
            }
        }
        // A run under a unit's top: the top's tab, when the top is live.
        if (summary.depth() > 0 && !summary.root_session_id().empty()) {
            std::string tab = deps_.app.TabOfSession(summary.root_session_id());
            if (!tab.empty() && deps_.app.SelectMember(tab, session_id)) {
                deps_.app.SetFocusedTab(tab);
                return;
            }
            if (tab.empty()) {
                // The top's unit when the top is live, the run shown in it;
                // else the run's own (AttachSessionGroup's rule).
                tab = deps_.app.AttachSessionGroup(session_id, summary.root_session_id());
                if (!tab.empty()) {
                    deps_.app.SetFocusedTab(tab);
                    return;
                }
            }
        }
    }
    // A PAST session (or one its unit cannot take) opens rooted at itself.
    // AttachOrResume never returns "".
    deps_.app.SetFocusedTab(AttachOrResume(session_id, is_live));
}

// HostActions::SelectMember, from the "subagents" view: a run of the focused
// session, shown in the focused tab -- attached when live, its transcript when
// stored (a child session is a session like any other once its task is done).
void PickerController::SelectMember(const std::string& session_id) {
    const std::string tab = deps_.app.FocusedTabId();
    if (!tab.empty() && deps_.app.SelectMember(tab, session_id)) return;
    // The member index does not know it (a stored run of an earlier run of
    // the TUI): the store says where it sits.
    deps_.app.RunOnRpcQueue([this, tab, session_id] {
        const std::uint64_t stamp = deps_.app.ListingStamp();
        const auto row = deps_.client.GetSession(session_id);
        if (row.status.ok()) {
            deps_.app.NoteListed(row.summary, stamp);
            if (!tab.empty() && deps_.app.SelectMember(tab, session_id)) return;
        }
        OpenSessionNow(session_id, row.status.ok() && row.summary.is_live());
    });
}

void PickerController::PopOut(const std::string& session_id) {
    const std::string tab = deps_.app.FocusedTabId();
    if (tab.empty()) return;
    const auto pop = [this, tab, session_id] {
        const std::string popped = deps_.app.PopOut(tab, session_id);
        if (!popped.empty()) deps_.app.SetFocusedTab(popped);
        return !popped.empty();
    };
    if (pop()) return;
    deps_.app.RunOnRpcQueue([this, tab, session_id, pop] {
        const std::uint64_t stamp = deps_.app.ListingStamp();
        const auto row = deps_.client.GetSession(session_id);
        if (row.status.ok()) deps_.app.NoteListed(row.summary, stamp);
        if (!pop()) {
            deps_.app.TabNotice(tab, "nothing to pop out: that is this tab's own session, or "
                                     "not one of its runs");
        }
    });
}

void PickerController::StopMember(const std::string& session_id, bool terminate) {
    const std::string tab = deps_.app.FocusedTabId();
    if (tab.empty()) return;
    if (deps_.app.StopMember(tab, session_id, terminate)) return;
    deps_.app.RunOnRpcQueue([this, tab, session_id, terminate] {
        const std::uint64_t stamp = deps_.app.ListingStamp();
        const auto row = deps_.client.GetSession(session_id);
        if (row.status.ok()) deps_.app.NoteListed(row.summary, stamp);
        if (!deps_.app.StopMember(tab, session_id, terminate)) {
            deps_.app.TabNotice(tab, std::string("cannot ") + (terminate ? "end" : "stop") +
                                         " that run: it is not one of this tab's runs");
        }
    });
}

void PickerController::QueueApply(std::function<void()> apply) {
    {
        std::lock_guard<std::mutex> lock(async_mtx_);
        pending_apply_.push_back(std::move(apply));
    }
    // Same counter every ordinary AppState mutation bumps -- wakes the 20 Hz
    // pump so a frame lands with Poll() able to drain this.
    deps_.app.NotifyExternalUpdate();
}

void PickerController::Poll() {
    std::vector<std::function<void()>> ready;
    {
        std::lock_guard<std::mutex> lock(async_mtx_);
        if (pending_apply_.empty()) return;
        ready.swap(pending_apply_);
    }
    for (auto& apply : ready) apply();   // loop thread only, from here on
}

// The desired-state choices -- the view registered as "agents" / "models"
// (a plugin's) calls these through HostActions. The DESIRED-STATE path,
// identical on every tab: the choice sets the tab's desired preset or model,
// which rides CreateSessionRequest on a sessionless tab (the first message
// creates the session on it) and converges at the next turn start on a
// sessioned one. No command is sent, and no session is minted just to
// switch. focused_or_new_tab, not FocusedTabId: on the empty startup app
// (zero tabs -- how a bare /agent gets here) there is nothing focused, and
// the choice must land on the tab the user's first message will create.
//
// A choice the first message waits on is that tab's, wherever focus went
// while the listings ran: staged on the focused tab, the waiting tab never
// had its pick, and ContinuePendingSelection reopened the picker for it.
std::string PickerController::ChoiceTab() {
    if (!waiting_.empty() && !waiting_.front().awaiting.empty()) return waiting_.front().tab;
    return deps_.focused_or_new_tab();
}

void PickerController::ChooseAgent(const std::string& name) {
    if (const std::string tab = ChoiceTab(); !tab.empty()) {
        deps_.app.StageAgentPreset(tab, name);
        deps_.app.TabNotice(tab, "agent '" + name + "' will be used on your next message");
    }
    ContinuePendingSelection(/*chosen=*/true);
}

void PickerController::ChooseModel(const std::string& ref) {
    if (const std::string tab = ChoiceTab(); !tab.empty()) {
        deps_.app.StageModel(tab, ref);
        deps_.app.TabNotice(tab, "model '" + ref + "' will be used on your next message");
    }
    ContinuePendingSelection(/*chosen=*/true);
}

// Back to the default model (settings.json default_model, or the only
// model): clears the tab's own choice. `default_ref` is what the server
// named the default, for the status bar until the session confirms it.
void PickerController::ChooseDefaultModel(const std::string& default_ref) {
    if (const std::string tab = ChoiceTab(); !tab.empty()) {
        deps_.app.StageModel(tab, default_ref, /*is_default=*/true);
        deps_.app.TabNotice(tab, "the default model will be used on your next message");
    }
    ContinuePendingSelection(/*chosen=*/true);
}

// Back to the default agent (settings.json default_agent_preset, or the only
// preset): the tab follows the default, and is remembered as following it.
// `default_name` is what the server named the default: the preset a
// sessioned tab switches to at its next turn, and the status bar's until the
// session confirms it.
void PickerController::ChooseDefaultAgent(const std::string& default_name) {
    if (const std::string tab = ChoiceTab(); !tab.empty()) {
        deps_.app.StageAgentPreset(tab, default_name, /*is_default=*/true);
        if (default_name.empty() && deps_.app.SelectionFor(tab).sessioned) {
            // No name to converge to: the server switches it, as for
            // /agent default typed there.
            deps_.app.SubmitCommand(tab, "/agent default");
        } else {
            deps_.app.TabNotice(tab, "the default agent will be used on your next message");
        }
    }
    ContinuePendingSelection(/*chosen=*/true);
}

// NOT desired state: the subagent model is a session's own setting, so it
// is the /subagent-model command (whose result surfaces as the tab notice).
void PickerController::SetSubagentModel(const std::string& ref) {
    if (const std::string tab = deps_.focused_or_new_tab(); !tab.empty()) {
        deps_.app.SubmitCommand(tab, "/subagent-model " + ref);
    }
}

void PickerController::OpenAgentPicker() { deps_.open_role_view("agents"); }

void PickerController::OpenModelPicker() { deps_.open_role_view("models"); }

void PickerController::WatchPendingView(const std::string& shown_modal) {
    if (!waiting_.empty() && !waiting_.front().awaiting.empty()) {
        if (shown_modal == waiting_.front().awaiting) return;
        // The awaited view went away -- Escape (the host's), or another
        // modal replaced it -- with no choice having moved the selection
        // on: the message is not sent.
        ContinuePendingSelection(/*chosen=*/false);
    }
    // The next waiting message is asked once no plugin modal is up: by now
    // the answered view's own close has been applied, and another modal the
    // user opened is not taken over (ServeWaiting).
    ServeWaiting();
}

void PickerController::EnsureSelectionThen(const std::string& tab, std::function<void()> send,
                                           std::function<void()> cancel) {
    const auto selection = deps_.app.SelectionFor(tab);
    const bool has_agent = !selection.agent.empty();
    const bool has_model = !selection.model.empty() && !selection.model_default;
    // Behind an older message for the tab whose listings are still out, the
    // newer one takes the same FIFO path, so the older goes first.
    const bool behind = Asking(tab);
    // The tab is gone (closed while this was on its way): cancelled, as the
    // messages queued for it are -- not sent into nothing.
    if (!selection.exists) {
        SettlePendingFor(tab, /*tab_exists=*/false);
        if (cancel) cancel();
        return;
    }
    if (!behind && (selection.sessioned || (has_agent && has_model))) {
        SettlePendingFor(tab, /*tab_exists=*/true);
        send();
        return;
    }
    // Whether the server has a default is its answer (settings, or the only
    // option), asked fresh: discovery may have filled the model list since.
    const std::string root = selection.project_root;
    const std::uint64_t id = ++next_check_;
    checks_.emplace(id, Check{tab, std::move(send), std::move(cancel)});
    deps_.app.NoteSelectionCheck(tab, /*begun=*/true);
    deps_.app.RunOnRpcQueue(
        [this, id, root, has_agent, has_model] {
            std::optional<v1::ListAgentPresetsResponse> agents;
            std::optional<v1::ListModelsResponse> models;
            if (!has_agent) {
                auto result = deps_.client.ListAgentPresets(root);
                if (result.status.ok()) agents = std::move(result.response);
            }
            if (!has_model) {
                auto result = deps_.client.ListModels({});
                if (result.status.ok()) models = std::move(result.response);
            }
            QueueApply([this, id, agents = std::move(agents), models = std::move(models)] {
                // Settled already: its tab's close, or quit, was answered.
                auto node = checks_.extract(id);
                if (node.empty()) return;
                const std::string tab = node.mapped().tab;
                auto send = std::move(node.mapped().send);
                auto cancel = std::move(node.mapped().cancel);
                // The tab as it is now, not as it was asked about: closed
                // meanwhile, nothing is sent; given a session or a choice
                // meanwhile, nothing is asked -- a picker opened for it then
                // reopened for a tab that no longer needed one.
                const auto now = deps_.app.SelectionFor(tab);
                if (!now.exists) {
                    SettlePendingFor(tab, /*tab_exists=*/false);
                    deps_.app.NoteSelectionCheck(tab, /*begun=*/false);
                    if (cancel) cancel();
                    return;
                }
                const bool chose_agent = !now.agent.empty();
                const bool chose_model = !now.model.empty() && !now.model_default;
                if (now.sessioned || (chose_agent && chose_model)) {
                    SettlePendingFor(tab, /*tab_exists=*/true);
                    deps_.app.NoteSelectionCheck(tab, /*begun=*/false);
                    send();
                    return;
                }
                PendingSelection pending{tab, std::move(send), std::move(cancel)};
                // Ask only when there is a choice and no default. A failed
                // listing, or nothing to choose from, is left to the create's
                // own error, which names the fix.
                pending.need_agent = !chose_agent && agents &&
                                     agents->default_agent_preset().empty() &&
                                     agents->presets_size() > 0;
                pending.need_model = !chose_model && models && models->default_model().empty() &&
                                     models->models_size() > 0;
                if (!pending.need_agent && !pending.need_model) {
                    SettlePendingFor(tab, /*tab_exists=*/true);
                    deps_.app.NoteSelectionCheck(tab, /*begun=*/false);
                    pending.send();
                    return;
                }
                // Behind any other tab's wait (its view is open, or about
                // to be): asked when that one is answered. Still queued
                // work for its tab until it goes. Asked now when it is the
                // only one and no modal is up; else the pump's
                // WatchPendingView asks it once the modal is gone.
                waiting_.push_back(std::move(pending));
                if (waiting_.size() == 1) ServeWaiting();
            });
        },
        /*must_run=*/true, AppState::RpcLane::kBulk);
}

bool PickerController::Asking(const std::string& tab) const {
    return std::any_of(checks_.begin(), checks_.end(),
                       [&tab](const auto& entry) { return entry.second.tab == tab; });
}

void PickerController::SettleChecksAtClose(const std::vector<std::string>& tabs, bool send) {
    const std::set<std::string> closing(tabs.begin(), tabs.end());
    // Taken out first: a send runs the caller's code, which must find the
    // waits and checks it settles gone. A message there whose listings
    // answered and that waits on a choice is older than any check still out
    // for its tab: it goes (or is dropped) first. Dropped without its
    // cancel: its text has no tab to go back to.
    bool view_left = false;
    auto waits = TakeWaits(
        [&closing](const std::string& tab) { return closing.count(tab) != 0; }, view_left);
    std::vector<Check> settled;
    for (auto it = checks_.begin(); it != checks_.end();) {
        if (closing.count(it->second.tab) == 0) {
            ++it;
            continue;
        }
        settled.push_back(std::move(it->second));
        it = checks_.erase(it);
    }
    for (auto& wait : waits) {
        deps_.app.NoteSelectionCheck(wait.tab, /*begun=*/false);
        if (send) wait.send();
    }
    for (auto& check : settled) {
        deps_.app.NoteSelectionCheck(check.tab, /*begun=*/false);
        if (send) check.send();
    }
    if (view_left) ServeWaiting(/*over_own_view=*/true);
}

// A newer message for the tab older ones still wait on goes ahead with no
// choice asked: the choice in effect now (a session, a pick, a server
// default) serves the older ones too, so they are sent first and keep their
// order. Left armed, one went out whenever its view next closed -- after the
// newer one -- or was cancelled with its text put back over the newer one's
// draft. A tab that is gone cancels them. Another tab's waits are its own.
void PickerController::SettlePendingFor(const std::string& tab, bool tab_exists) {
    bool view_left = false;
    auto mine =
        TakeWaits([&tab](const std::string& wait_tab) { return wait_tab == tab; }, view_left);
    for (auto& wait : mine) {
        deps_.app.NoteSelectionCheck(wait.tab, /*begun=*/false);
        if (!tab_exists) {
            if (wait.cancel) wait.cancel();
        } else {
            wait.send();
        }
    }
    if (view_left) ServeWaiting(/*over_own_view=*/true);
}

void PickerController::ContinuePendingSelection(bool chosen) {
    // Only the wait an open view serves moves on a choice or a close.
    if (waiting_.empty() || waiting_.front().awaiting.empty()) return;
    waiting_.front().awaiting.clear();
    if (!chosen) {
        PendingSelection done = std::move(waiting_.front());
        waiting_.pop_front();
        deps_.app.NoteSelectionCheck(done.tab, /*begun=*/false);
        if (done.cancel) done.cancel();
        return;
    }
    StepFront();
}

std::vector<PickerController::PendingSelection> PickerController::TakeWaits(
    const std::function<bool(const std::string&)>& match, bool& view_left) {
    const bool asked = !waiting_.empty() && !waiting_.front().awaiting.empty();
    std::vector<PendingSelection> taken;
    for (auto it = waiting_.begin(); it != waiting_.end();) {
        if (!match(it->tab)) {
            ++it;
            continue;
        }
        taken.push_back(std::move(*it));
        it = waiting_.erase(it);
    }
    // The asked one went with them, its view still up: the caller, once it
    // has settled them, has the next wait's view take its place, so that
    // one is neither stalled behind a view no one waits on nor given a
    // choice made in it.
    view_left = asked && !taken.empty() && !taken.front().awaiting.empty();
    return taken;
}

void PickerController::ServeWaiting(bool over_own_view) {
    if (waiting_.empty() || !waiting_.front().awaiting.empty()) return;
    if (!over_own_view && deps_.modal_up && deps_.modal_up()) return;
    while (!waiting_.empty() && waiting_.front().awaiting.empty()) StepFront();
}

void PickerController::StepFront() {
    const PendingSelection& pending = waiting_.front();
    const std::string tab = pending.tab;
    const auto selection = deps_.app.SelectionFor(tab);
    std::string role;
    // A pick of "the default" is a choice: the view offered it, so the
    // server named one.
    if (selection.exists && !selection.sessioned) {
        if (pending.need_agent && selection.agent.empty() && !selection.agent_default) {
            role = "agents";
        } else if (pending.need_model && selection.model.empty() && !selection.model_default) {
            role = "models";
        }
    }
    if (!role.empty()) {
        // FIFO across tabs, and the view opens on the tab it asks for: one
        // screen shows one tab, and the notice, the message's draft and the
        // view's "(current)" mark are that tab's -- a view over another tab
        // read as a choice for that one.
        deps_.app.SetFocusedTab(tab);
        deps_.app.TabNotice(tab, role == "agents"
                                     ? "choose an agent for this project (remembered for next "
                                       "time) -- your message is sent once you have"
                                     : "choose a model for this project (remembered for next "
                                       "time) -- your message is sent once you have");
        // Nothing to choose with (open_role_view said so in a notice): the
        // message cannot proceed, and is cancelled below.
        if (deps_.open_role_view(role)) {
            waiting_.front().awaiting = role;
            return;
        }
    }
    PendingSelection done = std::move(waiting_.front());
    waiting_.pop_front();
    deps_.app.NoteSelectionCheck(done.tab, /*begun=*/false);
    // A closed tab, or a view that could not open, cancels; a choice in
    // effect (or a session) sends.
    if (!selection.exists || !role.empty()) {
        if (done.cancel) done.cancel();
        return;
    }
    done.send();
}

}  // namespace minimal::client
