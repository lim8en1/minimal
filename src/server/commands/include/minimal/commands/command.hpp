#pragma once

// `/`-commands: harness control operations, dispatched from the client over the
// bidi stream and executed as CODE. They bypass the agent turn loop and the LLM
// entirely -- except LLMCommand, which deliberately does not.
//
// See ARCHITECTURE.md "`/`-command system".
//
// TWO PROPERTIES DRIVE EVERYTHING ELSE, and both are on the interface rather
// than in a table somewhere:
//
//   RunsBesideTurn()       -- may run beside a live turn, on a short-lived task.
//                             Anything else queues for the session worker and
//                             runs at a turn boundary.
//   RequiresConfirmation() -- blocks on a round-trip to the human first.
//
// Both default to the safe answer, so a command author who thinks about neither
// gets "runs at a turn boundary, no confirmation" -- which is correct for almost
// everything and never dangerous.

#include <string>
#include <string_view>
#include <unordered_map>
#include <vector>

namespace minimal::commands {

// Parsed client-side: the wire carries structured args, so the server never sees
// a raw command line it has to re-split. `raw` is everything after the command
// name, verbatim, for commands that want it unparsed.
struct CommandArgs {
    std::vector<std::string> positional;
    std::string raw;
};

// Where a CommandResult surfaces -- never the chat (docs/EXTENSIBILITY.md 4.4:
// a result is appended to no history and reaches no provider; feeding `git
// tree` or a session list to an LLM makes no sense).
enum class CommandDisplay {
    kStatus,  // ephemeral notice line; errors too, styled as errors
    kView,    // open/refresh the client view named by ViewHint()
    kSilent,  // status bar only; no transient line
};

struct CommandResult {
    // kCancelled: the user chose not to go ahead (declined a prompt the
    // command asked, or interrupted it) and nothing happened. Neither a
    // success -- for a PromptShorthandCommand kOk MEANS a turn was submitted
    // (submitted_turn below) -- nor a failure the user has to read later: a
    // client shows it transiently, never as a persistent error.
    enum class Status { kOk, kError, kCancelled };

    Status status = Status::kOk;
    std::string message;
    CommandDisplay display = CommandDisplay::kStatus;
    std::string view_hint;
    // Set by the dispatcher (command_dispatcher.cpp), never by a command
    // itself: true iff this is a successful PromptShorthandCommand result --
    // the command's own Execute already returned, but the TURN it queued
    // (SessionControl::SubmitTurn) is still running, and its output will
    // arrive as ordinary turn events on this same stream, not as part of this
    // CommandResult. A caller that stops reading the moment CommandResult
    // arrives (the headless client's ordinary rule for every OTHER
    // command) would otherwise report success and exit while that turn -- and
    // anything it does, including spawning a subagent nothing then attaches
    // to -- runs completely unobserved.
    bool submitted_turn = false;

    static CommandResult Ok(std::string message = {}) {
        CommandResult result;
        result.status = Status::kOk;
        result.message = std::move(message);
        return result;
    }
    static CommandResult Error(std::string message) {
        CommandResult result;
        result.status = Status::kError;
        result.message = std::move(message);
        return result;
    }
    static CommandResult Cancelled(std::string message) {
        CommandResult result;
        result.status = Status::kCancelled;
        result.message = std::move(message);
        return result;
    }
};

class CommandContext;  // defined in command_context.hpp; commands take it by ref

class Command {
public:
    virtual ~Command() = default;

    virtual std::string_view Name() const = 0;
    virtual std::string_view Summary() const = 0;
    virtual std::string_view Usage() const = 0;

    // Blocks on a ConfirmationBroker round-trip before Execute. For anything
    // that destroys work the user cannot get back.
    virtual bool RequiresConfirmation() const { return false; }

    // A SCHEDULING property, not a safety one: true means the command may run
    // on a short-lived task beside a live turn, so it answers while a turn is
    // in flight. Say true only when nothing it touches belongs to the turn --
    // the history, the preset and provider, the grant set, anything the worker
    // owns -- so it can never land between a tool_use and its tool_result.
    // /help and /cost read; /rename and /secret write, but the session row
    // and the secrets file, not the turn. /agent and /clear wait for the
    // boundary. It says nothing about who may run the command: every session
    // offers every command to the person in its tab.
    //
    // Defaults to false: the conservative answer is the one you get for free.
    virtual bool RunsBesideTurn() const { return false; }

    // The per-invocation answer to the same question -- RunsBesideTurn()'s
    // DisplayFor. The reader thread uses THIS to decide "answer now beside the
    // turn" vs "queue for the turn boundary", so a command whose argument-less
    // form touches nothing (bare /agent and /model only open a client picker)
    // need not make the user wait out a whole turn for it. Everything else --
    // the catalog's runs_beside_turn, sessionless dispatch -- keeps the
    // static, command-as-a-whole RunsBesideTurn().
    //
    // May only answer true for an invocation that touches nothing of the
    // turn. A command that RequiresConfirmation() is queued for the worker
    // whatever this answers (the registry's pool-deadlock refusal can check
    // the static pair only), and an LLMCommand seals it false.
    virtual bool RunsBesideTurnFor(const CommandArgs& args) const {
        (void)args;
        return RunsBesideTurn();
    }
    // Typed while a turn runs, the command PAUSES it at its next tool-call
    // return, runs at that boundary, and lets the turn continue -- rather
    // than waiting for the turn to end (Session::SubmitFenced). For a
    // command whose point is lost once the turn has moved on: /compact
    // (every LLMCommand), /reload. Meaningless with RunsBesideTurn().
    virtual bool FencesTurn() const { return false; }

    // True when the arguments may carry a credential (/secret set). The
    // client keeps such a line out of its persisted prompt history.
    virtual bool SensitiveArgs() const { return false; }

    // Whether Execute needs a live session (a non-null CommandContext session
    // ref). Defaults to true -- the safe answer: a command author who thinks
    // about neither this nor RunsBesideTurn() gets "session-bound" and can never
    // dereference a null ref. The Sessionless<> mixin below is the sanctioned
    // way to answer false; the dispatcher REFUSES a sessionless invocation of
    // anything else (DispatchSessionless), so a plain command can never see
    // context.has_session() == false.
    //
    // This is the COMMAND-level answer, not the invocation-level one. /agent
    // and /model are per-invocation (bare form lists, named form mutates), and
    // that wrinkle is owned by the CLIENT: on a sessionless tab it stages the
    // named form into the tab's pending create-options (the choice rides
    // CreateSessionRequest) and opens its own pickers for the bare form, so
    // only genuinely sessionless commands are ever dispatched sessionless.
    virtual bool RequiresSession() const { return true; }

    // Where this command's result surfaces on the client (the wire carries both
    // fields on CommandResult). The default is the ephemeral status line -- the
    // safe answer, and what every existing command keeps getting for free. A
    // View-displaying command pairs this with ViewHint(); the client falls back
    // to the status line when the hint names no view it knows.
    //
    // STATIC, args-independent metadata: describes the command in the
    // abstract, for the catalog (ListCommands/the client's /help palette),
    // where no particular invocation's args exist yet.
    virtual CommandDisplay Display() const { return CommandDisplay::kStatus; }

    // The client view id Display() == kView opens/refreshes. Empty otherwise.
    virtual std::string_view ViewHint() const { return {}; }

    // The dispatcher's actual per-invocation decision (command_dispatcher.cpp):
    // defaults to the static Display()/ViewHint() above, which is correct for
    // every command whose result always surfaces the same way. Override this
    // pair instead of Display()/ViewHint() when a command's own args change
    // where THIS invocation's result belongs -- e.g. bare "/agent" opens the
    // picker (kView), but "/agent <name>" is a direct switch with nothing to
    // show (kStatus); Display()/ViewHint() still answer kView/"agents" for the
    // catalog, since the command AS A WHOLE is view-capable.
    virtual CommandDisplay DisplayFor(const CommandArgs& args) const {
        (void)args;
        return Display();
    }
    virtual std::string_view ViewHintFor(const CommandArgs& args) const {
        (void)args;
        return ViewHint();
    }

    virtual CommandResult Execute(CommandContext& context, const CommandArgs& args) = 0;
};

// Never touches LlmProvider. The RunsBesideTurn() ones may run concurrently with a turn.
class HarnessCommand : public Command {};

// Issues a real provider request (/compact), so it needs an idle session and can
// never be RunsBesideTurn(). Split from HarnessCommand as a type rather than a flag
// because the distinction is about what the command IS, and a type cannot be
// forgotten the way a flag can.
class LLMCommand : public Command {
public:
    bool RunsBesideTurn() const final { return false; }
    // Sealed with the static answer: the provider and the history are the
    // turn's, whatever the arguments say.
    bool RunsBesideTurnFor(const CommandArgs&) const final { return false; }
    bool FencesTurn() const final { return true; }
};

// Submits an interpolated prompt AS THE USER TURN -- its own Execute enqueues
// the turn and answers with an empty kOk; the model's reply arrives as ordinary
// turn output, not as a CommandResult. The ONLY command kind whose content
// reaches the model, which is exactly why it is its own type: a prompt macro is
// an honest thing to register, not a HarnessCommand that smuggles a turn.
// (docs/EXTENSIBILITY.md 4.4.)
//
// The base contributes the contract, not the template: the kind is derivable by
// dynamic_cast for ListCommands, and SessionControl::SubmitTurn is the one
// submission path. A shorthand that produced its prompt some other way would
// break the invariant tests, not just the taxonomy.
class PromptShorthandCommand : public Command {};

// Mixin, not a closed marker subclass: `Sessionless<X>` composes with any
// command kind, so a sessionless command keeps whatever taxonomy its base
// carries (dynamic_cast<X*> still sees through it -- the same property
// ListCommands' kind derivation relies on) instead of the codebase growing one
// SessionlessHarnessCommand, SessionlessLLMCommand, ... per kind.
//
// Re-parent onto this to declare "Execute must tolerate a NULL session ref in
// CommandContext". The final keeps the taxonomy honest: a command cannot
// accidentally override itself back to session-bound. /help, /sessions,
// /secret, /memory and /mcp qualify today -- and RunsBesideTurn() must hold
// too, which the sessionless dispatch path (DispatchSessionless) enforces
// rather than trusts.
template <typename Base>
class Sessionless : public Base {
public:
    bool RequiresSession() const final { return false; }
};

}  // namespace minimal::commands
