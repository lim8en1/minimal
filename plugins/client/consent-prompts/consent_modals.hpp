#pragma once

// The consent prompts: the permission and confirmation modals core asks
// through the "permission" and "confirmation" prompt kinds. The wording
// obligations are this renderer's -- part of the kinds' contract
// (docs/EXTENSIBILITY.md §4.2), load-bearing, not decoration:
//
//   * A grant is BLANKET: for a binary, any arguments ("/usr/bin/git *
//     (any arguments)"); for file edits, every file in the project. The
//     label the server sends carries that wording and the modal prints it
//     verbatim with "this run" -- a human judging "allow git push --force"
//     is judging the wrong thing; the offer is "allow git *", for every
//     session of the run (the unit's grants, ARCHITECTURE.md "Consent
//     scoping").
//   * Another member's question is MARKED: a session the chat is not
//     showing asks (PromptView::origin), and the modal says whose it is in
//     its own line and style (OriginRows), so it is never read as the shown
//     session's own.
//   * Disclosure is a LOWER BOUND. When complete == false the modal must say
//     what the offer does NOT cover (syntactic blindness only), so "allow"
//     is never read as "this exact command and nothing else".
//
// Answers carry granted_keys filtered to what was OFFERED; the server
// enforces the same filter (wire_permission_checker), so the client filter is
// defense in depth, not the boundary.

#include <deque>
#include <functional>
#include <map>
#include <memory>
#include <string>
#include <string_view>
#include <vector>

#include <ftxui/component/component.hpp>

#include "minimal/client/sdk/policy.hpp"
#include "minimal/client/sdk/theme.hpp"
#include "minimal/client/sdk/views.hpp"
#include "minimal/client/sdk/widgets.hpp"
#include "typing_guard.hpp"

namespace minimal::client::consent_prompts {

// A permission request, as the "permission" prompt kind's payload carries it.
struct PendingPermission {
    std::string request_id;
    std::string tool_name;
    std::string plugin;    // the plugin that owns the tool ("" for core's own)
    std::string summary;   // one-line description shown in the prompt
    bool complete = false; // the server offered full disclosure (false = lower bound)
    std::string reason;    // the rule that made this call ask (display only)
    std::string preview;   // what the call will change ("+ "/"- " lines), display only
    // Session-grant offers ("/usr/bin/make *"): blanket, for the whole binary,
    // any arguments -- worded exactly that way.
    std::vector<v1::GrantOffer> grants;
};

// A confirmation, as the "confirmation" prompt kind's payload carries it.
struct PendingConfirmation {
    std::string request_id;
    std::string kind;    // "tool_permission" | "command_confirmation" | a host's own
    std::string title;
    std::string detail;
    std::vector<std::string> options;
    // The payload's "safe_option": the option that backs out, one of
    // `options`, or empty when every option acts.
    std::string safe_option;
};


// Ephemeral checkbox state, one per offered grant. Lives in RunTui.
struct GrantToggles {
    std::deque<bool> selected;   // deque, not vector<bool>: avoids the proxy-reference
                                 // surprises vector<bool> has whenever code takes &selected[i]

    // The keys the operator chose, FILTERED to what the request offered -- an
    // answer can never mint a grant for a binary no prompt displayed.
    std::vector<std::string> GrantedKeys(const PendingPermission& request) const;
};

// The four answers, in the order the modal lists them (and numbers them 1-4).
enum class PermissionChoice { Allow, Deny, DenyWithMessage, DenyAndStop };

struct PermissionVerdict {
    PermissionChoice choice = PermissionChoice::Deny;
    std::string message;   // DenyWithMessage only; never empty there (see below)
};

// ONE unified cursor walks every row: the grant checkboxes (if any), then the
// four answers. ↑/↓ move it; Enter acts on whatever it currently points at
// (toggle a grant, or pick an answer); Space only toggles a grant; 1-4 pick
// an answer directly; Tab jumps between the grants and the answers. Clicking
// a row does what activating it would -- a grant toggles, an answer is
// picked -- immediately, with no separate confirm step (a click is a
// deliberate, aimed action). Grants sent only ride an Allow. "deny with
// message" opens an inline input: Enter sends it (an empty message degrades
// to a plain Deny), Escape backs out to the list. THE TYPING GUARD
// (typing_guard.hpp): a prompt that appears while the user is typing takes
// every key but Escape as typing -- its digits and the sentence's Enter
// included -- until the keys stop for the quiet window, or ↑/↓, Tab or a
// click anywhere in the modal arms it. A key that is none of its own (a
// letter, a space on an answer row) is typing too, armed or not, and starts
// the window again. One that appears while they are not typing answers its
// first key. Ctrl+C always falls through to the root dispatch's turn-cancel
// branch.
// `asker`/`origin`: who asks (PromptView's); marked when it is another
// member than the one the chat shows. `timing`: the guard's clock and the
// host's last key (null: no guard).
ftxui::Component MakePermissionModal(const PendingPermission& request, GrantToggles& toggles,
                                     const plugins::WidgetKit& widgets, const Theme& theme,
                                     std::function<void(PermissionVerdict verdict)> on_answer,
                                     std::string asker = {}, plugins::PromptOrigin origin = {},
                                     std::shared_ptr<const KeyTiming> timing = nullptr);

// The guard as above, with ←/→ (not ↑/↓) and Tab: they move between the
// options and arm it; a click on one answers. With no safe option the first Enter on a modal
// nothing touched yet only arms it.
ftxui::Component MakeConfirmationModal(const PendingConfirmation& request,
                                       const plugins::WidgetKit& widgets, const Theme& theme,
                                       std::function<void(std::string chosen)> on_answer,
                                       std::string asker = {}, plugins::PromptOrigin origin = {},
                                       std::shared_ptr<const KeyTiming> timing = nullptr);

// The marking of a question another member of the unit asks: the
// `⤷ from <asker> › "<its title>"` badge in the tool color, reversed, and the
// member's place under the unit's root. Nothing when the shown session asks.
ftxui::Elements OriginRows(std::string_view asker, const plugins::PromptOrigin& origin,
                           const Theme& theme);
// The badge's words alone ("" when the shown session asks).
std::string OriginLabel(std::string_view asker, const plugins::PromptOrigin& origin);

// --- The batched list ("permission_batch") -------------------------------------

// One waiting permission of the unit, as the batch payload carries it.
struct BatchItem {
    // Its request_id holds the item's id in the batch -- the payload's "id"
    // (core's session/request key), not the server's request id.
    PendingPermission request;
    std::string asker;
    plugins::PromptOrigin origin;
};

// What happened to an item here (the list keeps showing it until the host
// closes the list): still to answer, allowed, denied, or opened in its own
// prompt.
enum class BatchMark { Pending, Allowed, Denied, Opened };

struct BatchAnswer {
    std::string id;   // the item's id in the batch (BatchItem::request.request_id)
    bool allow = false;
    std::vector<std::string> granted_keys;   // only what the item offered; allow only
};

struct BatchReply {
    std::vector<BatchAnswer> answers;   // empty when `open` is set
    std::string open;                   // the item to answer in its own prompt
};

// The list's own keys (PromptRenderer::Actions), rebindable in
// keybindings.json; each acts while the list is up.
inline constexpr const char* kBatchAllow = "approvals.allow";
inline constexpr const char* kBatchDeny = "approvals.deny";
inline constexpr const char* kBatchAllowAll = "approvals.allow_all";
inline constexpr const char* kBatchDenyAll = "approvals.deny_all";
inline constexpr const char* kBatchGrant = "approvals.grant";
inline constexpr const char* kBatchOpen = "approvals.open";
std::vector<plugins::DeclaredAction> BatchActions();

// Several permissions waiting in one unit, as ONE list -- never a modal per
// request in a row. ↑/↓ (and a click) move the cursor; the actions answer
// the item under it (allow, deny), or every item still waiting (allow all,
// deny all), each with its own ticked grant; the grant toggle ticks "allow
// for this run" for the item's offers; open hands the item to its own
// permission prompt (deny with a message, deny and stop, its whole
// preview) -- the list has no text field. Escape denies every item still
// waiting. The typing guard is the permission modal's: while the user is
// typing, an action key is typing too; an arrow, Tab or a click in the list
// arms it. `keys` null: the defaults.
//
// What a list leaves the list that replaces it: the item its cursor is on
// (its id), whether the user has armed it, whether their last key was text
// meant elsewhere (the typing guard), and the items still waiting whose
// offers they ticked (item id -> the offers' keys). Kept current as keys
// arrive.
struct BatchCarry {
    std::string cursor;
    bool armed = false;
    bool typing = false;
    std::map<std::string, std::vector<std::string>> ticked;
};

// `carry`: this list's, written as it changes (null: not kept). `from`: what
// this list takes from the one it follows (null: nothing) -- all of its
// carry when the user was answering in that one up to now (the payload's
// `engaged`), else only its ticks. The new list keeps the typing guard where
// the old one stood, and it starts armed on the old cursor's item only if
// the old list was armed and that item is still listed: no key lands on an
// item the user was not on. Otherwise it starts at the top, armed only if
// the keys have stopped (the guard), so the next key of a user who was
// answering the old one is not spent on the new one unread. Ticks follow
// their items by id, armed or not: an item still listed with the same offers
// keeps its tick (a tick is never read as one for offers the user did not
// see), a new one arrives unticked, and a gone one's tick goes with it.
ftxui::Component MakePermissionBatchModal(std::vector<BatchItem> items,
                                          const plugins::ActionKeys* keys,
                                          const plugins::WidgetKit& widgets, const Theme& theme,
                                          std::function<void(BatchReply reply)> on_reply,
                                          std::shared_ptr<BatchCarry> carry = nullptr,
                                          const BatchCarry* from = nullptr,
                                          std::shared_ptr<const KeyTiming> timing = nullptr);

}  // namespace minimal::client::consent_prompts
