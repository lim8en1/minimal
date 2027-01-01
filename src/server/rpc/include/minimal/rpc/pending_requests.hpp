#pragma once

// The worker-blocks / reader-resolves rendezvous. This is the primitive every
// "blocks until answered" interface in the design rests on -- PermissionChecker::
// check, ConfirmationBroker::RequestConfirmation, blocking subagent spawn -- and
// the reason the three-thread-per-session topology exists at all. See
// ARCHITECTURE.md "Concurrency model".
//
// WAITS INDEFINITELY BY DEFAULT. S5 allows a session to run detached, so a
// prompt can now legitimately have nobody to answer it; the default is still
// to wait rather than fail-closed, on the same reasoning as before -- a human
// may simply be away, and auto-denying their work is worse than waiting. An
// operator who wants a hard bound opts in per-session via
// sessions.unattended_prompt_timeout_seconds (0 = wait forever), which rides
// in as an optional timeout on AwaitResponse. Termination still cancels
// explicitly, as it always did.

#include <chrono>
#include <condition_variable>
#include <cstddef>
#include <cstdint>
#include <functional>
#include <mutex>
#include <optional>
#include <string>
#include <unordered_map>
#include <utility>
#include <variant>
#include <vector>

#include "minimal/tools/permission_checker.hpp"
#include "minimal/tools/prompt.hpp"
#include "minimal/v1/session_service.pb.h"

namespace minimal::rpc {

// WHAT AN ANSWER IS, made a type rather than left as a string. Three brokers
// share one PendingRequests (the permission checker, the confirmation broker,
// and the plugin prompt broker), and a bare std::string payload kept them apart only by
// convention: the wire reader knew which kind it was dispatching, the waiter
// guessed by parsing or comparing. With the variant, a cross-delivered answer
// -- a client responding to a prompt id with a permission payload, or vice
// versa -- is structurally unreadable at the waiter instead of merely failing
// to parse. The "perm-"/"confirm-"/"prompt-" id prefixes remain, as diagnostics,
// but they are no longer load-bearing.
struct PermissionAnswer {
    tools::PermissionDecision decision = tools::PermissionDecision::Deny;
    // NOT YET FILTERED against any particular disclosure: a grant key is only
    // meaningful as the answer to something a specific prompt offered, and
    // only the waiter that built that prompt (WirePermissionChecker, holding
    // the original PermissionRequest::disclosure) can filter it. The reader
    // thread that decodes the client's wire message has no disclosure to
    // filter against, so it hands these across verbatim.
    std::vector<std::string> granted_keys;
    std::string deny_message{};   // deny-only, see tools::PermissionResponse
    bool stop_turn = false;     // deny-only, see tools::PermissionResponse
};
struct ConfirmationAnswer {
    std::string chosen_option;
};
// A plugin prompt's answer, verbatim off the wire (proto PluginPromptResponse).
// Nothing is parsed here: WirePluginPromptBroker parses the JSON, and the tool
// that asked validates it.
struct PluginPromptAnswer {
    // Only Answered, Dismissed or Unavailable ever arrive from a client; the
    // reader maps the wire enum (UNSPECIFIED reads as Unavailable).
    tools::PromptOutcome outcome = tools::PromptOutcome::Unavailable;
    std::string answer_json;
};
using PendingAnswer = std::variant<PermissionAnswer, ConfirmationAnswer, PluginPromptAnswer>;

class PendingRequests {
public:
    // Registration is separate from waiting, and that separation is the whole
    // point: the slot must exist before the request is put on the wire, or a
    // fast client can answer before there is anywhere to put the answer.
    // Register() returning the handle you need in order to wait makes the
    // correct order the only expressible one:
    //
    //     auto registration = pending.Register(id, event, kind,
    //                                          [&] { queue.Publish(event); });
    //     auto answer = registration.AwaitResponse();
    //
    // RAII on the slot matters as much as ordering here: the waiter is the
    // session worker running tool dispatch, which can throw, and a leaked slot
    // would be a permanent entry in a map keyed by an id nobody will ever
    // resolve again.
    class Registration {
    public:
        ~Registration();

        Registration(Registration&& other) noexcept;
        Registration& operator=(Registration&& other) noexcept;
        Registration(const Registration&) = delete;
        Registration& operator=(const Registration&) = delete;

        // Blocks until Resolve() names this id, cancellation, or (if timeout
        // is set to a positive duration) the deadline passing unanswered.
        // nullopt means "no answer" -- turn cancelled, session terminating,
        // or timed out. Callers must treat it as exactly that, never as a
        // decision: mapping it onto Deny here would put a policy choice
        // inside a synchronisation primitive. std::nullopt (the default)
        // means wait forever, matching the type this session's
        // unattended_prompt_timeout_seconds setting is 0 for.
        std::optional<PendingAnswer> AwaitResponse(
            std::optional<std::chrono::milliseconds> timeout = std::nullopt);

        const std::string& request_id() const { return request_id_; }

        // True once the turn was cancelled or the session shut down: no answer
        // can arrive for this registration any more. Lets a caller that waits in
        // slices tell "slice elapsed" from "gave up".
        bool Abandoned() const;

        // The waiter gives up (no answer: timeout, cancel): closes the slot so
        // no later attach replays it, then runs `announce` (the PromptResolved
        // broadcast) -- both under the lock DeliverOpenPrompts holds, so a
        // stream attaching concurrently sees either the prompt followed by its
        // dismissal, or neither. `announce` runs only while the prompt is still
        // open: skipped after Shutdown(), when the streams are closing anyway,
        // and when a racing Resolve answered it (its broadcast already went).
        // Must not call back into this object.
        void Withdraw(const std::function<void()>& announce);

    private:
        friend class PendingRequests;
        Registration(PendingRequests* owner, std::string request_id, std::uint64_t epoch);

        PendingRequests* owner_ = nullptr;  // null once moved from
        std::string request_id_;
        // The cancel generation this registration was made in. CancelAll() bumps
        // the counter, so every waiter registered before it wakes with nullopt
        // and every waiter registered after it is unaffected.
        std::uint64_t epoch_ = 0;
    };

    //
    // `prompt` is the wire event that asked the question, kept while the slot is
    // open so a stream that attaches AFTER it was published (the first client
    // crashed, a second one joins) can be shown the prompt too -- see
    // OpenPrompts(). Without it the worker waits for an answer nobody can see.
    //
    // `expected_kind` is the PendingAnswer variant index this slot accepts. An
    // answer of another kind (a buggy client replying to a permission prompt
    // with a confirmation payload) is refused by Resolve -- false, slot still
    // open -- so the prompt stays answerable instead of being consumed by a
    // payload the waiter cannot read and turned into a Deny.
    //
    // `publish` (the prompt's broadcast) runs under the lock once the slot
    // exists, so registering and publishing are one step to
    // DeliverOpenPrompts and Resolve: a stream attaching concurrently either
    // finds no slot (and gets the broadcast) or finds one whose broadcast is
    // already queued (and the replay dedups against it); and an answer's
    // PromptResolved can never be queued ahead of the prompt itself. It must
    // not call back into this object. If it throws, the slot is removed and
    // the exception propagates (no Registration is returned): a subscriber it
    // already reached holds a prompt nothing will answer -- acceptable for
    // what can throw there (allocation failure), and the turn fails anyway.
    //
    // After Shutdown nothing is registered or published, turn-scoped or
    // not, and the Registration returned is already abandoned (AwaitResponse
    // answers nullopt at once): the streams are closing, and a prompt
    // published then would never be dismissed.
    //
    // `turn_scoped` binds the slot to the running turn: when the predicate
    // BindTurnCancelled installed says that turn is cancelled, it is refused
    // the same way -- and so when the predicate throws: a turn that cannot
    // say it is running is treated as over, never left to park a prompt.
    // With no predicate bound (a transport no session owns), only Shutdown
    // refuses. The check runs under
    // the lock CancelAll takes, and Session::Cancel moves its cancel
    // generation before it calls CancelAll, so a Cancel landing between a
    // caller's own cancel check and this call either finds the slot (and
    // wakes it) or is seen here -- a prompt can never park on a turn that is
    // already over. A tool's questions (permission, plugin prompt) are
    // turn-scoped; a command's confirmation is not, since a command can run
    // off the worker, outside any turn.
    static constexpr std::size_t kAnyKind = std::variant_npos;
    [[nodiscard]] Registration Register(std::string request_id,
                                        std::optional<v1::ServerEvent> prompt = std::nullopt,
                                        std::size_t expected_kind = kAnyKind,
                                        const std::function<void()>& publish = {},
                                        bool turn_scoped = false);

    // Installs the predicate turn-scoped registrations are checked against:
    // whether the turn now running is cancelled. Bound once, by the session
    // before its worker starts, and never after Shutdown() -- which the
    // session runs before it is destroyed, so the predicate may borrow the
    // session. A second binding, or one after Shutdown(), throws
    // std::logic_error. Register calls the predicate while it holds this
    // object's lock, so the predicate must not call back into this object.
    void BindTurnCancelled(std::function<bool()> is_cancelled);

    // The prompt events whose slots are still unanswered, in registration order.
    // Any thread.
    std::vector<v1::ServerEvent> OpenPrompts() const;
    // OpenPrompts, handed to `deliver` one by one WHILE the lock is held: an
    // answer (Resolve's on_won) or a withdrawal cannot slip between reading a
    // prompt and delivering it, so its dismissal always lands after the
    // replayed prompt. `deliver` must not call back into this object.
    void DeliverOpenPrompts(const std::function<void(v1::ServerEvent)>& deliver) const;

    // Reader thread. Returns false if no slot is registered under this id, which
    // is not an error: a client may answer a request whose session has already
    // terminated, and the honest response to that is to drop it. Unknown ids are
    // never buffered for a future waiter -- that would let a client grow this map
    // without bound by answering requests that were never asked. The reader
    // constructs the answer variant from the ClientEvent's own payload case, so
    // it never parses anything and the type travels with the value.
    // `on_won` runs, under the lock, only when THIS call took the slot (the
    // PromptResolved broadcast; see DeliverOpenPrompts). It must not call back
    // into this object.
    bool Resolve(const std::string& request_id, PendingAnswer answer,
                 const std::function<void()>& on_won = {});

    // TWO CANCELLATIONS, because the session has two of them and they mean
    // different things (Session::Cancel ends the TURN, Session::Terminate ends
    // the SESSION). A single permanent latch served both, which made one
    // CancelTurn deny-lock the session forever: every subsequent permission
    // prompt returned "no answer" instantly and WirePermissionChecker mapped
    // that to Deny, with no log line and no way for the user to tell.

    // Wakes every CURRENT waiter with nullopt and leaves the object usable.
    // Registrations made after this call block normally, so a cancelled turn
    // does not poison the next one. Idempotent.
    void CancelAll();

    // Wakes every waiter with nullopt, now and forever. Registrations made after
    // this return immediately rather than blocking, so a worker that reaches a
    // permission gate during teardown does not park on a reader that has already
    // stopped. Drops every slot, prompt included, at once rather than as each
    // waiter unwinds: none can be answered any more, so a late Resolve is
    // refused like an unknown id. Idempotent, and deliberately irreversible --
    // a session that is terminating never comes back.
    void Shutdown();

    bool shut_down() const;
    std::size_t pending_count() const;

    // Called, outside this object's lock, whenever the set OpenPrompts()
    // answers may have changed: a prompt registered, answered, withdrawn or
    // released, and at Shutdown. The session's status notifier
    // (SessionParams::status_changed). Set once, before the session starts;
    // it must not block or call back into this object; a throw from it is
    // swallowed.
    void SetOnChange(std::function<void()> on_change) { on_change_ = std::move(on_change); }

private:
    // Never throws: it runs from destructors and after a slot already
    // changed, where a throw would terminate or strand the slot. A lost
    // notice costs a watcher one stale status, never a prompt.
    void NotifyChanged() const noexcept {
        try {
            if (on_change_) on_change_();
        } catch (...) {
        }
    }
    // NotifyChanged on scope exit, once the lock it is declared before is
    // released -- a throw included.
    struct ChangeNotice {
        const PendingRequests& requests;
        ~ChangeNotice() { requests.NotifyChanged(); }
    };
    void Unregister(const std::string& request_id);
    // Callers hold mutex_.
    bool AnswerIsUnreachable(std::uint64_t epoch) const { return shutdown_ || epoch != epoch_; }

    struct Slot {
        std::optional<PendingAnswer> answer;
        std::optional<v1::ServerEvent> prompt;
        std::size_t expected_kind = kAnyKind;
        std::uint64_t order = 0;  // registration order, for OpenPrompts()
    };

    mutable std::mutex mutex_;
    std::condition_variable cv_;
    std::unordered_map<std::string, Slot> slots_;
    std::uint64_t epoch_ = 0;
    std::uint64_t next_order_ = 0;
    bool shutdown_ = false;
    std::function<bool()> turn_cancelled_;
    bool turn_bound_ = false;  // BindTurnCancelled ran, whatever it bound
    std::function<void()> on_change_;  // SetOnChange; read-only once the session runs
    // Whether turn_cancelled_ says the running turn is over; a throw is
    // "over". mutex_ held.
    bool TurnOverLocked() const;
};

}  // namespace minimal::rpc
