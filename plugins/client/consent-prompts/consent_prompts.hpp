#pragma once

// consent-prompts -- the renderers for core's own three prompt kinds:
// "permission" (a tool call that asks: allow once, grant for the run, deny,
// deny with a message, deny and stop), "permission_batch" (several of them
// waiting in one unit, as one list) and "confirmation" (a command's, or the
// TUI's own, question with a fixed set of options). Core builds the payload
// from the server's request, keeps the prompt layer above every other view,
// checks the answer and fails closed; how the question looks and is
// answered -- the marking of another member's question included -- is this
// plugin's.
//
// The payloads and answers (JSON):
//   permission:   {"tool_name", "plugin" (its owner, "" for core), "summary",
//                  "complete", "reason", "preview", "grants": [{"key", "label"}]}
//              -> {"decision": "allow" | "deny" | "deny_with_message" |
//                  "deny_and_stop", "granted_keys": [...], "message"}
//   permission_batch: {"items": [permission payload + "id" (unique in the
//                  batch), "asker", "origin": {"session_id", "path":
//                  [{"session_id", "title"}], "elsewhere"}], "engaged"
//                  (true: the user was working in the list this one
//                  replaces, so its cursor, arming and typing carry)}
//              -> {"answers": [{"id", "decision": "allow" | "deny",
//                  "granted_keys"}]} or {"open": id}, as often as the user
//                  answers; the host keeps the list up while items wait
//   confirmation: {"kind", "title", "detail", "options": [...] (at least
//                  one), "safe_option" (one of options: what Escape answers
//                  and where focus starts; absent or "" when every option
//                  acts)}
//              -> {"chosen": one of options}

#include <memory>

#include "minimal/client/sdk/host.hpp"
#include "minimal/client/sdk/views.hpp"
#include "minimal/client/sdk/widgets.hpp"
#include "typing_guard.hpp"

namespace minimal::client::consent_prompts {

// The three renderers, drawing with `widgets` (the host's kit; host-owned);
// the batched list matches its keys through `keys` (null: the defaults).
// `timing`: their typing guard's (null: no guard).
std::vector<std::unique_ptr<plugins::PromptRenderer>> MakeRenderers(
    const plugins::WidgetKit* widgets, const plugins::ActionKeys* keys = nullptr,
    std::shared_ptr<const KeyTiming> timing = nullptr);

// The guard's timing in the TUI: the configured window, the steady clock,
// and the host's last key and frame timer (`ui` null: its own keys only).
// `ui` is the registration context's seam, which outlives the renderers and
// every prompt they build.
std::shared_ptr<const KeyTiming> HostTiming(const ConsentConfig& config, plugins::HostUi* ui);

}  // namespace minimal::client::consent_prompts
