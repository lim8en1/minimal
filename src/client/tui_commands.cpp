// THE CLIENT-SIDE /-COMMANDS (command_router.hpp): one table, listing and
// behavior together. A command with a summary is the client's own and is
// offered in /-autocomplete; one without is a server command whose `run`
// intercepts particular forms and returns false for the rest.
//
// /rewind, /back and /redo are client-native ClientEvents, not server Commands
// (the client resolves "N user turns back" to a seq itself; /back leaves the
// position to the server); /new, /detach-session
// and /theme are client operations the server has no part in; /pause and
// /resume send SetPausedEvent directly (a /-command would queue for the worker
// and land only at a turn boundary -- the delay pause exists to avoid). Bare
// /help, /keymap, /agent, /model, /subagent-model and (sessionless) /sessions
// open client-owned overlays with no round trip.

#include <string>

#include "client_entry.hpp"
#include "minimal/common/logger.hpp"
#include "minimal/common/model_ref.hpp"
#include "tui_app.hpp"

namespace minimal::client::app {

void TuiApp::RegisterClientCommands() {
    CommandRouter& router = command_router_;

    for (const bool pause : {true, false}) {
        router.Add({pause ? "pause" : "resume",
                    pause ? "pause the agent (stops after its current tool call)"
                          : "resume a paused session (continues from its last tool result)",
                    /*runs_beside_turn=*/true, true, [this, pause](const CommandInvocationText&) {
            // RequestPaused reads the focused TAB's snapshot and targets its
            // session; the confirming metadata event refreshes the status
            // bar. An explicit /resume with nothing queued kicks the seedless
            // continuation server-side (Session::SetPaused).
            const auto toggled = app_->RequestPaused(pause);
            if (toggled == AppState::PauseToggle::NoSession) {
                FocusedNotice(std::string(pause ? "/pause" : "/resume") +
                              " needs a session; send a message to start one first");
            } else if (toggled == AppState::PauseToggle::AlreadyPaused ||
                       toggled == AppState::PauseToggle::AlreadyRunning) {
                FocusedNotice(pause ? "already paused" : "not paused");
            } else if (toggled == AppState::PauseToggle::SentPauseIdle) {
                FocusedNotice("paused");
            } else {
                FocusedNotice(pause ? "pausing -- the agent stops after its current tool call"
                                    : "resumed");
            }
            return true;
        }});
    }
    router.Add({"redo", "restore the most recently rewound turn", false, true,
                [this](const CommandInvocationText&) {
        const std::string sid = app_->FocusedSessionId();
        // Refused VISIBLY on a sessionless tab: SendRewind with no session
        // silently did nothing.
        if (sid.empty()) {
            FocusedNotice("/redo needs a session; send a message to start one first");
        } else {
            app_->SendRewind(sid, std::nullopt, /*redo=*/true);
        }
        return true;
    }});
    // One model step rather than a whole user turn: drops a bad reply or tool
    // call (and its results) while keeping the prompt that led to it.
    router.Add({"back", "undo the model's last step (its reply and tool results)", false, true,
                [this](const CommandInvocationText&) {
        const std::string sid = app_->FocusedSessionId();
        if (sid.empty()) {
            FocusedNotice("/back needs a session; send a message to start one first");
        } else {
            app_->SendStepBack(sid);
        }
        return true;
    }});
    router.Add({"rewind", "undo the most recent user turn (or N of them)", false, true,
                [this](const CommandInvocationText& parsed) {
        const std::string sid = app_->FocusedSessionId();
        if (sid.empty()) {
            FocusedNotice("/rewind needs a session; send a message to start one first");
            return true;
        }
        int n = 1;   // default: undo the most recent user turn
        if (!parsed.positional.empty()) {
            // Reject a partially-numeric arg ("2x" -- stoi stops at the first
            // non-digit), a non-positive one and a second word, rather than
            // acting on a depth the user never typed. The word, not `raw`:
            // raw keeps trailing blanks, and "/rewind 2 " was refused.
            const std::string& arg = parsed.positional.front();
            bool valid = parsed.positional.size() == 1;
            try {
                std::size_t consumed = 0;
                n = std::stoi(arg, &consumed);
                valid = valid && consumed == arg.size() && n > 0;
            } catch (const std::exception&) {
                valid = false;   // "/rewind all", overflow, no digits at all
            }
            if (!valid) {
                FocusedNotice("/rewind needs a positive number of turns, e.g. /rewind 2");
                return true;
            }
        }
        // nullopt covers both "fewer than n user turns in the loaded window"
        // and FindRewindTargetSeq's refusal on a trimmed window (its front is
        // no longer the true newest message) or one with a stitching gap.
        if (const auto seq = app_->FindRewindTargetSeq(sid, n)) {
            app_->SendRewind(sid, *seq, /*redo=*/false);
        } else {
            FocusedNotice("/rewind: could not find that many turns in the loaded history (or "
                          "it is incomplete: scroll to the newest and try again)");
        }
        return true;
    }});
    // A fork of the focused session AS IT STANDS, opened as its own tab; the
    // raw argument, when given, is the fork's first user message.
    router.Add({"fork", "fork this session here, optionally with a new instruction", false, true,
                [this](const CommandInvocationText& parsed) {
        const std::string sid = app_->FocusedSessionId();
        if (sid.empty()) {
            FocusedNotice("/fork needs a session; send a message to start one first");
            return true;
        }
        app_->ForkSession(app_->FocusedTabId(), sid, parsed.raw);
        return true;
    }});
    // Always a NEW sessionless tab -- a sibling workspace, not a reuse of the
    // focused one. Nothing is created server-side until its first message.
    router.Add({"new", "start a new session", /*runs_beside_turn=*/true, false, [this](const CommandInvocationText&) {
        app_->SetFocusedTab(app_->OpenTab(NewTabOptions()));
        return true;
    }});
    // A TAB operation: end the unit's streams with EndSession{DETACH} and
    // erase the tab. The sessions keep running server-side and /sessions
    // reattaches them. No confirmation: nothing is destroyed.
    // Not session-gated: on a sessionless tab it closes the tab (below).
    router.Add({"detach-session", "detach this tab and its runs; work keeps running, /sessions reattaches",
                /*runs_beside_turn=*/true, false, [this](const CommandInvocationText&) {
        const std::string focused_tab = app_->FocusedTabId();
        if (focused_tab.empty()) {
            FocusedNotice("/detach-session: no tab to detach");
            return true;
        }
        if (app_->FocusedSessionId().empty()) {
            CloseTab(focused_tab);   // nothing to detach; closing is the whole job
            return true;
        }
        app_->EndTabSessions({focused_tab}, EndSessionMode::kDetach);
        CloseTab(focused_tab);
        FocusedNotice("detached -- /sessions reattaches a live session");
        return true;
    }});
    // THE DESIRED-STATE COMMANDS, identical on every tab: bare opens the
    // client-owned picker; named sets the tab's desired state (riding
    // CreateSessionRequest on a sessionless tab, converging at the next turn
    // on a sessioned one) -- never a direct switch, so the status bar shows
    // the fresh value at once, pending until the metadata event confirms.
    for (const bool is_agent : {true, false}) {
        router.Add({is_agent ? "agent" : "model", "", false, false,
                    [this, is_agent](const CommandInvocationText& parsed) {
            if (parsed.positional.empty()) {
                ClearFocusedNotice();
                if (is_agent) {
                    picker_controller_->OpenAgentPicker();
                } else {
                    picker_controller_->OpenModelPicker();
                }
                return true;
            }
            // Said, not dropped: `/model local/a local/b` staged the first
            // and read as if the line had been taken whole. Before any tab
            // is made: a refused line opens none.
            if (parsed.positional.size() > 1) {
                FocusedNotice(std::string(is_agent ? "/agent" : "/model") +
                              " takes one name (or none, for the picker)");
                return true;
            }
            const std::string& value = parsed.positional.front();
            // Shape-checked here (the parser the headless --model flag
            // uses), before a tab is made, so a typo stages nothing and opens
            // none; whether it RESOLVES is still the server's call.
            if (!is_agent && value != "default" && !common::SplitModelRef(value)) {
                FocusedNotice("'" + value +
                              "' must be <provider>/<model> (e.g. local/qwen4) or 'default' (or "
                              "run /model with no arguments)");
                return true;
            }
            const std::string tab = FocusedOrNewTab();
            if (tab.empty()) return true;
            if (is_agent && value == "default") {
                // Back to settings.json default_agent_preset, remembered as
                // such: a sessionless tab is created on the server's default
                // as it is then; a live session is switched by the server
                // (the default's name is its to know). Either way an earlier
                // staged choice is dropped, so the next turn does not
                // converge back to it.
                app_->StageAgentPreset(tab, "", /*is_default=*/true);
                if (!app_->FocusedSessionId().empty()) return false;
                app_->TabNotice(tab, "the default agent will be used on your next message");
                return true;
            } else if (is_agent) {
                app_->StageAgentPreset(tab, value);
            } else if (value == "default") {
                // Back to settings.json default_model. A live session is
                // switched by the server (the ref is its to know); a
                // sessionless tab is created without a model choice.
                // Either way any earlier staged choice is dropped, so the
                // next turn does not converge back to it.
                app_->StageModel(tab, "", /*is_default=*/true);
                if (!app_->FocusedSessionId().empty()) return false;
                app_->TabNotice(tab, "the default model will be used on your next message");
                return true;
            } else {
                app_->StageModel(tab, value);
            }
            app_->TabNotice(tab, std::string(is_agent ? "agent '" : "model '") + value +
                                     "' will be used on your next message");
            return true;
        }});
    }
    // NOT a desired-state command: its subject is a session's own setting.
    // Only the bare form on a sessioned tab is the client's (the picker);
    // everything else goes to the server, which validates the ref and
    // answers the sessionless refusal.
    router.Add({"subagent-model", "", false, true, [this](const CommandInvocationText& parsed) {
        if (!parsed.positional.empty() || app_->FocusedSessionId().empty()) return false;
        ClearFocusedNotice();
        OpenRoleView("subagent-models");
        return true;
    }});
    // Bare /sessions on a SESSIONLESS tab opens the picker outright: the
    // server's answer was only ever a view_hint pointing at it, and the round
    // trip minted a junk session. On a sessioned tab it goes to the server
    // like any other command.
    router.Add({"sessions", "", true, false, [this](const CommandInvocationText& parsed) {
        if (!parsed.positional.empty() || !app_->FocusedSessionId().empty()) return false;
        OpenRoleView("sessions");
        return true;
    }});
    // Plugin-contributed client commands (ClientCommandRegistry), after the
    // client's own: a name the table already holds stays the client's. A
    // plugin command needing a session is refused visibly on a sessionless
    // tab, the same rule the server's catalog gets in SubmitCommand.
    for (const auto& plugin_command : env_.registries.client_commands.All()) {
        const std::string name(plugin_command->name());
        if (router.Has(name)) {
            common::DefaultLogger().warn(
                "client plugin command '/{}' is ignored: the client already has a command by "
                "that name",
                name);
            continue;
        }
        const bool needs_session = plugin_command->requires_session();
        // An unlisted command intercepts a server command's forms: no
        // summary, so the catalog keeps the server's entry for the name.
        const std::string summary =
            plugin_command->listed() ? std::string(plugin_command->summary()) : std::string();
        router.Add({name, summary, plugin_command->runs_beside_turn(), needs_session,
                    [this, command = plugin_command.get(), name,
                     needs_session](const CommandInvocationText& parsed) {
            if (needs_session && app_->FocusedSessionId().empty()) {
                FocusedNotice("/" + name + " needs a session; send a message to start one first");
                return true;
            }
            try {
                return command->Run(parsed.positional, parsed.raw);
            } catch (const std::exception& error) {
                FocusedNotice("/" + name + " failed: " + error.what());
            } catch (...) {
                FocusedNotice("/" + name + " failed");
            }
            return true;
        }});
    }
}

}  // namespace minimal::client::app
