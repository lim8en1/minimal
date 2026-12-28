#include "python_tools.hpp"

#include <algorithm>
#include <chrono>
#include <cstdint>
#include <iomanip>
#include <optional>
#include <sstream>
#include <string>

#include <re2/re2.h>

#include "minimal/common/logger.hpp"
#include "minimal/common/units.hpp"

#include "json_fields.hpp"
#include "python_env.hpp"
#include "policy.hpp"
#include "minimal/agent/policy.hpp"
#include "minimal/common/utf8.hpp"
#include "minimal/tools/policy.hpp"

namespace minimal::tools_python {
namespace {

using tools::PermissionDisclosure;
using tools::ToolResult;


constexpr std::string_view kReadScope = "read:";

std::string FirstLine(const std::string& text, std::size_t max) {
    auto end = text.find('\n');
    std::string line = text.substr(0, end == std::string::npos ? text.size() : end);
    if (line.size() > max) line = common::TruncateCodePoints(line, max) + "...";
    return line;
}

RequestHandles BuildHandles(const std::string& tool_use_id, const std::string& code,
                            tools::ToolContext& ctx) {
    RequestHandles handles;
    handles.tool_use_id = tool_use_id;
    handles.label = FirstLine(code, tools::kTaskLabelChars);
    handles.schedule_injection = ctx.schedule_injection;
    handles.emit_task_event = ctx.emit_task_event;
    handles.emit_output = ctx.emit_output;
    handles.session_lifetime = ctx.session_lifetime;
    handles.project_root = ctx.project_root;
    handles.session_id = ctx.session_id;
    return handles;
}

// The preset's python slice, or nullopt when it is malformed. The detail
// names the operator's config (file, keys, values), so it goes to the log
// only; the model is told the environment cannot be set up.
std::optional<PythonSlice> SliceFor(const tools::ToolContext& ctx) {
    try {
        return ParseSlice(ctx.tool_config);
    } catch (const std::exception& e) {
        ctx.logger.warn("python_exec refused: {}", e.what());
        return std::nullopt;
    }
}

constexpr const char* kBadSliceText =
    "python_exec cannot run: this agent's Python environment settings are invalid, so every "
    "call fails the same way. Do not retry; tell the user (the server log has the reason).";

// What the per-exec diff still has to install: its additive specs, less the
// ones an earlier ensure on this interpreter failed to install -- retried by
// a fresh interpreter, never by every call.
std::vector<std::string> StillToInstall(const std::shared_ptr<Interpreter>& interp,
                                        std::vector<std::string> additive) {
    const auto failed = interp->FailedInstalls();
    std::erase_if(additive, [&](const std::string& spec) {
        return std::find(failed.begin(), failed.end(), spec) != failed.end();
    });
    return additive;
}

std::string Join(const std::vector<std::string>& items) {
    std::string out;
    for (std::size_t i = 0; i < items.size(); ++i) {
        if (i != 0) out += ", ";
        out += items[i];
    }
    return out;
}

// The code a python_exec prompt approves, shown in full up to a bound: the
// summary's first line hides everything after it, and the operator consents
// to what runs, not to its opening line. Past the bound it says how much it
// left out, so a truncated preview never reads as the whole program.
std::string CodePreview(const std::string& code) {
    const std::string bounded = common::TruncateUtf8Bytes(code, kPermissionCodePreviewBytes);
    std::string out;
    std::size_t shown = 0;  // bytes of `code` the preview covers
    std::size_t lines = 0;
    while (shown < bounded.size() && lines < kPermissionCodePreviewLines) {
        const auto newline = bounded.find('\n', shown);
        const auto end = newline == std::string::npos ? bounded.size() : newline;
        out.append(bounded, shown, end - shown);
        out += '\n';
        ++lines;
        shown = newline == std::string::npos ? end : end + 1;
    }
    if (shown < code.size()) {
        out += "… " + std::to_string(code.size() - shown) + " more bytes of code not shown\n";
    }
    return out;
}

// The one-time advisory for declared entries that were NOT installed because
// the shared venv already carries a different spec for the same name.
std::string ConflictNotice(const std::vector<std::string>& conflicts,
                           const tools::ToolContext& ctx) {
    return "[declared conflict: " + Join(conflicts) +
           " -- not installed: the project venv is shared, and re-versioning it would change "
           "the environment under code that already imported the other version. Install "
           "manually, or " + ctx.ResolveToolReferences("{tool:python_exec}") +
           "(clean=true) once no other session depends on it]";
}

// How an async (or demoted) request's result reaches the model, worded once
// for the `timeout` description and every ack: a separate User-role
// <task-result> message (llm::MakeTaskResultMessage), never a second
// tool_result, so a model told "tool result" waits for something that never
// comes. When the session is idle it lands in the next turn -- the one
// background_wake starts, or the next user prompt. `tool_use_id` empty = the
// description's placeholder. It holds a tool reference: the description's is
// rendered with every definition, an ack's through StillRunning below.
std::string ResultDelivery(const std::string& tool_use_id) {
    return "When it finishes, the result arrives as a separate <task-result tool_use_id=\"" +
           (tool_use_id.empty() ? std::string("...") : tool_use_id) +
           "\" status=\"ok|error\"> message -- not a user message, and not this call's "
           "result; if you end your turn first, it arrives in the next turn. If "
           "{tool:wait_task} is among your tools, calling it with the task's id returns the "
           "result inside this turn instead.";
}

// A model with nothing else to do burns rounds polling a task whose result is
// delivered anyway. Names no wait_task: it always follows ResultDelivery,
// which offers it only to a model that has it. The other companions are
// conditional too: a preset may grant python_exec without them.
constexpr char kNoPolling[] =
    "Do not poll in a loop: do other work or end your turn; check progress with "
    "{tool:python_output}, if you have it, only when you need a mid-run value.";
constexpr char kInterruptHint[] = " {tool:python_interrupt}, if you have it, stops it.";

// What an ack says about a request that keeps running: how its result
// arrives, not to poll, and how to stop it -- with the tool references in
// that text resolved for this call.
std::string StillRunning(const tools::ToolContext& ctx, bool interruptible) {
    return ctx.ResolveToolReferences(ResultDelivery(ctx.tool_use_id) + " " + kNoPolling +
                                     (interruptible ? kInterruptHint : ""));
}

}  // namespace

// --- python_exec -----------------------------------------------------------------

namespace {

class PythonExecTool : public tools::Tool {
public:
    PythonExecTool(std::shared_ptr<const common::LiveValue<PythonSettings>> live, InterpreterStore& store)
        : live_(std::move(live)), store_(store) {
        spec_.name = "python_exec";
        spec_.definition.name = "python_exec";
        spec_.definition.description =
            "Run code in this session's persistent Python interpreter: state (globals, "
            "imports, live connections) survives across calls and turns. Companion tools, "
            "where you have them: {tool:python_output} (check on running work), "
            "{tool:python_interrupt} (stop it), {tool:python_input} (feed stdin). The "
            "environment is shared per project: "
            "<project_root>/.venv, created on demand when this session is set up with "
            "packages. The interpreter starts on .venv/bin/python when it exists or the session "
            "has packages set up, on system python otherwise; its [started ...] note says which. "
            "A missing package "
            "(ModuleNotFoundError): install it into that venv from the project root -- `uv pip "
            "install --python .venv/bin/python <pkg>`, or `.venv/bin/python -m pip install "
            "<pkg>` without uv -- with a shell tool, or subprocess inside {tool:python_exec}; "
            "create the venv first (`uv venv`, or `python3 -m venv .venv`) if it does not exist. "
            "An interpreter on .venv/bin/python imports the package at once (call "
            "importlib.invalidate_caches() if the import still fails); one on system python "
            "needs clean=true, which restarts it into the venv (state is lost). All times are "
            "SECONDS.";
        spec_.definition.input_schema = nlohmann::json{
            {"type", "object"},
            {"properties",
             {{"code",
               {{"type", "string"},
                {"description", "Python source to execute in the persistent interpreter. A "
                                "trailing expression's value is returned as the result."}}},
              {"timeout",
               {{"type", "integer"},
                // Opens with the contrast: a model used to bash's kill
                // deadline omits this for print(x) and gets "py-N started".
                {"description",
                 "Seconds to wait for the result -- unlike {tool:bash}'s timeout, this never stops "
                 "the code (max_runtime does). Pass one (e.g. 30) for code you expect to finish "
                 "soon; a configured ceiling may shorten the wait. 0 or omitted: returns "
                 "'py-N started' immediately. If the wait ends first, the call returns 'still "
                 "running' and the code keeps going. " +
                     ResultDelivery("")}}},
              {"max_runtime",
               {{"type", "integer"},
                {"description",
                 "Kill deadline in seconds, counted from when the code starts running (queue "
                 "time excluded). Omitted = the configured default; 0 = unlimited. On expiry "
                 "the request is interrupted; if it ignores the interrupt, the whole "
                 "interpreter is hard-killed and its state is LOST -- the only timer that "
                 "destroys anything."}}},
              {"clean",
               {{"type", "boolean"},
                {"description", "Restart the interpreter before running: all previous state "
                                "is discarded (your explicit choice -- the recovery for a "
                                "wedged interpreter, e.g. a stuck non-interruptible C "
                                "call)."}}}}},
            {"required", {"code"}}};
    }

    const tools::ToolSpec& spec() const override { return spec_; }
    std::string_view config_namespace() const override { return "python"; }
    bool parallel_safe() const override { return false; }

    // alt+b: a sync wait demotes to async delivery, exactly like its deadline.
    bool backgroundable() const override { return true; }

    std::string Summary(const nlohmann::json& input) const override {
        return ">>> " + FirstLine(StringField(input, "code"), kSummaryChars);
    }

    PermissionDisclosure Disclose(const nlohmann::json& input,
                                  const tools::ToolContext& ctx) const override {
        PermissionDisclosure disclosure;
        const auto code = StringField(input, "code");
        disclosure.summary = "python_exec: " + FirstLine(code, agent::kPermissionPreviewChars);
        disclosure.preview = CodePreview(code);
        // The interpreter the invocation would run in, resolved without I/O
        // side effects beyond an exists() probe -- the same lower-bound rule
        // as bash's disclosure: it names what will run.
        // A live interpreter runs its own binary -- unless clean=true, which
        // erases it before execute() spawns the plan's (the venv's python
        // whenever the plan wants the venv): a grant held for the old binary
        // must not cover a different one.
        // A malformed slice: execute() refuses the call, so the prompt shows
        // the code and the binary of a plain environment.
        const auto plan = MakeEnvPlan(ctx.project_root, SliceFor(ctx).value_or(PythonSlice{}), S());
        std::shared_ptr<Interpreter> interp;
        if (!BoolField(input, "clean")) interp = store_.Find(ctx.session_id);
        std::string binary;
        // What the call may pip-install into the shared venv first: the
        // operator approves that too, and a preset's declared packages are
        // otherwise invisible at the prompt.
        std::vector<std::string> installs;
        if (interp && interp->alive()) {
            binary = interp->config().python_path;
            if (!interp->config().venv.empty()) {
                installs =
                    StillToInstall(interp, ClassifyDiff(plan.declared, interp->Declared()).additive);
            } else if (plan.wants_venv) {
                installs = plan.declared;
            }
        } else {
            binary = ResolveInterpreterBinary(plan);
            if (plan.wants_venv) installs = plan.declared;
        }
        if (!installs.empty()) {
            disclosure.preview += "[installs into the project venv if missing: " + Join(installs) +
                                  "]\n";
        }
        disclosure.grants.push_back({"python_exec:" + binary, binary + " *"});
        // A live interpreter that exits before execute() is replaced by the
        // plan's binary: when that is another one, the approval names it too.
        if (const std::string restart = ResolveInterpreterBinary(plan); restart != binary) {
            disclosure.grants.push_back({"python_exec:" + restart, restart + " *"});
        }
        disclosure.complete = true;
        return disclosure;
    }

    ToolResult execute(const nlohmann::json& input, tools::ToolContext& ctx) override {
        const auto code_it = input.find("code");
        if (code_it == input.end() || !code_it->is_string() || code_it->get<std::string>().empty()) {
            return Error("python_exec requires a non-empty 'code' string");
        }
        const auto code = code_it->get<std::string>();
        if (code.size() > kMaxCodeBytes) {
            return Error("code exceeds " + std::to_string(kMaxCodeBytes) + " bytes; " +
                         ctx.ResolveToolReferences("write it to a file with the {tool:write} tool "
                                                   "and exec the file instead"));
        }
        // Both feed `now() + std::chrono::seconds(N)`: clamped (see
        // kMaxSaneRuntimeSeconds).
        std::int64_t timeout = 0;
        if (auto it = input.find("timeout"); it != input.end() && it->is_number_integer() &&
                                                it->get<std::int64_t>() >= 0) {
            timeout = std::min(it->get<std::int64_t>(), kMaxSaneRuntimeSeconds);
        }
        // The request's own kill deadline: absent -> the operator's setting
        // (default unlimited); explicit 0 = unlimited; negative is ignored.
        std::int64_t max_runtime = S().background_max_runtime;
        if (auto it = input.find("max_runtime"); it != input.end() && it->is_number_integer() &&
                                                       it->get<std::int64_t>() >= 0) {
            max_runtime = std::min(it->get<std::int64_t>(), kMaxSaneRuntimeSeconds);
        }
        const bool clean = BoolField(input, "clean");

        const auto parsed = SliceFor(ctx);
        if (!parsed) return Error(kBadSliceText);
        const auto& slice = *parsed;
        const auto plan = MakeEnvPlan(ctx.project_root, slice, S());

        // Whether clean=true threw away a live interpreter: a failed start
        // afterwards must not claim nothing was lost.
        bool discarded = false;
        if (clean) {
            const auto old = store_.Find(ctx.session_id);
            discarded = old && old->alive();
            store_.Erase(ctx.session_id, "clean restart requested");
        }

        auto interp = store_.Find(ctx.session_id);
        std::string advisory;
        if (!interp || !interp->alive()) {
            std::string start_error;
            interp = Start(plan, ctx, &advisory, &start_error, discarded);
            if (!interp) return Error(start_error);
        } else {
            const auto diff_error = ApplyDiff(interp, plan, ctx, &advisory);
            if (!diff_error.empty()) return Error(diff_error);
        }

        const bool async = timeout == 0;
        std::string submit_error;
        std::size_t ahead = 0;
        const auto id = interp->Submit(code, async, BuildHandles(ctx.tool_use_id, code, ctx),
                                       &submit_error, max_runtime, &ahead);
        if (!id) {
            return Error(submit_error +
                         ctx.ResolveToolReferences("\nThe interpreter is gone; the next "
                                                   "{tool:python_exec} starts a fresh one."));
        }
        const std::string queued =
            ahead == 0 ? "" : " Queued behind " + std::to_string(ahead) + " running/queued request(s).";

        if (async) {
            std::string ack = *id + " started. " + StillRunning(ctx, /*interruptible=*/true) +
                              queued;
            if (max_runtime > 0) ack += " Deadline: " + std::to_string(max_runtime) + "s.";
            return Ok(ack + advisory);
        }

        std::int64_t wait = timeout;
        if (S().sync_wait_ceiling > 0 && wait > S().sync_wait_ceiling) {
            wait = S().sync_wait_ceiling;
        }
        const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(wait);
        RequestOutcome outcome;
        switch (interp->WaitSync(*id, ctx.cancel_token, deadline, &outcome,
                                 [&ctx] { return ctx.BackgroundRequested(); })) {
            case Interpreter::WaitOutcome::kCompleted: {
                ToolResult result;
                result.is_error = !outcome.ok;
                auto spill = tools::ToolOutputSpill::For(ctx);
                result.content_text =
                    FormatOutcome(*id, outcome, ahead, S().max_output_bytes, &spill) + advisory;
                return result;
            }
            case Interpreter::WaitOutcome::kDemoted:
                return Ok(*id + " is still running after " + std::to_string(wait) + "s. " +
                          StillRunning(ctx, /*interruptible=*/true) + queued + advisory);
            case Interpreter::WaitOutcome::kBackgrounded:
                return Ok(*id + " was moved to the background by the user; it continues in the "
                                "interpreter. " +
                          StillRunning(ctx, /*interruptible=*/true) + advisory);
            case Interpreter::WaitOutcome::kCancelled:
                return Ok(*id + " was cancelled while waiting; it continues in the "
                                "interpreter. " +
                          StillRunning(ctx, /*interruptible=*/false) + advisory);
            case Interpreter::WaitOutcome::kDead:
            default:
                return Error(*id + " was lost: the interpreter died before replying. " +
                             ctx.ResolveToolReferences(
                                 "The next {tool:python_exec} starts a fresh one."));
        }
    }

private:
    static ToolResult Ok(std::string text) { return ToolResult{false, std::move(text)}; }
    static ToolResult Error(std::string text) { return ToolResult{true, std::move(text)}; }

    // (Re)start: materialize the environment, spawn, register. For a venv
    // plan the whole sequence runs under the project install lock, so the
    // "what do other sessions depend on" check and this interpreter's
    // registration are atomic with respect to every other session's.
    std::shared_ptr<Interpreter> Start(const EnvPlan& plan, tools::ToolContext& ctx,
                                       std::string* advisory, std::string* error,
                                       bool discarded) {
        std::unique_lock<std::mutex> project_lock;
        std::vector<std::string> record = plan.declared;
        std::string note;
        std::vector<std::string> conflicts;
        if (plan.wants_venv) {
            project_lock = ProjectInstallMutex::Instance().Lock(plan.project_root);
            const auto shared = ResolveAgainstShared(
                plan.declared, store_.DeclaredInProject(plan.project_root, ctx.session_id));
            EnvPlan install_plan = plan;
            install_plan.declared = shared.install;
            std::string ensure_error;
            note = EnsureEnvironment(install_plan, S(), ctx.logger, &ensure_error);
            if (!ensure_error.empty()) {
                // The installer's output and the declared specs are the
                // operator's: logged, never in the model's text.
                ctx.logger.error("session {}: preparing the python environment failed: {}",
                                 ctx.session_id, ensure_error);
                *error = std::string("could not prepare the python environment") +
                         (discarded ? "\nThe interpreter was not started; the previous one's "
                                      "state was already discarded by clean=true."
                                    : "\nThe interpreter was not started; nothing was lost.") +
                         ctx.ResolveToolReferences(
                             "\nDo not retry {tool:python_exec} for this: tell the user (the "
                             "server log has the reason).");
                return nullptr;
            }
            record = shared.record;
            conflicts = shared.conflicts;
        }
        InterpreterConfig config;
        config.python_path = ResolveInterpreterBinary(plan);
        config.cwd = ctx.project_root;
        config.venv = plan.wants_venv ? plan.venv : std::filesystem::path{};
        config.declared = record;
        config.env = BuildChildEnv(plan, S());
        config.session_lifetime = ctx.session_lifetime;
        std::string spawn_error;
        auto interp = Interpreter::Spawn(config, S(), ctx.logger, &spawn_error);
        if (!interp) {
            // Why it failed names the configured interpreter path: the
            // operator's, in the log. The model can only stop and say so
            // (docs/PLUGINS.md "What a tool tells the model").
            // Spawn's own error names the path when exec could not find it;
            // the handshake timeout does not.
            const bool named = spawn_error.find(config.python_path) != std::string::npos;
            ctx.logger.error("python[{}]: failed to start the interpreter{}: {}", ctx.session_id,
                             named ? std::string() : " (" + config.python_path + ")",
                             spawn_error);
            *error = "the Python interpreter could not be started, so nothing ran -- tell the "
                     "user (the server log has the reason)";
            return nullptr;
        }
        store_.Add(ctx.session_id, interp);
        // Which kind of interpreter, not where it lives: the system one's
        // path is the operator's `python` setting.
        *advisory = "[started " + interp->version() +
                    (config.venv.empty() ? " (system python)" : " in the project venv") +
                    (note.empty() ? "]" : "; " + note + "]");
        if (!conflicts.empty() && interp->NoticeShown("declared_conflict")) {
            *advisory += " " + ConflictNotice(conflicts, ctx);
        }
        return interp;
    }

    // The per-exec comparison (the preset switch machinery). Empty error
    // string = proceed; `advisory` gains the result-text notes.
    std::string ApplyDiff(const std::shared_ptr<Interpreter>& interp, const EnvPlan& plan,
                          tools::ToolContext& ctx, std::string* advisory) {
        auto diff = ClassifyDiff(plan.declared, interp->Declared());
        diff.additive = StillToInstall(interp, std::move(diff.additive));
        std::string text;
        if (!interp->config().venv.empty()) {
            std::vector<std::string> conflicts;
            // Same name, different spec than THIS interpreter runs: the old
            // version is already imported here, so never re-version it.
            for (const auto& c : diff.conflicts) conflicts.push_back(c);
            if (!diff.additive.empty()) {
                const auto project_lock = ProjectInstallMutex::Instance().Lock(plan.project_root);
                const auto shared = ResolveAgainstShared(
                    diff.additive, store_.DeclaredInProject(plan.project_root, ctx.session_id));
                std::string install_error;
                const auto note = EnsurePackages(ctx.project_root, plan.venv_python,
                                                 shared.install, S(), ctx.logger,
                                                 &install_error);
                if (!install_error.empty()) {
                    // The details (the installer's output, the declared
                    // specs) are the operator's: the log has them.
                    ctx.logger.error("session {}: installing newly declared packages failed: {}",
                                     ctx.session_id, install_error);
                    // Not retried on every call: the next one runs without
                    // them (a clean=true restart tries again), so installing
                    // them by hand is a way forward, not a loop. Recorded as
                    // failed, not declared: they are not installed, and no
                    // conflict check may count them.
                    interp->AdoptFailedInstalls(diff.additive);
                    return "installing the packages newly set up for this session failed, and "
                           "this code did not run. The interpreter and its state are untouched, "
                           "and the next call runs without those packages: install what you "
                           "need into the venv yourself as the description says, or tell the "
                           "user (the server log has the reason).";
                }
                interp->AdoptDeclared(shared.record);
                text += note.empty() ? "" : "[" + note + "]";
                for (const auto& c : shared.conflicts) conflicts.push_back(c);
            }
            if (!conflicts.empty() && interp->NoticeShown("declared_conflict")) {
                text += (text.empty() ? "" : " ") + ConflictNotice(conflicts, ctx);
            }
        } else if (plan.wants_venv) {
            // Bare interpreter, but the environment now wants the venv (the
            // preset declares packages, or .venv appeared). Materialize it for
            // the restart; the RUNNING interpreter cannot use it. One-shot per
            // interpreter: without the gate the full venv creation + install
            // re-ran on EVERY call until clean=true.
            if (interp->NoticeShown("bare_drift")) {
                const auto project_lock = ProjectInstallMutex::Instance().Lock(plan.project_root);
                const auto shared = ResolveAgainstShared(
                    plan.declared, store_.DeclaredInProject(plan.project_root, ctx.session_id));
                EnvPlan install_plan = plan;
                install_plan.declared = shared.install;
                std::string ensure_error;
                EnsureEnvironment(install_plan, S(), ctx.logger, &ensure_error);
                if (!ensure_error.empty()) {
                    // No advisory: clean=true would only meet the same
                    // failure, and the next fresh start reports it itself.
                    ctx.logger.warn("python[{}]: venv materialization failed: {}", ctx.session_id,
                                    ensure_error);
                } else {
                    text += ctx.ResolveToolReferences(
                        "[this interpreter runs system python; the project venv now exists -- "
                        "{tool:python_exec}(clean=true) to move into it]");
                }
            }
        }
        *advisory += text.empty() ? "" : " " + text;
        return {};
    }

    // The current settings: a reconfigure swaps them between calls.
    PythonSettings S() const { return *live_->Get(); }
    std::shared_ptr<const common::LiveValue<PythonSettings>> live_;
    InterpreterStore& store_;
    tools::ToolSpec spec_;
};

}  // namespace

// --- python_interrupt --------------------------------------------------------------

namespace {

class PythonInterruptTool : public tools::Tool {
public:
    PythonInterruptTool(PythonSettings settings, InterpreterStore& store)
        : settings_(std::move(settings)), store_(store) {
        spec_.name = "python_interrupt";
        spec_.definition.name = "python_interrupt";
        spec_.definition.description =
            "Stop work in this session's Python interpreter.\n"
            "kill = false (default): send SIGINT -- the currently-running request fails with "
            "KeyboardInterrupt and the interpreter SURVIVES with all its state. Queued requests "
            "then run. Reports whether the interrupt landed (a non-interruptible C extension "
            "may not react).\n"
            "kill = true: terminate the whole interpreter process group (SIGTERM, then SIGKILL "
            "if it lingers). All state is lost (explicit choice); pending requests fail; the "
            "next {tool:python_exec} starts fresh. Use it when the interrupt does not land, e.g. "
            "a request stuck inside a non-interruptible C call.";
        spec_.definition.input_schema = nlohmann::json{
            {"type", "object"},
            {"properties",
             {{"kill",
               {{"type", "boolean"},
                {"description",
                 "false (default): interrupt the running request, keep the interpreter and its "
                 "state. true: kill the entire interpreter; all state is lost."}}}}}};
    }

    const tools::ToolSpec& spec() const override { return spec_; }
    std::string_view config_namespace() const override { return "python"; }
    bool parallel_safe() const override { return false; }

    // The base disclosure is the bare tool name, which hides the one thing
    // the operator is choosing between: a recoverable SIGINT or the end of
    // the interpreter and all its state. No grants: each call asks.
    PermissionDisclosure Disclose(const nlohmann::json& input,
                                  const tools::ToolContext& ctx) const override {
        (void)ctx;
        PermissionDisclosure disclosure;
        disclosure.summary =
            BoolField(input, "kill")
                ? "python_interrupt: KILL the interpreter (all its state is lost)"
                : "python_interrupt: SIGINT the running request (the interpreter survives)";
        return disclosure;
    }

    ToolResult execute(const nlohmann::json& input, tools::ToolContext& ctx) override {
        const bool kill = BoolField(input, "kill");
        auto interp = store_.Find(ctx.session_id);
        if (!interp || !interp->alive()) {
            return ToolResult{true, "no python interpreter is running in this session"};
        }
        if (kill) {
            store_.Erase(ctx.session_id, "killed by python_interrupt(kill=true)");
            return ToolResult{
                false, ctx.ResolveToolReferences(
                           "interpreter killed; all state discarded. The next {tool:python_exec} "
                           "starts a fresh interpreter in the current environment.")};
        }
        // Captured BEFORE SoftInterrupt, not after: see ProgressSnapshot's
        // comment for why the order matters.
        const auto baseline = interp->Progress();
        interp->SoftInterrupt();
        switch (interp->WaitForInterrupt(baseline, std::chrono::seconds(settings_.grace_seconds),
                                         ctx.cancel_token)) {
            case Interpreter::InterruptOutcome::kResponse:
                return ToolResult{false,
                                  "interrupt delivered: the running request failed with "
                                  "KeyboardInterrupt; the interpreter and its state survive. "
                                  "Queued requests continue."};
            case Interpreter::InterruptOutcome::kIdleInterrupt:
                return ToolResult{false, "nothing was running; the interpreter is idle and "
                                         "unaffected"};
            case Interpreter::InterruptOutcome::kDied:
                return ToolResult{
                    true, ctx.ResolveToolReferences(
                              "the interpreter died after the interrupt; all state is lost. The "
                              "next {tool:python_exec} starts a fresh interpreter.")};
            case Interpreter::InterruptOutcome::kCancelled:
                return ToolResult{true, "SIGINT sent, but the wait for its effect was cancelled; "
                                        "whether it landed is unknown"};
            case Interpreter::InterruptOutcome::kNoReaction:
            default:
                return ToolResult{
                    true, "SIGINT sent but no reaction within " +
                              std::to_string(settings_.grace_seconds) +
                              "s -- likely a non-interruptible C extension. Use kill=true to "
                              "stop it (all state is lost)."};
        }
    }

private:
    PythonSettings settings_;
    InterpreterStore& store_;
    tools::ToolSpec spec_;
};

}  // namespace

std::unique_ptr<tools::Tool> MakePythonExecTool(std::shared_ptr<const common::LiveValue<PythonSettings>> live,
                                                InterpreterStore& store) {
    return std::make_unique<PythonExecTool>(std::move(live), store);
}

std::unique_ptr<tools::Tool> MakePythonExecTool(PythonSettings settings, InterpreterStore& store) {
    return MakePythonExecTool(
        std::make_shared<common::LiveValue<PythonSettings>>(std::move(settings)), store);
}

// --- python_output -----------------------------------------------------------------

namespace {

class PythonOutputTool : public tools::Tool {
public:
    PythonOutputTool(PythonSettings settings, InterpreterStore& store)
        : settings_(std::move(settings)), store_(store) {
        spec_.name = "python_output";
        // Pure read of the plugin's own buffers: nothing runs, nothing is
        // written -- polling must not cost a permission prompt.
        spec_.definition.name = "python_output";
        spec_.definition.description =
            "Check on work running in this session's Python interpreter, without blocking. "
            "A task's result is delivered on its own when it finishes: do not call this in a "
            "loop -- only when you need a mid-run value.\n"
            "No arguments (or scope='all'): one status line per task -- running (age, live "
            "output size), queued behind N, or finished (ok/failed, runtime).\n"
            "task_id + scope: that task's output. scope is 'top:N', 'tail:N', or "
            "'read:OFFSET,LENGTH' -- byte-offset slices of the task's output stream (a running "
            "task's live ring; a finished task's final stdout capture). Responses carry the "
            "stream total and the next read for paging; output that fell out of a running "
            "task's ring comes back as an explicit '[..., N bytes lost ...]' marker.\n"
            "grep (optional): an RE2 regex (no lookarounds or backreferences) matched against "
            "each line of the sliced text separately; each matching line is prefixed with "
            "[its byte offset in the stream], usable as a read: OFFSET. Lost-bytes markers "
            "are never matched.";
        spec_.definition.input_schema = nlohmann::json{
            {"type", "object"},
            {"properties",
             {{"task_id",
               {{"type", "string"},
                {"description", "A py-N id from {tool:python_exec}'s acknowledgment. Omit to list "
                                "all tasks."}}},
              {"scope",
               {{"type", "string"},
                {"description", "'all' (list tasks), or with task_id: 'top:N', 'tail:N' "
                                "(default: tail:8192), 'read:OFFSET,LENGTH'."}}},
              {"grep",
               {{"type", "string"},
                {"description", "RE2 regex matched against each line of the sliced output; "
                                "matching lines carry their stream byte offsets."}}}}}};
    }

    const tools::ToolSpec& spec() const override { return spec_; }
    std::string_view config_namespace() const override { return "python"; }
    bool parallel_safe() const override { return false; }

    ToolResult execute(const nlohmann::json& input, tools::ToolContext& ctx) override {
        const nlohmann::json args =
            input.is_object() ? input : nlohmann::json::object();
        auto interp = store_.Find(ctx.session_id);
        if (!interp || !interp->alive()) {
            return Error("no python interpreter is running in this session");
        }
        const auto task_id = StringField(args, "task_id");
        const auto scope = StringField(args, "scope");
        const auto grep = StringField(args, "grep");

        // Listing: every task, one line each (plus the running task's tail --
        // the thing a poll is usually for).
        if (task_id.empty() && (scope.empty() || scope == "all")) {
            const auto tasks = interp->TaskStatuses();
            if (tasks.empty()) {
                return Ok("no python tasks in this session");
            }
            std::string text;
            for (const auto& t : tasks) {
                if (!text.empty()) text += "\n";
                switch (t.state) {
                    case TaskStatus::State::kRunning:
                        text += t.id + " -- running " + Seconds(t.seconds) + ", " +
                                Bytes(t.stream_total) + " output so far";
                        if (t.max_runtime > 0) text += ", deadline " + std::to_string(t.max_runtime) + "s";
                        break;
                    case TaskStatus::State::kQueued:
                        text += t.id + " -- queued behind " + std::to_string(t.queued_behind) +
                                " request(s)";
                        break;
                    case TaskStatus::State::kFinished:
                        text += t.id + " -- finished (" + (t.ok ? "ok" : "failed") + ") in " +
                                Seconds(t.seconds);
                        break;
                }
            }
            // The running task's tail: live progress without a second call.
            for (const auto& t : tasks) {
                if (t.state != TaskStatus::State::kRunning) continue;
                const auto tail = interp->ReadTaskOutput(
                    t.id, t.stream_total > kListOutputTailBytes ? t.stream_total - kListOutputTailBytes : 0,
                    kListOutputTailBytes);
                if (!tail.slice.text.empty()) {
                    text += "\n--- " + t.id + " output (tail) ---\n" + tail.slice.text;
                }
                break;
            }
            return Ok(text);
        }

        if (task_id.empty()) {
            return Error("scope '" + scope + "' needs a task_id (or omit scope to list tasks)");
        }

        // One task's output, sliced by absolute byte offset.
        std::uint64_t offset = 0;
        std::size_t length = kDefaultOutputTailBytes;
        std::string scope_note = "tail 8192";
        if (scope.empty() || scope.rfind("tail:", 0) == 0) {
            const auto total = interp->ReadTaskOutput(task_id, 0, 0).slice.total;
            const auto n = ParseCount(scope, kDefaultOutputTailBytes);
            const auto begin = total > n ? total - n : 0;
            offset = begin;
            length = static_cast<std::size_t>(total - begin);
            scope_note = "tail " + std::to_string(n);
        } else if (scope.rfind("top:", 0) == 0) {
            length = static_cast<std::size_t>(ParseCount(scope, kDefaultOutputTailBytes));
            scope_note = "top " + std::to_string(length);
        } else if (scope.starts_with(kReadScope)) {
            // 'read:OFFSET,LENGTH' is documented; 'read:OFFSET:LENGTH' is the
            // obvious misspelling and means the same thing.
            const auto sep = scope.find_first_of(",:", kReadScope.size());
            if (sep == std::string::npos) {
                return Error("scope 'read:' takes 'read:<offset>,<length>'");
            }
            offset = ParseCount(scope.substr(kReadScope.size(), sep - kReadScope.size()), 0);
            length = static_cast<std::size_t>(ParseCount(scope.substr(sep + 1), 0));
            scope_note = "read " + std::to_string(offset) + "+" + std::to_string(length);
        } else {
            // 'all' lands here only with a task_id: it lists tasks, so the
            // error does not offer it as a slice.
            return Error("unknown scope '" + scope +
                         "' for a task_id (expected 'top:N', 'tail:N', or 'read:OFFSET,LENGTH'; "
                         "omit task_id to list tasks)");
        }

        const auto read = interp->ReadTaskOutput(task_id, offset, length);
        if (!read.found) {
            return Error("no such task: " + task_id +
                         ctx.ResolveToolReferences(" (it may be older than the last few "
                                                   "completions; {tool:python_output} with no "
                                                   "arguments lists what is tracked)"));
        }

        std::string text;
        // The task's state line comes free from the listing scan.
        for (const auto& t : interp->TaskStatuses()) {
            if (t.id == task_id) {
                switch (t.state) {
                    case TaskStatus::State::kRunning:
                        text = task_id + " -- running " + Seconds(t.seconds);
                        break;
                    case TaskStatus::State::kQueued:
                        text = task_id + " -- queued behind " + std::to_string(t.queued_behind) +
                               " request(s); no output yet";
                        break;
                    case TaskStatus::State::kFinished:
                        text = task_id + " -- finished (" + (t.ok ? "ok" : "failed") + ") in " +
                               Seconds(t.seconds);
                        break;
                }
                break;
            }
        }
        if (text.empty()) text = task_id;
        text += "\n[scope " + scope_note + "; stream " + std::to_string(read.slice.total) +
                " bytes; showing " + std::to_string(offset) + ".." +
                std::to_string(read.slice.next) + (read.finished ? " of the final capture" : "") +
                "]";
        if (read.slice.lost > 0) {
            text += "\n[" + std::to_string(read.slice.lost) +
                    " bytes inside this range are no longer retained]";
        }

        std::string body = read.slice.text;
        if (!grep.empty()) {
            // RE2, not std::regex: `grep` is model-authored, and RE2 is the
            // linear-time guarantee that decision rests on (see
            // tools-search/CMakeLists.txt). std::regex offers neither a
            // linear-time bound (catastrophic backtracking on a pattern like
            // `(a+)+$`) nor a bounded call stack (both libstdc++ and libc++
            // implement matching recursively), and this method's own
            // try/catch only ever caught regex_error -- it caught neither.
            const re2::RE2 matcher(grep);
            if (!matcher.ok()) {
                return Error("bad grep regex: " + matcher.error());
            }
            std::string filtered;
            std::size_t pos = 0;
            while (pos < body.size()) {
                const auto nl = body.find('\n', pos);
                const auto line_end = nl == std::string::npos ? body.size() : nl + 1;
                const std::string_view line(body.data() + pos, line_end - pos);
                if (read.slice.InMarker(pos)) {
                    // A gap marker is not output: its "offset" would point
                    // into the dropped range, which no read: can return.
                } else if (re2::RE2::PartialMatch(re2::StringPiece(line.data(), line.size()), matcher)) {
                    // Stream offsets, not slice offsets: directly usable as
                    // a read: offset, also past a gap marker (whose bytes
                    // are not stream bytes).
                    filtered += "[" + std::to_string(read.slice.StreamOffsetAt(offset, pos)) +
                                "] " + std::string(line);
                    if (filtered.back() != '\n') filtered += "\n";
                }
                pos = line_end;
            }
            body = filtered.empty() ? "(no matches)" : filtered;
        }
        if (body.empty()) body = "(no output in this range)";
        text += "\n" + body;
        if (read.slice.next < read.slice.total) {
            const auto page = length > 0 ? length : kDefaultOutputTailBytes;
            text += "\n[next: read:" + std::to_string(read.slice.next) + "," +
                    std::to_string(page) + "]";
        }
        return Ok(text);
    }

private:
    static ToolResult Ok(std::string text) { return ToolResult{false, std::move(text)}; }
    static ToolResult Error(std::string text) { return ToolResult{true, std::move(text)}; }
    static std::string Seconds(double s) {
        std::ostringstream out;
        out << std::fixed << std::setprecision(1) << s << "s";
        return out.str();
    }
    static std::string Bytes(std::uint64_t n) {
        std::ostringstream out;
        if (n >= common::kMiB) {
            out << std::fixed << std::setprecision(1)
                << (static_cast<double>(n) / static_cast<double>(common::kMiB)) << " MiB";
        } else if (n >= common::kKiB) {
            out << std::fixed << std::setprecision(1)
                << (static_cast<double>(n) / static_cast<double>(common::kKiB)) << " KiB";
        } else {
            out << n << " B";
        }
        return out.str();
    }
    static std::uint64_t ParseCount(const std::string& text, std::uint64_t fallback) {
        auto first = text.find_first_of("0123456789");
        if (first == std::string::npos) return fallback;
        auto last = text.find_first_not_of("0123456789", first);
        try {
            return static_cast<std::uint64_t>(std::stoull(text.substr(first, last)));
        } catch (...) {
            return fallback;
        }
    }

    PythonSettings settings_;
    InterpreterStore& store_;
    tools::ToolSpec spec_;
};

}  // namespace

// --- python_input ------------------------------------------------------------------

namespace {

class PythonInputTool : public tools::Tool {
public:
    PythonInputTool(PythonSettings settings, InterpreterStore& store)
        : settings_(std::move(settings)), store_(store) {
        spec_.name = "python_input";
        spec_.definition.name = "python_input";
        spec_.definition.description =
            "Feed stdin of the code running in this session's Python interpreter. A blocking "
            "input() or sys.stdin.readline() parks the interpreter until you call this; a "
            "newline is appended when the text lacks one. stdin never reaches end of file, so "
            "sys.stdin.read() or a `for line in sys.stdin` loop never finishes. The write is non-blocking: a full pipe (the code is not consuming) is "
            "reported, never parked on.";
        spec_.definition.input_schema = nlohmann::json{
            {"type", "object"},
            {"properties",
             {{"text",
               {{"type", "string"},
                {"description", "The stdin payload (a line is appended when absent)."}}}}},
            {"required", {"text"}}};
    }

    const tools::ToolSpec& spec() const override { return spec_; }
    std::string_view config_namespace() const override { return "python"; }
    bool parallel_safe() const override { return false; }

    // The text is what the running code reads as input -- an answer to its
    // prompt, possibly a command it acts on -- so the operator sees it
    // before approving. No grants: each call asks.
    PermissionDisclosure Disclose(const nlohmann::json& input,
                                  const tools::ToolContext& ctx) const override {
        (void)ctx;
        PermissionDisclosure disclosure;
        const auto text = StringField(input, "text");
        disclosure.summary =
            "python_input: " + FirstLine(text, agent::kPermissionPreviewChars);
        disclosure.preview = common::TruncateUtf8Bytes(text, kPermissionInputPreviewBytes);
        if (disclosure.preview.size() < text.size()) {
            disclosure.preview += "\n… " + std::to_string(text.size() - disclosure.preview.size()) +
                                  " more bytes not shown";
        }
        return disclosure;
    }

    ToolResult execute(const nlohmann::json& input, tools::ToolContext& ctx) override {
        const auto it = input.find("text");
        if (it == input.end() || !it->is_string()) {
            return Error("python_input requires a 'text' string");
        }
        auto text = it->get<std::string>();
        if (text.empty() || text.back() != '\n') text += "\n";

        auto interp = store_.Find(ctx.session_id);
        if (!interp || !interp->alive()) {
            return Error("no python interpreter is running in this session");
        }
        std::string error;
        const auto accepted = interp->WriteStdin(text, &error);
        if (accepted == 0 && !error.empty()) {
            return Error(error);
        }
        if (!error.empty()) {
            return Error(std::to_string(accepted) + " of " + std::to_string(text.size()) +
                         " bytes delivered; " + error);
        }
        return Ok(std::to_string(accepted) + " bytes delivered to the interpreter's stdin");
    }

private:
    static ToolResult Ok(std::string text) { return ToolResult{false, std::move(text)}; }
    static ToolResult Error(std::string text) { return ToolResult{true, std::move(text)}; }
    PythonSettings settings_;
    InterpreterStore& store_;
    tools::ToolSpec spec_;
};

}  // namespace

std::unique_ptr<tools::Tool> MakePythonOutputTool(PythonSettings settings,
                                                  InterpreterStore& store) {
    return std::make_unique<PythonOutputTool>(std::move(settings), store);
}

std::unique_ptr<tools::Tool> MakePythonInputTool(PythonSettings settings,
                                                 InterpreterStore& store) {
    return std::make_unique<PythonInputTool>(std::move(settings), store);
}

std::unique_ptr<tools::Tool> MakePythonInterruptTool(PythonSettings settings,
                                                     InterpreterStore& store) {
    return std::make_unique<PythonInterruptTool>(std::move(settings), store);
}

}  // namespace minimal::tools_python
