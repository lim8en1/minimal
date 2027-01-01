#include "minimal/client/keybinding_dispatch.hpp"
#include "minimal/client/view/chat_frame.hpp"
#include "minimal/client/view/modal_host.hpp"
#include "minimal/client/view/tab_ui.hpp"
#include "minimal/client/ui_policy.hpp"

#include <algorithm>
#include <exception>
#include <functional>
#include <iterator>
#include <memory>
#include <string_view>
#include <utility>
#include <variant>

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
    // A surface that keeps failing to make this tab's pane is asked no more:
    // the frame asks on every render, and each failure logged a line.
    if (ui.chat || !deps_.make_chat_pane || ui.chat_make_failures >= kMaxPluginThrows) return;
    ui.chat = deps_.make_chat_pane(view_id);
    if (ui.chat == nullptr) ++ui.chat_make_failures;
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
                    const bool taken = std::find(granted.begin(), granted.end(),
                                                 key.get_ref<const std::string&>()) != granted.end();
                    if (taken) continue;   // once each, however often the reply names it
                    for (const auto& offer : request.grants) {
                        if (offer.key() == key.get_ref<const std::string&>()) {
                            granted.push_back(offer.key());
                            break;
                        }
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
                                  std::function<void(plugins::PromptReply)> reply,
                                  const plugins::PromptOrigin& origin) {
    const auto* renderer = registry.Find(kind);
    if (renderer == nullptr) {
        common::DefaultLogger().error("no prompt renderer for core's '{}' kind: answering no", kind);
        return nullptr;
    }
    try {
        return renderer->Make(plugins::PromptView{.kind = kind,
                                                  .payload = payload,
                                                  .asker = asker,
                                                  .origin = origin},
                              theme, std::move(reply));
    } catch (const std::exception& error) {
        common::DefaultLogger().error("prompt renderer for '{}' threw: {} -- answering no", kind,
                                      error.what());
    } catch (...) {
        common::DefaultLogger().error("prompt renderer for '{}' threw -- answering no", kind);
    }
    return nullptr;
}

plugins::PromptOrigin OriginOf(const AppState::UnitPrompt& prompt) {
    return plugins::PromptOrigin{
        .session_id = prompt.session_id, .path = prompt.path, .elsewhere = !prompt.shown};
}

nlohmann::json OriginPayload(const plugins::PromptOrigin& origin) {
    nlohmann::json path = nlohmann::json::array();
    for (const auto& crumb : origin.path) {
        path.push_back({{"session_id", crumb.session_id}, {"title", crumb.title}});
    }
    return {{"session_id", origin.session_id},
            {"path", std::move(path)},
            {"elsewhere", origin.elsewhere}};
}

nlohmann::json PermissionBatchPayload(const std::vector<AppState::UnitPrompt>& items,
                                      bool engaged) {
    nlohmann::json out = nlohmann::json::array();
    for (const auto& item : items) {
        const auto* request = std::get_if<PendingPermission>(&item.request);
        if (request == nullptr) continue;
        nlohmann::json entry = PermissionPayload(*request);
        entry["id"] = item.key();
        entry["asker"] = item.asker;
        entry["origin"] = OriginPayload(OriginOf(item));
        out.push_back(std::move(entry));
    }
    nlohmann::json payload = {{"items", std::move(out)}};
    if (engaged) payload["engaged"] = true;
    return payload;
}

bool ApplyPermissionBatchReply(const PermissionSend& send, PermissionBatch& batch,
                               const plugins::PromptReply& reply) {
    bool pass = false;
    // One item, once: a request already answered here (or handed to its own
    // prompt) is never answered again, whatever later replies say. A send
    // the stream refused leaves it waiting, and the list -- which marked it
    // answered -- is rebuilt so it shows it waiting again: the retry.
    const auto answer = [&send, &batch, &pass](const std::string& id,
                                               const plugins::PromptReply& item_reply) {
        const auto it = batch.items.find(id);
        if (it == batch.items.end() || batch.answered.count(id) != 0) return;
        const auto* request = std::get_if<PendingPermission>(&it->second.request);
        if (request == nullptr) return;
        // A batch no renderer drew answers each item once, a refused send
        // too: nothing shows it to retry, and rebuilding it denied the
        // items again on every pass.
        if (send(it->second.session_id, *request, item_reply) || batch.failed) {
            batch.answered.insert(id);
        } else {
            batch.refused = true;
            pass = true;
        }
    };
    const auto deny_all = [&batch, &answer] {
        // Fail closed: the workers are parked on every one of them.
        std::vector<std::string> ids;
        for (const auto& [id, item] : batch.items) ids.push_back(id);
        for (const auto& id : ids) answer(id, {v1::PROMPT_OUTCOME_UNAVAILABLE, nullptr});
    };
    if (reply.outcome != v1::PROMPT_OUTCOME_ANSWERED || !reply.answer.is_object()) {
        deny_all();
        return pass;
    }
    if (const auto open = reply.answer.find("open"); open != reply.answer.end()) {
        const std::string opened = AnswerString(reply.answer, "open");
        if (opened.empty()) {
            deny_all();   // an `open` that names nothing: a malformed reply
            return pass;
        }
        // An item answered meanwhile (or no item of this list): nothing to
        // open, and nothing wrong with asking.
        if (batch.items.count(opened) == 0 || batch.answered.count(opened) != 0) return false;
        batch.opened = opened;
        // Its own prompt answers it -- every way out of that one does.
        batch.answered.insert(opened);
        return true;
    }
    const auto answers = reply.answer.find("answers");
    if (answers == reply.answer.end() || !answers->is_array()) {
        deny_all();   // neither shape: a malformed reply
        return pass;
    }
    for (const auto& item : *answers) {
        if (!item.is_object()) continue;
        nlohmann::json decision = {{"decision", AnswerString(item, "decision")}};
        if (const auto keys = item.find("granted_keys"); keys != item.end()) {
            decision["granted_keys"] = *keys;
        }
        answer(AnswerString(item, "id"), {v1::PROMPT_OUTCOME_ANSWERED, std::move(decision)});
    }
    return pass;
}

void TabMaintenance::HideAll() {
    deps_.show_permission = false;
    deps_.show_confirmation = false;
    deps_.show_prompt = false;
}

void TabMaintenance::Present(PromptSlot slot, const ftxui::Component& modal, bool shown) {
    HideAll();
    if (slot == PromptSlot::kPermission) {
        *deps_.permission_child = modal;
        deps_.show_permission = shown && modal != nullptr;
    } else if (slot == PromptSlot::kConfirmation) {
        *deps_.confirmation_child = modal;
        deps_.show_confirmation = shown && modal != nullptr;
    } else {
        *deps_.prompt_child = modal;
        deps_.show_prompt = shown && modal != nullptr;
    }
}

// With its arrival: the same request id asked again (a replay after a
// reattach) is a new question -- under the old key it kept the modal whose
// answer was already sent, so the new one's answer went nowhere.
std::string PromptRevealKey(const AppState::UnitPrompt& prompt) {
    return prompt.key() + "#" + std::to_string(prompt.arrival) + (prompt.shown ? "" : "@elsewhere");
}

std::string PromptUiKey(const AppState::UnitPrompt& prompt) {
    return PromptRevealKey(prompt) + "|" + prompt.asker;
}

bool PermissionBatchStands(const PermissionBatch& batch,
                           const std::vector<AppState::UnitPrompt>& permissions) {
    if (batch.refused) return false;
    const auto pending = [&permissions](const std::string& key) {
        return std::any_of(permissions.begin(), permissions.end(),
                           [&](const auto& p) { return p.key() == key; });
    };
    bool any_left = false;
    for (const auto& [id, item] : batch.items) {
        if (pending(id)) {
            any_left = true;
        } else if (batch.answered.count(id) == 0) {
            return false;   // answered elsewhere
        }
    }
    for (const auto& permission : permissions) {
        const auto held = batch.items.find(permission.key());
        // A new request, one whose marking changed (another member shown),
        // or the same id asked again (a replay: what the list answered for
        // it was the old question's): rebuilt, so no item is marked as what
        // it is not, nor taken as answered.
        if (held == batch.items.end() || held->second.shown != permission.shown ||
            held->second.arrival != permission.arrival) {
            return false;
        }
    }
    return any_left;
}

bool RenameBatchItems(PermissionBatch& batch,
                      const std::vector<AppState::UnitPrompt>& permissions) {
    bool renamed = false;
    for (const auto& permission : permissions) {
        const auto held = batch.items.find(permission.key());
        if (held == batch.items.end() || held->second.asker == permission.asker) continue;
        held->second.asker = permission.asker;
        renamed = true;
    }
    return renamed;
}

// One question as its own modal: built when its key is new, kept (with
// whatever the user has done in it) while its key stays the one shown.
//
// Each modal is keyed on what it is built for (PromptUiKey: its request,
// its marking, its asker), never on the component: a renderer that throws
// builds none, and with the answer's send failing too (the request stays
// pending) a null-component key re-built, re-threw and re-answered on every
// pass. The key clears when the request does, so the
// same id arriving again (a replay after reattach) is drawn.
void TabMaintenance::ShowSingle(UnitPromptUi& ui, const AppState::UnitPrompt& prompt) {
    AppState& app = deps_.app;
    // Answers are SESSION-keyed: the asking member's, whichever member the
    // chat shows.
    const std::string session_id = prompt.session_id;
    const plugins::PromptOrigin origin = OriginOf(prompt);
    // Whether the modal is (re)built for this key. A new question, or the
    // same one marked otherwise, waits for the typing to settle (Reveal);
    // the same one rebuilt because its asker's name landed stays as shown
    // -- unless none could be built for it: that was answered no already,
    // and a name changes nothing about it. Nor is one the user has worked
    // in rebuilt for a name: what is asked is the same, and a rebuild threw
    // away their typed message, cursor and ticked grants.
    const auto take = [&ui, &prompt](std::string_view kind) {
        const std::string prefix = std::string(kind) + ":";
        std::string key = prefix + PromptUiKey(prompt);
        if (ui.single_key == key) return false;
        std::string question = prefix + PromptRevealKey(prompt);
        const bool same = ui.single_question == question;
        ui.single_key = std::move(key);
        if (same) {
            if (ui.single == nullptr || (ui.single_touched != nullptr && *ui.single_touched)) {
                return false;
            }
            ui.single_touched = std::make_shared<bool>(false);
            return true;
        }
        ui.single_question = std::move(question);
        ui.single_prompt = prompt.key();
        ui.single_revealed_for.clear();
        ui.single_touched = std::make_shared<bool>(false);
        return true;
    };
    PromptSlot slot = PromptSlot::kPlugin;
    if (const auto* request = std::get_if<PendingPermission>(&prompt.request)) {
        slot = PromptSlot::kPermission;
        if (take("permission")) {
            const PendingPermission copy = *request;
            const auto answer = SendOnce([&app, session_id, copy](const plugins::PromptReply& reply) {
                return AnswerPermissionFromReply(app, session_id, copy, reply);
            });
            ui.single = MakeFailClosedModal(
                MakeConsentModal(deps_.prompt_registry, "permission", PermissionPayload(copy),
                                 prompt.asker, deps_.theme, answer, origin),
                Faulting(ui, [answer] { answer({v1::PROMPT_OUTCOME_UNAVAILABLE, nullptr}); }),
                ui.single_touched);
            if (ui.single == nullptr) answer({v1::PROMPT_OUTCOME_UNAVAILABLE, nullptr});
        }
    } else if (const auto* request = std::get_if<PendingConfirmation>(&prompt.request)) {
        slot = PromptSlot::kConfirmation;
        if (take("confirmation")) {
            const PendingConfirmation copy = *request;
            const auto answer = SendOnce([&app, session_id, copy](const plugins::PromptReply& reply) {
                return app.AnswerConfirmation(session_id, copy.request_id,
                                              ConfirmationChoice(copy.options, reply));
            });
            ui.single = MakeFailClosedModal(
                MakeConsentModal(deps_.prompt_registry, "confirmation",
                                 ConfirmationPayload(copy.kind, copy.title, copy.detail,
                                                     copy.options, copy.safe_option),
                                 prompt.asker, deps_.theme, answer, origin),
                Faulting(ui, [answer] { answer({v1::PROMPT_OUTCOME_UNAVAILABLE, nullptr}); }),
                ui.single_touched);
            if (ui.single == nullptr) answer({v1::PROMPT_OUTCOME_UNAVAILABLE, nullptr});
        }
    } else {
        // A plugin prompt: drawn by the client plugin that registered its
        // kind (the renderer owns the answer's whole shape; core only relays
        // the outcome and the JSON). No renderer for the kind, or a renderer
        // that throws, is answered UNAVAILABLE at once -- the server worker
        // is parked on this prompt and nothing else would ever answer it.
        const auto& plugin_prompt = std::get<PendingPluginPrompt>(prompt.request);
        if (take("prompt")) {
            const std::string request_id = plugin_prompt.request_id;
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
            if (const auto* renderer = deps_.prompt_registry.Find(plugin_prompt.kind)) {
                try {
                    modal = renderer->Make(plugins::PromptView{.kind = plugin_prompt.kind,
                                                               .payload = plugin_prompt.payload,
                                                               .asker = prompt.asker,
                                                               .origin = origin},
                                           deps_.theme, reply);
                } catch (const std::exception& error) {
                    common::DefaultLogger().warn("prompt renderer for kind '{}' threw: {}",
                                                 plugin_prompt.kind, error.what());
                } catch (...) {
                    common::DefaultLogger().warn(
                        "prompt renderer for kind '{}' threw a non-standard exception",
                        plugin_prompt.kind);
                }
            } else {
                common::DefaultLogger().warn(
                    "no prompt renderer for kind '{}': answering unavailable", plugin_prompt.kind);
            }
            if (modal == nullptr) {
                reply(plugins::PromptReply{v1::PROMPT_OUTCOME_UNAVAILABLE, nullptr});
            }
            ui.single = MakeFailClosedModal(
                std::move(modal),
                Faulting(ui, [reply] {
                    reply(plugins::PromptReply{v1::PROMPT_OUTCOME_UNAVAILABLE, nullptr});
                }),
                ui.single_touched);
        }
    }
    Present(slot, ui.single,
            SingleDrawn(ui) && Reveal(ui.single_revealed_for, ui.single_question));
}

// The fail-closed answer of the single prompt's modal, marking it faulted:
// answered no, it draws nothing -- and left up, it held every other question
// of the unit back (the next pass settles it, as one never drawn).
std::function<void()> TabMaintenance::Faulting(UnitPromptUi& ui, std::function<void()> refuse) {
    ui.single_faulted = std::make_shared<bool>(false);
    return [refuse = std::move(refuse), faulted = ui.single_faulted, rerun = rerun_] {
        *faulted = true;
        refuse();
        rerun->store(true, std::memory_order_release);
    };
}

bool TabMaintenance::SingleDrawn(const UnitPromptUi& ui) {
    return ui.single != nullptr && (ui.single_faulted == nullptr || !*ui.single_faulted);
}

// The prompt layer of the focused tab: every question its unit's members are
// parked on, one modal at a time, the oldest first. A tab answers for its
// whole unit -- a child's question is answered here, marked as the child's
// (PromptView::origin) -- and several permissions waiting at once are ONE
// batched list, each item allowed or denied on its own or all together,
// never a modal per request in a row: prompting often pushes people to
// bypass rather than review. A confirmation or a plugin prompt is its own
// modal (it is answered with more than yes or no), and so is a batch item
// the user opens (to deny with a message, stop the turn, read its preview).
//
// Moved out of FrameRenderer::Render() (Part 3.2): deciding "is this a NEW
// request" and rebuilding a modal component are event-path decisions, and
// Render() must stay a pure read -- see frame_renderer.hpp's file comment.
void TabMaintenance::MaintainModals(const std::vector<AppState::UnitPrompt>& prompts) {
    UnitPromptUi& ui = unit_prompts_[focused_];
    if (prompts.empty()) {
        unit_prompts_.erase(focused_);
        HideAll();
        return;
    }
    std::vector<AppState::UnitPrompt> permissions;
    for (const auto& prompt : prompts) {
        if (std::holds_alternative<PendingPermission>(prompt.request)) permissions.push_back(prompt);
    }
    const auto pending = [&permissions](const std::string& key) {
        return std::any_of(permissions.begin(), permissions.end(),
                           [&](const auto& p) { return p.key() == key; });
    };
    const auto clear_single = [&ui] {
        ui.single = nullptr;
        ui.single_faulted = nullptr;
        ui.single_key.clear();
        ui.single_question.clear();
        ui.single_prompt.clear();
        ui.single_revealed_for.clear();
        ui.single_touched = nullptr;
    };
    const auto clear_batch = [&ui] {
        ui.batch = nullptr;
        ui.batch_modal = nullptr;
        ui.batch_key.clear();
        ui.batch_revealed_for.clear();
        ui.batch_touched = nullptr;
        ui.batch_engaged = false;
        ui.batch_disarm = false;
    };
    // The batch's list over `listed`, answering into ui.batch. False when no
    // renderer drew it: its items are answered no at once.
    const auto build_batch_modal = [this, &ui](const std::vector<AppState::UnitPrompt>& listed) {
        AppState& app = deps_.app;
        const PermissionSend send = [&app](const std::string& session_id,
                                           const PendingPermission& request,
                                           const plugins::PromptReply& reply) {
            return AnswerPermissionFromReply(app, session_id, request, reply);
        };
        // The reply's effect on the prompt layer (an item opened, a send
        // refused) moves no AppState: the next pass runs on `rerun_`, and
        // the pump wakes a frame for it (RerunDue).
        const auto reply = [send, batch = ui.batch,
                            rerun = rerun_](const plugins::PromptReply& answer) {
            if (ApplyPermissionBatchReply(send, *batch, answer)) {
                rerun->store(true, std::memory_order_release);
            }
        };
        ui.batch_touched = std::make_shared<bool>(false);
        // A list that faulted is failed, as one never drawn: its items
        // answered no once, whatever the stream says, and settled on the
        // next pass -- with the answers refused, it was rebuilt around the
        // same renderer and denied everything again on every pass.
        ui.batch_modal = MakeFailClosedModal(
            MakeConsentModal(deps_.prompt_registry, "permission_batch",
                             PermissionBatchPayload(listed, ui.batch_engaged), "", deps_.theme,
                             reply),
            [reply, batch = ui.batch, rerun = rerun_] {
                batch->failed = true;
                reply({v1::PROMPT_OUTCOME_UNAVAILABLE, nullptr});
                rerun->store(true, std::memory_order_release);
            },
            ui.batch_touched);
        if (ui.batch_modal != nullptr) return true;
        // Denied once (ApplyPermissionBatchReply's rule for a failed batch).
        ui.batch->failed = true;
        reply({v1::PROMPT_OUTCOME_UNAVAILABLE, nullptr});
        return false;
    };

    // An item the user opened from the batch (its reply records it there)
    // is the layer's from here: it stays open in its own prompt until it is
    // answered, whatever becomes of the list it came from. Left on the
    // batch, a rebuild of the list took it back -- the opened prompt was
    // swapped for a new list showing it as waiting again.
    if (ui.batch != nullptr && !ui.batch->opened.empty()) {
        ui.opened = std::exchange(ui.batch->opened, std::string());
    }
    if (!ui.opened.empty() && !pending(ui.opened)) ui.opened.clear();
    // A lone permission the user is working in stays theirs when another
    // arrives: taken over as opened, the newcomer waits behind it -- folded
    // into a new list, it lost their typed message, cursor and ticks, and
    // hid behind the reveal hold.
    if (ui.opened.empty() && ui.batch == nullptr && ui.single != nullptr &&
        SingleDrawn(ui) && ui.single_touched != nullptr && *ui.single_touched &&
        pending(ui.single_prompt)) {
        ui.opened = ui.single_prompt;
    }
    // The permission waiting under `key` (null none).
    const auto waiting_as = [&permissions](const std::string& key) -> const AppState::UnitPrompt* {
        const auto it = std::find_if(permissions.begin(), permissions.end(),
                                     [&](const auto& p) { return p.key() == key; });
        return it != permissions.end() ? &*it : nullptr;
    };
    // Any prompt of the unit's waiting under `key` (null none).
    const auto prompt_as = [&prompts](const std::string& key) -> const AppState::UnitPrompt* {
        const auto it = std::find_if(prompts.begin(), prompts.end(),
                                     [&](const auto& p) { return p.key() == key; });
        return it != prompts.end() ? &*it : nullptr;
    };
    const auto settle = [&ui, &prompt_as](const std::string& key) {
        if (const AppState::UnitPrompt* prompt = prompt_as(key)) ui.settled[key] = prompt->arrival;
    };
    for (auto it = ui.settled.begin(); it != ui.settled.end();) {
        const AppState::UnitPrompt* prompt = prompt_as(it->first);
        it = prompt != nullptr && prompt->arrival == it->second ? std::next(it)
                                                                 : ui.settled.erase(it);
    }
    const auto unsettled = [&ui](const AppState::UnitPrompt& prompt) {
        const auto it = ui.settled.find(prompt.key());
        return it == ui.settled.end() || it->second != prompt.arrival;
    };
    // What the batch answered and still waits (sends the stream refused) is
    // not asked again by what follows it. Only the question the list
    // answered: a replay of it since is asked again.
    const auto settle_answered = [&ui, &prompt_as, &settle] {
        for (const auto& id : ui.batch->answered) {
            const auto item = ui.batch->items.find(id);
            const AppState::UnitPrompt* now = prompt_as(id);
            if (id == ui.opened || item == ui.batch->items.end() || now == nullptr ||
                now->arrival != item->second.arrival) {
                continue;
            }
            settle(id);
        }
    };
    // A failed batch (never drawn, or faulted) answered its items no once:
    // settled, it holds nothing back. Left standing unshown, it kept the
    // layer on them while the stream refused the answers.
    if (ui.batch != nullptr && ui.batch->failed) {
        settle_answered();
        clear_batch();
    }
    // What a batch asks: every waiting permission but the opened one and
    // those settled here.
    const auto asked = [&unsettled](const AppState::UnitPrompt& prompt) {
        return std::holds_alternative<PendingPermission>(prompt.request) && unsettled(prompt);
    };
    std::vector<AppState::UnitPrompt> waiting;
    for (const auto& permission : permissions) {
        if (asked(permission) && permission.key() != ui.opened) waiting.push_back(permission);
    }

    // The batch stands while it holds every permission still to ask and
    // nothing it held went except through it: an item it answered (or
    // opened) leaving keeps it; a new request, one answered elsewhere, or a
    // send the stream refused rebuilds it. A failed one is gone by here
    // (settled above).
    const bool batch_stands = ui.batch != nullptr && ui.batch_modal != nullptr &&
                              PermissionBatchStands(*ui.batch, waiting);
    // Whether the list going is one the user was answering in: shown, and
    // a key it took (or itself built so).
    bool engaged = false;
    if (!batch_stands && ui.batch != nullptr) {
        engaged = ui.batch_modal != nullptr && !ui.batch_key.empty() &&
                  ui.batch_revealed_for == ui.batch_key &&
                  (ui.batch_engaged || (ui.batch_touched != nullptr && *ui.batch_touched));
        if (ui.batch_modal != nullptr) ui.batch_replaced = ui.batch_modal;
        settle_answered();
        clear_batch();
        std::erase_if(waiting, [&asked](const auto& permission) { return !asked(permission); });
    }

    // A single prompt is up, over a standing list or none: the user's keys
    // go to it now, so a list built after it is not one they were answering
    // in up to now (`engaged`), whatever they did in the list before, and a
    // standing list is rebuilt unarmed when it is back.
    const auto single_shown = [&ui] {
        ui.batch_engaged = false;
        if (ui.batch_touched != nullptr) *ui.batch_touched = false;
        if (ui.batch != nullptr) ui.batch_disarm = true;
    };

    // The opened item first: the user is answering it. One no prompt could
    // be drawn for was answered no at once (ShowSingle) and must not hold
    // the other questions back: settled, it is not asked again.
    if (!ui.opened.empty()) {
        if (const AppState::UnitPrompt* permission = waiting_as(ui.opened)) {
            ShowSingle(ui, *permission);
            if (SingleDrawn(ui)) {
                single_shown();
                return;
            }
            settle(ui.opened);
            ui.opened.clear();
            clear_single();
            std::erase_if(waiting, [&asked](const auto& p) { return !asked(p); });
        }
    }

    // The oldest question still to ask. One asked on its own that no
    // prompt could be drawn for, or whose prompt faulted, was answered no:
    // settled, it holds the questions behind it back no longer -- left the
    // head, a refused answer kept the unit's whole prompt layer on it.
    const auto lone = [&](const AppState::UnitPrompt& prompt) {
        ShowSingle(ui, prompt);
        if (SingleDrawn(ui)) {
            single_shown();
            return true;
        }
        settle(prompt.key());
        clear_single();
        std::erase_if(waiting, [&asked](const auto& p) { return !asked(p); });
        return false;
    };
    const AppState::UnitPrompt* head = nullptr;
    while (true) {
        const auto first =
            std::find_if(prompts.begin(), prompts.end(), [&](const auto& prompt) {
                return std::holds_alternative<PendingPermission>(prompt.request) ? asked(prompt)
                                                                                 : unsettled(prompt);
            });
        if (first == prompts.end()) {
            clear_single();
            HideAll();
            return;
        }
        head = &*first;
        // The oldest question is not a permission (it goes first), or the
        // only permission left to ask.
        const bool alone = !std::holds_alternative<PendingPermission>(head->request) ||
                           (!batch_stands && waiting.size() < 2);
        if (!alone) break;
        if (lone(*head)) return;
    }
    if (batch_stands) {
        // An item's asker named at last (UnitPrompt::asker): the same list,
        // rebuilt naming it -- under the same key, so still shown. What it
        // answered already is not listed again. Not once the user has
        // worked in it: the same items are asked, and a rebuild lost their
        // cursor and ticked grants. Back after a single prompt, rebuilt
        // too, unengaged: the ticks carry, the arming does not -- keys meant
        // for that prompt must not answer the list.
        const bool renamed = ui.batch_modal != nullptr && RenameBatchItems(*ui.batch, waiting) &&
                             (ui.batch_touched == nullptr || !*ui.batch_touched);
        const bool disarm = ui.batch_modal != nullptr && std::exchange(ui.batch_disarm, false);
        if (renamed || disarm) {
            std::vector<AppState::UnitPrompt> listed;
            for (const auto& permission : waiting) {
                if (ui.batch->answered.count(permission.key()) == 0) listed.push_back(permission);
            }
            if (!listed.empty() && !build_batch_modal(listed)) {
                // Failed: settled, and the questions behind it asked now.
                MaintainModals(prompts);
                return;
            }
        }
        clear_single();
        if (ui.batch_modal == nullptr) {
            HideAll();
            return;
        }
        Present(PromptSlot::kPermission, ui.batch_modal, Reveal(ui.batch_revealed_for, ui.batch_key));
        return;
    }
    // A new batch over every permission still to ask, oldest first.
    clear_single();
    ui.batch = std::make_shared<PermissionBatch>();
    for (const auto& permission : waiting) {
        ui.batch->items.emplace(permission.key(), permission);
    }
    ui.batch_key = "batch:" + std::to_string(++next_batch_);
    // Replacing a list the user is in: armed, and up at once -- no reveal
    // hold sends their next key to the prompt instead.
    ui.batch_engaged = engaged;
    if (engaged) ui.batch_revealed_for = ui.batch_key;
    const bool built = build_batch_modal(waiting);
    ui.batch_replaced = nullptr;
    if (!built) {
        // Failed: settled, and the questions behind it asked now.
        MaintainModals(prompts);
        return;
    }
    Present(PromptSlot::kPermission, ui.batch_modal, Reveal(ui.batch_revealed_for, ui.batch_key));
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
    if (version == last_ui_version_ && !RefreshRetryDue() && !ModalRevealDue() && !RerunDue()) {
        return;
    }
    last_ui_version_ = version;
    rerun_->store(false, std::memory_order_release);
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
    // The prompt layers of tabs that closed.
    for (auto it = unit_prompts_.begin(); it != unit_prompts_.end();) {
        const bool open = std::any_of(tabs.begin(), tabs.end(),
                                      [&](const auto& tab) { return tab.tab_id == it->first; });
        it = open ? std::next(it) : unit_prompts_.erase(it);
    }
    if (focused_.empty()) {
        deps_.app.TickAppNotice();   // the welcome screen's line, same expiry
        focused_details_ = SessionState::Snapshot{};
        focused_frame_ = plugins::ChatFrame{};
        HideAll();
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
    // Where the shown member sits, when it is not the unit's root.
    for (const auto& tab : tabs) {
        if (tab.tab_id != focused_) continue;
        if (auto path = MemberPathOf(tab.members, tab.session_id); path.size() > 1) {
            focused_frame_.breadcrumb = std::move(path);
        }
    }
    focused_frame_.session_names = SessionNamesOf(tabs);
    HandleNotice(focused_details_);
    MaintainModals(deps_.app.UnitPrompts(focused_));
}

}  // namespace minimal::client
