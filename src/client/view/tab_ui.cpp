#include "minimal/client/keybinding_dispatch.hpp"
#include "minimal/client/view/chat_frame.hpp"
#include "minimal/client/view/modal_host.hpp"
#include "minimal/client/view/tab_ui.hpp"

#include <algorithm>
#include <exception>
#include <functional>
#include <memory>
#include <string_view>

#include <nlohmann/json.hpp>

#include "minimal/common/logger.hpp"
#include "minimal/v1/session_service.pb.h"

namespace minimal::client {

TabMaintenance::TabMaintenance(Dependencies deps) : deps_(std::move(deps)) {}

// Per-frame maintenance for the focused tab: feed streaming deltas to the
// debounced view, and trigger the post-turn scrollback refresh. A turn in
// flight is NOT fetched around -- the streaming block is the live content
// until the turn ends and the refresh swaps it for the persisted rows.
//
// T2: the refresh itself is async (AppState::RequestScrollback enqueues it
// and returns immediately), so this function cannot re-fetch and observe
// the result within the same call -- it returns the snapshot UNCHANGED, and
// the worker's completion (BumpUiVersion) wakes the pump for a frame that
// will see the applied page in a freshly-taken snapshot.
void TabMaintenance::EnsureChatPane(const std::string& view_id, TabUi& ui) {
    if (ui.chat || !deps_.make_chat_pane) return;
    ui.chat = deps_.make_chat_pane(view_id);
}

SessionState::Snapshot TabMaintenance::Maintain(const std::string& view_id,
                                                SessionState::Snapshot snap) {
    // A sessionless tab (no session yet) has nothing streamed or persisted:
    // no ChatView, no streaming bookkeeping, no refresh. Its SessionState
    // gains an id the moment ConnectSlot resolves, and the next pass runs.
    if (snap.session_id.empty()) return snap;
    TabUi& ui = deps_.tab_ui[view_id];

    // The chat pane: built once per shown session, lazily -- here rather
    // than in Render(), so Render() only reads ui.chat for every view this
    // method has processed (it keeps a fallback for the one race where it
    // hasn't).
    EnsureChatPane(view_id, ui);

    // Resolve any outstanding refresh and act on the version mismatch --
    // the whole decision (submit / latch / mark-current, success vs
    // failure, streaming vs turn boundary) is AdvanceScrollbackRefresh,
    // unit-tested in chat_model_test.cpp. This call either submits the
    // newest-slice fetch or leaves the bookkeeping current; the fetch
    // itself is async and its application wakes the pump for a later
    // frame.
    if (AdvanceScrollbackRefresh(ui.refresh, snap) == ScrollbackRefreshAction::kSubmit) {
        deps_.app.RequestScrollback(snap.session_id, /*newest=*/true);
    }
    // A mismatch the backoff is holding: remember when it may retry, so the
    // pump wakes a frame for it (RefreshRetryDue) and Run() lets that frame
    // through its UiVersion gate.
    const bool held = !ui.refresh.refresh_pending &&
                      ui.refresh.fetched_generation != snap.fetch_generation;
    refresh_retry_at_.store(
        held ? ui.refresh.next_retry_earliest.time_since_epoch().count() : 0,
        std::memory_order_release);
    return snap;
}

// VIEW-display notice side-effects (open the picker, show a plugin modal)
// fire ONCE per notice here, keyed on the notice's sequence number -- never
// from Render(). Routing this inside the renderer let the notice (never
// cleared -- status text persists until the next result replaces it)
// re-run open_picker's ListSessions RPC and re-stage the modal at frame
// rate, making it unclosable. Status/Silent notices keep rendering in the
// frame; only their SIDE-EFFECTS are guarded here.
void TabMaintenance::HandleNotice(const SessionState::Snapshot& snap) {
    if (focused_view_.empty()) return;
    if (!snap.latest_notice.has_value()) return;
    TabUi& ui = deps_.tab_ui[focused_view_];
    if (ui.handled_notice_seq == snap.notice_seq) return;   // already handled
    ui.handled_notice_seq = snap.notice_seq;

    const auto& notice = *snap.latest_notice;
    if (notice.display != v1::COMMAND_DISPLAY_VIEW || notice.view_hint.empty()) {
        return;
    }
    if (auto* view = deps_.view_registry.Find(notice.view_hint)) {
        // The keybinding's own opener (keybinding_dispatch.hpp): the same
        // staged component instance, the same focus rule -- and a modal
        // retires any other modal's `visible`, not only a panel's focus.
        for (auto& entry : deps_.plugin_views) {
            if (entry.view != view) continue;
            ShowPluginView(deps_.plugin_views, entry, *deps_.plugin_modal_child,
                           deps_.show_plugin_modal);
            break;
        }
    }
    // A hint naming no view falls through: the unknown-view-id rule, like
    // the unknown segment id's.
}

nlohmann::json PermissionPayload(const PendingPermission& request) {
    nlohmann::json grants = nlohmann::json::array();
    for (const auto& grant : request.grants) {
        grants.push_back({{"key", grant.key()}, {"label", grant.label()}});
    }
    return {{"tool_name", request.tool_name},
            {"plugin", request.plugin},
            {"summary", request.summary},
            {"complete", request.complete},
            {"reason", request.reason},
            {"preview", request.preview},
            {"grants", std::move(grants)}};
}

nlohmann::json ConfirmationPayload(const std::string& kind, const std::string& title,
                                   const std::string& detail,
                                   const std::vector<std::string>& options,
                                   const std::string& safe_option) {
    // Only an offered option can be the safe one (the kind's contract).
    const bool offered = std::find(options.begin(), options.end(), safe_option) != options.end();
    return {{"kind", kind},
            {"title", title},
            {"detail", detail},
            {"options", options},
            {"safe_option", offered ? safe_option : std::string()}};
}

namespace {

// A string member of a reply's answer, or "" when it is absent or not a
// string. The reply is a renderer's, and a mistyped field must read as "no
// well-formed choice" -- deny -- not throw out of the reply callback, which
// left the request unanswered and the server worker parked on it.
std::string AnswerString(const nlohmann::json& answer, const char* key) {
    const auto it = answer.find(key);
    return it != answer.end() && it->is_string() ? it->get<std::string>() : std::string();
}

}  // namespace

bool AnswerPermissionFromReply(AppState& app, const std::string& session_id,
                               const PendingPermission& request, const plugins::PromptReply& reply) {
    bool allow = false;
    bool stop = false;
    std::vector<std::string> granted;
    std::string message;
    if (reply.outcome == v1::PROMPT_OUTCOME_ANSWERED && reply.answer.is_object()) {
        const std::string decision = AnswerString(reply.answer, "decision");
        if (decision == "allow") {
            allow = true;
            // Only what this request OFFERED: an answer can never mint a
            // grant for a key no prompt displayed (the server filters too).
            const auto keys = reply.answer.find("granted_keys");
            if (keys != reply.answer.end() && keys->is_array()) {
                for (const auto& key : *keys) {
                    if (!key.is_string()) continue;
                    for (const auto& offer : request.grants) {
                        if (offer.key() == key.get<std::string>()) granted.push_back(offer.key());
                    }
                }
            }
        } else if (decision == "deny_with_message") {
            message = AnswerString(reply.answer, "message");  // empty: a plain deny
        } else if (decision == "deny_and_stop") {
            stop = true;
        }
        // "deny", and anything else: deny.
    }
    return app.AnswerPermission(session_id, request.request_id,
                                allow ? v1::PERMISSION_DECISION_ALLOW : v1::PERMISSION_DECISION_DENY,
                                std::move(granted), std::move(message), stop);
}

std::string ConfirmationChoice(const std::vector<std::string>& options,
                               const plugins::PromptReply& reply) {
    // One of the offered options, or "" -- the server's own "do not proceed".
    if (reply.outcome != v1::PROMPT_OUTCOME_ANSWERED || !reply.answer.is_object()) return {};
    const std::string chosen = AnswerString(reply.answer, "chosen");
    for (const auto& option : options) {
        if (option == chosen) return chosen;
    }
    return {};
}

std::function<void(plugins::PromptReply)> SendOnce(
    std::function<bool(const plugins::PromptReply&)> send) {
    return [send = std::move(send), sent = std::make_shared<bool>(false)](
               plugins::PromptReply reply) {
        if (*sent) return;
        *sent = send(reply);
    };
}

ftxui::Component MakeConsentModal(const plugins::PromptRendererRegistry& registry,
                                  std::string_view kind, const nlohmann::json& payload,
                                  const std::string& asker, const Theme& theme,
                                  std::function<void(plugins::PromptReply)> reply) {
    const auto* renderer = registry.Find(kind);
    if (renderer == nullptr) {
        common::DefaultLogger().error("no prompt renderer for core's '{}' kind: answering no", kind);
        return nullptr;
    }
    try {
        return renderer->Make(plugins::PromptView{.kind = kind, .payload = payload, .asker = asker},
                              theme, std::move(reply));
    } catch (const std::exception& error) {
        common::DefaultLogger().error("prompt renderer for '{}' threw: {} -- answering no", kind,
                                      error.what());
    } catch (...) {
        common::DefaultLogger().error("prompt renderer for '{}' threw -- answering no", kind);
    }
    return nullptr;
}

// The permission modal for the focused tab: rebuilt when the outstanding
// request changes, shown while it is unanswered. Moved here from
// FrameRenderer::Render() (Part 3.2): deciding "is this a NEW request" and
// rebuilding a modal component are event-path decisions, and Render() must
// stay a pure read -- see frame_renderer.hpp's file comment for the
// property this restores. Both blocks below are verbatim what Render() used
// to do, just relocated.
void TabMaintenance::MaintainModals(const SessionState::Snapshot& snap) {
    TabUi& ui = deps_.tab_ui[focused_view_];

    // Core's two questions, drawn by whichever plugin renders the
    // "permission" / "confirmation" prompt kinds (both required at startup).
    // Core builds the payload, keeps the layer topmost, checks the answer and
    // fails closed: no modal, a throw (from Make, or later from the modal's
    // render or event handling: MakeFailClosedModal), or anything but a
    // well-formed choice answers deny / "do not proceed" at once -- the
    // server worker is parked on the request and nothing else would answer
    // it.
    //
    // Each modal is keyed on its request id ALONE, never on the component:
    // a renderer that throws builds none, and with the answer's send failing
    // too (the request stays pending) a null-component key re-built, re-threw
    // and re-answered on every pass. The key clears when the request does,
    // so the same id arriving again (a replay after reattach) is drawn.
    if (snap.pending_permission.has_value()) {
        const auto& request = *snap.pending_permission;
        if (ui.grants_for_request != request.request_id) {
            ui.grants_for_request = request.request_id;
            // AnswerPermission is SESSION-keyed; a modal can only exist on a
            // sessioned tab, so the snapshot's session id is the right key.
            const auto session_id = snap.session_id;
            AppState& app = deps_.app;
            const auto answer = SendOnce([&app, session_id, request](const plugins::PromptReply& reply) {
                return AnswerPermissionFromReply(app, session_id, request, reply);
            });
            ui.permission_modal = MakeFailClosedModal(
                MakeConsentModal(deps_.prompt_registry, "permission", PermissionPayload(request),
                                 snap.agent_preset, deps_.theme, answer),
                [answer] { answer({v1::PROMPT_OUTCOME_UNAVAILABLE, nullptr}); });
            if (ui.permission_modal == nullptr) answer({v1::PROMPT_OUTCOME_UNAVAILABLE, nullptr});
        }
        *deps_.permission_child = ui.permission_modal;
        deps_.show_permission = ui.permission_modal != nullptr &&
                                Reveal(ui.permission_revealed_for, request.request_id);
    } else {
        ui.permission_modal = nullptr;
        ui.grants_for_request.clear();
        ui.permission_revealed_for.clear();
        deps_.show_permission = false;
    }

    // The wire confirmation: the same rule.
    if (snap.pending_confirmation.has_value()) {
        const auto& request = *snap.pending_confirmation;
        if (ui.confirmation_for_request != request.request_id) {
            ui.confirmation_for_request = request.request_id;
            const auto session_id = snap.session_id;   // SESSION-keyed (see above)
            AppState& app = deps_.app;
            const auto answer = SendOnce([&app, session_id, request](const plugins::PromptReply& reply) {
                return app.AnswerConfirmation(session_id, request.request_id,
                                              ConfirmationChoice(request.options, reply));
            });
            ui.confirmation_modal = MakeFailClosedModal(
                MakeConsentModal(deps_.prompt_registry, "confirmation",
                                 ConfirmationPayload(request.kind, request.title, request.detail,
                                                     request.options, request.safe_option),
                                 snap.agent_preset, deps_.theme, answer),
                [answer] { answer({v1::PROMPT_OUTCOME_UNAVAILABLE, nullptr}); });
            if (ui.confirmation_modal == nullptr) answer({v1::PROMPT_OUTCOME_UNAVAILABLE, nullptr});
        }
        *deps_.confirmation_child = ui.confirmation_modal;
        deps_.show_confirmation = ui.confirmation_modal != nullptr &&
                                  Reveal(ui.confirmation_revealed_for, request.request_id);
    } else {
        ui.confirmation_modal = nullptr;
        ui.confirmation_for_request.clear();
        ui.confirmation_revealed_for.clear();
        deps_.show_confirmation = false;
    }

    // A plugin prompt: same rule again, drawn by the client plugin that
    // registered its kind (the renderer owns the answer's whole shape; core
    // only relays the outcome and the JSON). No renderer for the kind, or a
    // renderer that throws, is answered UNAVAILABLE at once -- the server
    // worker is parked on this prompt and nothing else would ever answer it.
    if (snap.pending_prompt.has_value()) {
        const auto& request = *snap.pending_prompt;
        // Keyed on the request id alone (not on the component): a kind no
        // renderer draws is answered UNAVAILABLE once, not on every pass.
        if (ui.prompt_for_request != request.request_id) {
            ui.prompt_for_request = request.request_id;
            const auto session_id = snap.session_id;
            const auto request_id = request.request_id;
            AppState& app = deps_.app;
            const auto reply = SendOnce([&app, session_id,
                                         request_id](const plugins::PromptReply& answer) {
                const bool answered = answer.outcome == v1::PROMPT_OUTCOME_ANSWERED;
                const bool sent = app.AnswerPluginPrompt(
                    session_id, request_id, answer.outcome,
                    answered ? answer.answer.dump(-1, ' ', false,
                                                  nlohmann::json::error_handler_t::replace)
                             : std::string{});
                // After the dismissal, on the same stream: the tool gets its
                // "dismissed" result first, then the turn unwinds. A refused
                // dismissal keeps the prompt up -- and the turn running.
                if (sent && answer.stop_turn && !answered) app.SendCancel(session_id);
                return sent;
            });
            ftxui::Component modal;
            if (const auto* renderer = deps_.prompt_registry.Find(request.kind)) {
                try {
                    modal = renderer->Make(
                        plugins::PromptView{.kind = request.kind,
                                            .payload = request.payload,
                                            .asker = snap.agent_preset},
                        deps_.theme, reply);
                } catch (const std::exception& error) {
                    common::DefaultLogger().warn("prompt renderer for kind '{}' threw: {}",
                                                 request.kind, error.what());
                } catch (...) {
                    common::DefaultLogger().warn(
                        "prompt renderer for kind '{}' threw a non-standard exception",
                        request.kind);
                }
            } else {
                common::DefaultLogger().warn(
                    "no prompt renderer for kind '{}': answering unavailable", request.kind);
            }
            if (modal == nullptr) {
                reply(plugins::PromptReply{v1::PROMPT_OUTCOME_UNAVAILABLE, nullptr});
            }
            ui.prompt_modal = MakeFailClosedModal(std::move(modal), [reply] {
                reply(plugins::PromptReply{v1::PROMPT_OUTCOME_UNAVAILABLE, nullptr});
            });
        }
        *deps_.prompt_child = ui.prompt_modal;
        deps_.show_prompt = ui.prompt_modal != nullptr &&
                            Reveal(ui.prompt_revealed_for, request.request_id);
    } else {
        ui.prompt_modal = nullptr;
        ui.prompt_for_request.clear();
        ui.prompt_revealed_for.clear();
        deps_.show_prompt = false;
    }
}

bool TabMaintenance::RefreshRetryDue(std::chrono::steady_clock::time_point now) const {
    const int64_t at = refresh_retry_at_.load(std::memory_order_acquire);
    return at != 0 && now.time_since_epoch().count() >= at;
}

bool TabMaintenance::ModalRevealDue(std::chrono::steady_clock::time_point now) const {
    const int64_t at = modal_reveal_at_.load(std::memory_order_acquire);
    return at != 0 && now.time_since_epoch().count() >= at;
}

bool TabMaintenance::Reveal(std::string& revealed_for, const std::string& request_id) {
    const auto hold = reveal_gate_.HoldUntil(revealed_for, request_id,
                                             std::chrono::steady_clock::now());
    if (!hold) return true;
    // Keys after this deadline push it out; the wake then finds the gate
    // still closed and re-arms. Earliest of the held modals wins.
    const int64_t at = hold->time_since_epoch().count();
    const int64_t current = modal_reveal_at_.load(std::memory_order_acquire);
    if (current == 0 || at < current) modal_reveal_at_.store(at, std::memory_order_release);
    return false;
}

void TabMaintenance::Run() {
    // The loop-thread drain runs on EVERY pass, ahead of the version gate
    // (tab_ui.hpp): not all of it arrives with a version bump -- a plugin
    // view closed by a key leaves the picker's pending first message to
    // WatchPendingView, which a gated drain left uncancelled until some
    // unrelated change. What it applies may itself bump the version, which
    // is read after it so this pass sees the result.
    if (deps_.drain_loop_work) deps_.drain_loop_work();

    const uint64_t version = deps_.app.UiVersion();
    if (version == last_ui_version_ && !RefreshRetryDue() && !ModalRevealDue()) return;
    last_ui_version_ = version;
    refresh_retry_at_.store(0, std::memory_order_release);   // Maintain() re-arms it
    modal_reveal_at_.store(0, std::memory_order_release);    // MaintainModals() re-arms it

    const auto tabs = deps_.app.GetAllTabs();
    focused_.clear();
    focused_view_.clear();
    for (const auto& tab : tabs) {
        if (!tab.is_focused) continue;
        focused_ = tab.tab_id;
        focused_view_ = tab.view_id;
    }
    // The per-session caches of sessions no slot holds any more (a member
    // swept after its grace, a closed tab's): their chat pane goes with them.
    if (!deps_.tab_ui.empty()) {
        const auto live = deps_.app.ViewIds();
        for (auto it = deps_.tab_ui.begin(); it != deps_.tab_ui.end();) {
            if (std::find(live.begin(), live.end(), it->first) != live.end()) {
                ++it;
                continue;
            }
            if (deps_.forget_view) deps_.forget_view(it->second);
            it = deps_.tab_ui.erase(it);
        }
    }
    if (focused_.empty()) {
        deps_.app.TickAppNotice();   // the welcome screen's line, same expiry
        focused_details_ = SessionState::Snapshot{};
        focused_frame_ = plugins::ChatFrame{};
        deps_.show_permission = false;
        deps_.show_confirmation = false;
        deps_.show_prompt = false;
        return;
    }
    // A notice's self-expiry: one tick per pass THIS gate already let through,
    // i.e. once per focused-tab-visible UI change -- not per repaint, since a
    // repaint with nothing new does not reach here at all. Before GetDetails()
    // below, so a notice that expires this pass is already gone from the
    // snapshot HandleNotice/the renderer see, instead of lingering one extra
    // frame.
    deps_.app.TickTabNotice(focused_);
    // The tab-less screen's notice is about the screen that is gone: left in
    // place it would come back, stale, once the last tab closes.
    deps_.app.ClearAppNotice();
    // ONE deep snapshot per pass: GetDetails copies the live segments, the
    // tools and the pending prompts (the scrollback page itself is shared,
    // copy-on-apply), and this used to be paid up to three times per frame. Maintain() may
    // replace it with a fresher one if a scrollback refresh fires (it must
    // -- the refresh mutates SessionState out from under the copy this call
    // started with); HandleNotice and the renderer both read whatever
    // Maintain() settled on.
    focused_details_ = Maintain(focused_view_, deps_.app.GetDetails(focused_view_));
    focused_frame_ = ChatFrameFrom(focused_details_);
    HandleNotice(focused_details_);
    MaintainModals(focused_details_);
}

}  // namespace minimal::client
