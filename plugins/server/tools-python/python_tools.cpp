#include "python_tools.hpp"

#include <algorithm>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <iomanip>
#include <optional>
#include <sstream>
#include <string>
#include <string_view>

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

// The preset's python slice, as its resolve bound it (malformed options
// failed the preset there, never a call): empty when it declares none.
const PythonSlice& SliceFor(const tools::ToolContext& ctx) {
    static const PythonSlice kNone;
    return ctx.preset_state != nullptr ? *static_cast<const PythonSlice*>(ctx.preset_state)
                                       : kNone;
}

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
           "manually, or " +
           ctx.ResolveToolReferences("{tool:python_restart}") +
           " once no other session depends on it]";
}

// How a request's result reaches the model once its code runs on in the
// background, worded once for the `detach` description and every ack: a separate User-role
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
    "{tool:python_tasks}, if you have it, only when you need a mid-run value.";
constexpr char kInterruptHint[] = " {tool:python_interrupt}, if you have it, stops it.";

// What an ack says about a request that keeps running: how its result
// arrives, not to poll, and how to stop it -- with the tool references in
// that text resolved for this call.
std::string StillRunning(const tools::ToolContext& ctx, bool interruptible) {
    return ctx.ResolveToolReferences(ResultDelivery(ctx.tool_use_id) + " " + kNoPolling +
                                     (interruptible ? kInterruptHint : ""));
}

// What a ModuleNotFoundError result adds: how to install the package, and
// whether the interpreter that failed can import it without a restart. In
// the result, not the description: the model needs it only after the error.
std::string ModuleNotFoundNote(bool on_venv, const tools::ToolContext& ctx) {
    std::string note =
        "[a missing package: install it into the project venv from the project root -- `uv "
        "pip install --python .venv/bin/python <pkg>`, or `.venv/bin/python -m pip install "
        "<pkg>` without uv -- with a shell command or with subprocess here; create the venv "
        "first (`uv venv`, or `python3 -m venv .venv`) if it does not exist. ";
    if (on_venv) {
        return note + "This interpreter runs on that venv: import again (call "
                      "importlib.invalidate_caches() first if the import still fails).]";
    }
    return note + ctx.ResolveToolReferences(
                      "This interpreter runs on system python: {tool:python_restart}, then the "
                      "next {tool:python_exec} starts on the venv (all state is lost).]");
}

}  // namespace

// --- python_exec -----------------------------------------------------------------

namespace {

class PythonExecTool : public tools::Tool {
public:
    PythonExecTool(PythonSettings settings, InterpreterStore& store)
        : settings_(std::move(settings)), store_(store) {
        spec_.name = "python_exec";
        spec_.definition.name = "python_exec";
        spec_.definition.description =
            "Run code in this session's persistent Python interpreter: state (globals, "
            "imports, live connections) survives across calls and turns. Companion tools, "
            "where you have them: {tool:python_tasks} and {tool:python_output} (check on "
            "running work), {tool:python_interrupt} (stop it, state kept) and "
            "{tool:python_restart} (a fresh interpreter, state lost), "
            "{tool:python_input} (feed stdin). The environment is shared per project: "
            "<project_root>/.venv, created on demand when this session is set up with "
            "packages. The interpreter starts on .venv/bin/python when it exists or the session "
            "has packages set up, on system python otherwise; its [started ...] note says which. "
            "A ModuleNotFoundError result says how to install the package. All times are "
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
                {"minimum", 1},
                // A kill deadline, as bash's `timeout` is: one word, one
                // meaning across the tools (waits are `wait_s`). No
                // configured numbers: the definition must not change with
                // the config.
                {"description",
                 "Kill deadline in seconds, counted from when the code starts running (queue "
                 "time excluded), only when you know one is right. On expiry the code is "
                 "interrupted; if it ignores the interrupt, the whole interpreter is "
                 "hard-killed and its state is LOST. Omitted (the usual case): only the "
                 "operator's safety limit applies (it kills the same way); code still running "
                 "after a while continues in the background, and the result says so."}}},
              {"detach",
               {{"type", "boolean"},
                {"description", "Start in the background now: returns 'py-N started' at once. " +
                                    ResultDelivery("")}}}}},
            {"required", {"code"}}};
        spec_.definition.input_schema["additionalProperties"] = false;
    }

    const tools::ToolSpec& spec() const override { return spec_; }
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
        // A live interpreter runs its own binary.
        const auto plan = MakeEnvPlan(ctx.project_root, SliceFor(ctx), S());
        const std::shared_ptr<Interpreter> interp = store_.Find(ctx.session_id);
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
        // The request's kill deadline: the model's `timeout` when it passed
        // one, else none of its own, never past the operator's cap
        // (ToolContext::max_runtime). Seconds, feeding `now() +
        // std::chrono::seconds(N)`: clamped (see kMaxSaneRuntimeSeconds).
        // 0 = none.
        std::int64_t requested = 0;
        if (auto it = input.find("timeout"); it != input.end() && !it->is_null()) {
            if (!it->is_number_integer() || it->get<std::int64_t>() <= 0) {
                return Error("timeout must be a positive integer of seconds");
            }
            requested = std::min(it->get<std::int64_t>(), kMaxSaneRuntimeSeconds);
        }
        bool detach = false;
        if (auto it = input.find("detach"); it != input.end() && !it->is_null()) {
            if (!it->is_boolean()) return Error("detach must be a boolean");
            detach = it->get<bool>();
        }
        // Without the injection channel a detached result would be lost at
        // completion (bash's ExecuteBackground refuses the same way).
        if (detach && !ctx.schedule_injection) {
            return Error("running code in the background is unavailable in this session; run it "
                         "without detach");
        }
        // Whole seconds, rounded down so the cap is never exceeded -- but a
        // sub-second cap is still one, not none.
        const std::int64_t cap =
            ctx.max_runtime.count() <= 0
                ? 0
                : std::max<std::int64_t>(
                      1, std::chrono::floor<std::chrono::seconds>(ctx.max_runtime).count());
        const bool capped = requested > 0 && cap > 0 && requested > cap;
        const std::int64_t max_runtime =
            requested == 0 ? cap : (capped ? cap : requested);

        const PythonSlice& slice = SliceFor(ctx);
        const auto plan = MakeEnvPlan(ctx.project_root, slice, S());

        auto interp = store_.Find(ctx.session_id);
        std::string advisory;
        if (!interp || !interp->alive()) {
            std::string start_error;
            interp = Start(plan, ctx, &advisory, &start_error);
            if (!interp) return Error(start_error);
        } else {
            const auto diff_error = ApplyDiff(interp, plan, ctx, &advisory);
            if (!diff_error.empty()) return Error(diff_error);
        }

        const bool async = detach;
        std::string submit_error;
        std::size_t ahead = 0;
        RequestHandles handles = BuildHandles(ctx.tool_use_id, code, ctx);
        handles.module_not_found_note = ModuleNotFoundNote(!interp->config().venv.empty(), ctx);
        const auto id = interp->Submit(code, async, handles, &submit_error, max_runtime, &ahead);
        if (!id) {
            // A live interpreter refused for its queue (Submit's cap).
            if (interp->alive()) {
                return Error(submit_error +
                             ctx.ResolveToolReferences(" ({tool:python_tasks} lists them)."));
            }
            return Error(submit_error +
                         ctx.ResolveToolReferences("\nThe interpreter is gone; the next "
                                                   "{tool:python_exec} starts a fresh one."));
        }
        const std::string queued =
            ahead == 0 ? "" : " Queued behind " + std::to_string(ahead) + " running/queued request(s).";

        // The model's own deadline is worth repeating, and so is the one that
        // replaced it when it was longer than the longest code may run. With
        // no timeout of the model's, the operator's cap goes unmentioned.
        std::string deadline_note;
        if (requested > 0) {
            deadline_note = " Timeout: " + std::to_string(max_runtime) + "s" +
                            (capped ? " (capped: the longest code may run)" : "") + ".";
        }
        if (async) {
            return Ok(*id + " started. " + StillRunning(ctx, /*interruptible=*/true) + queued +
                      deadline_note + advisory);
        }

        // The foreground wait: the operator's (ToolContext::auto_detach),
        // after which the code continues in the background -- never a kill.
        // Without a way to deliver the result later, the wait lasts until
        // the code finishes.
        const auto started = std::chrono::steady_clock::now();
        const auto deadline = ctx.schedule_injection && ctx.auto_detach.count() > 0
                                  ? started + ctx.auto_detach
                                  : std::chrono::steady_clock::time_point::max();
        RequestOutcome outcome;
        switch (interp->WaitSync(*id, ctx.cancel_token, deadline, &outcome,
                                 [&ctx] {
                                     // Only where the result can still be delivered.
                                     return ctx.schedule_injection && ctx.BackgroundRequested();
                                 })) {
            case Interpreter::WaitOutcome::kCompleted: {
                ToolResult result;
                result.is_error = !outcome.ok;
                auto spill = tools::ToolOutputSpill::For(ctx);
                result.content_text = FormatOutcome(*id, outcome, ahead, S().max_output_bytes,
                                                    &spill, handles.module_not_found_note);
                // The code took the interpreter with it (os._exit, a crash):
                // say that its state is gone and what the next call does.
                if (!interp->alive()) {
                    result.content_text += ctx.ResolveToolReferences(
                        "\n[the interpreter exited; all state is lost. The next "
                        "{tool:python_exec} starts a fresh one.]");
                }
                if (!advisory.empty()) result.content_text += "\n" + advisory;
                return result;
            }
            case Interpreter::WaitOutcome::kDemoted:
                return Ok(*id + " is still running after " +
                          std::to_string(std::chrono::duration_cast<std::chrono::seconds>(
                                             std::chrono::steady_clock::now() - started)
                                             .count()) +
                          "s: it continues in the background. " +
                          StillRunning(ctx, /*interruptible=*/true) + queued + deadline_note +
                          advisory);
            case Interpreter::WaitOutcome::kBackgrounded:
                return Ok(*id + " was moved to the background by the user; it continues in the "
                                "interpreter. " +
                          StillRunning(ctx, /*interruptible=*/true) + advisory);
            case Interpreter::WaitOutcome::kCancelled:
                // Without an injection channel no result comes later: say so
                // rather than promise one.
                if (!ctx.schedule_injection) {
                    return Ok(*id + " was cancelled while waiting; it continues in the "
                                    "interpreter, and its result is not delivered." +
                              advisory);
                }
                return Ok(*id + " was cancelled while waiting; it continues in the "
                                "interpreter. " +
                          StillRunning(ctx, /*interruptible=*/false) + advisory);
            case Interpreter::WaitOutcome::kDead:
            default:
                // The same news as a completed request the code killed: the
                // death can land before this wait picks the request up.
                return Error(*id + " was lost: the interpreter exited before replying; all "
                                   "state is lost. " +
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
                                       std::string* advisory, std::string* error) {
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
                         "\nThe interpreter was not started." +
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
                    // them (a restart tries again), so installing
                    // them by hand is a way forward, not a loop. Recorded as
                    // failed, not declared: they are not installed, and no
                    // conflict check may count them.
                    // Only what was attempted: a spec another session keeps
                    // at its own version was not, and stays a conflict.
                    interp->AdoptFailedInstalls(shared.install);
                    return "installing the packages newly set up for this session failed, and "
                           "this code did not run. The interpreter and its state are untouched, "
                           "and the next call runs without those packages: install what you "
                           "need into the project venv yourself from the project root (`uv pip "
                           "install --python .venv/bin/python <pkg>`, or `.venv/bin/python -m "
                           "pip install <pkg>` without uv), or tell the user (the server log "
                           "has the reason).";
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
            // re-ran on EVERY call until a restart.
            if (interp->NoticeShown("bare_drift")) {
                const auto project_lock = ProjectInstallMutex::Instance().Lock(plan.project_root);
                const auto shared = ResolveAgainstShared(
                    plan.declared, store_.DeclaredInProject(plan.project_root, ctx.session_id));
                EnvPlan install_plan = plan;
                install_plan.declared = shared.install;
                std::string ensure_error;
                EnsureEnvironment(install_plan, S(), ctx.logger, &ensure_error);
                if (!ensure_error.empty()) {
                    // No advisory: a restart would only meet the same
                    // failure, and the next fresh start reports it itself.
                    ctx.logger.warn("python[{}]: venv materialization failed: {}", ctx.session_id,
                                    ensure_error);
                } else {
                    text += ctx.ResolveToolReferences(
                        "[this interpreter runs system python; the project venv now exists -- "
                        "{tool:python_restart} moves the next {tool:python_exec} into it]");
                }
            }
        }
        *advisory += text.empty() ? "" : " " + text;
        return {};
    }

    // Fixed at registration: a settings change takes a server restart.
    const PythonSettings& S() const { return settings_; }
    PythonSettings settings_;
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
            "Interrupt the code running in this session's Python interpreter (SIGINT): it "
            "fails with KeyboardInterrupt, and the interpreter keeps all its state; queued "
            "requests then run. Reports whether the interrupt landed -- a non-interruptible C "
            "call may not react; then use {tool:python_restart}.";
        spec_.definition.input_schema = {{"type", "object"},
                                         {"properties", nlohmann::json::object()}};
        spec_.definition.input_schema["additionalProperties"] = false;
    }

    const tools::ToolSpec& spec() const override { return spec_; }
    bool parallel_safe() const override { return false; }

    // The base disclosure is the bare tool name; this one says the
    // interpreter survives (python_restart's says it does not). No grants:
    // each call asks.
    PermissionDisclosure Disclose(const nlohmann::json& input,
                                  const tools::ToolContext& ctx) const override {
        (void)input;
        (void)ctx;
        PermissionDisclosure disclosure;
        disclosure.summary =
            "python_interrupt: SIGINT the running request (the interpreter survives)";
        return disclosure;
    }

    ToolResult execute(const nlohmann::json& input, tools::ToolContext& ctx) override {
        (void)input;
        auto interp = store_.Find(ctx.session_id);
        if (!interp || !interp->alive()) {
            return ToolResult{true, "no python interpreter is running in this session"};
        }
        // Captured BEFORE SoftInterrupt, not after: see ProgressSnapshot's
        // comment for why the order matters.
        const auto baseline = interp->Progress();
        interp->SoftInterrupt();
        switch (interp->WaitForInterrupt(baseline, std::chrono::seconds(settings_.grace_seconds),
                                         ctx.cancel_token)) {
            case Interpreter::InterruptOutcome::kResponse:
                return ToolResult{false,
                                  "interrupt delivered: the running request ended (failed with "
                                  "KeyboardInterrupt, unless it had already finished); the "
                                  "interpreter and its state survive. Queued requests "
                                  "continue."};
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
                              "s -- likely a non-interruptible C extension. " +
                              ctx.ResolveToolReferences("{tool:python_restart}") +
                              " stops it (all state is lost)."};
        }
    }

private:
    PythonSettings settings_;
    InterpreterStore& store_;
    tools::ToolSpec spec_;
};

// --- python_restart ----------------------------------------------------------------

class PythonRestartTool : public tools::Tool {
public:
    explicit PythonRestartTool(InterpreterStore& store) : store_(store) {
        spec_.name = "python_restart";
        spec_.definition.name = "python_restart";
        spec_.definition.description =
            "Kill this session's Python interpreter and its processes: all its state is lost, "
            "and running and queued requests fail. The next {tool:python_exec} starts a fresh "
            "interpreter, on the project venv when it exists. For code that "
            "{tool:python_interrupt} does not stop, or to move onto a venv created since the "
            "interpreter started.";
        spec_.definition.input_schema = {{"type", "object"},
                                         {"properties", nlohmann::json::object()}};
        spec_.definition.input_schema["additionalProperties"] = false;
    }

    const tools::ToolSpec& spec() const override { return spec_; }
    bool parallel_safe() const override { return false; }

    // Names what is lost: the prompt is the operator's one chance to keep it.
    // No grants: each call asks.
    PermissionDisclosure Disclose(const nlohmann::json& input,
                                  const tools::ToolContext& ctx) const override {
        (void)input;
        (void)ctx;
        PermissionDisclosure disclosure;
        disclosure.summary = "python_restart: KILL the interpreter (all its state is lost)";
        return disclosure;
    }

    ToolResult execute(const nlohmann::json& input, tools::ToolContext& ctx) override {
        (void)input;
        auto interp = store_.Find(ctx.session_id);
        if (!interp || !interp->alive()) {
            // Nothing to lose: what the model wanted -- a fresh start next
            // time -- already holds, so not an error.
            return ToolResult{false, ctx.ResolveToolReferences(
                                         "no interpreter was running; the next "
                                         "{tool:python_exec} starts a fresh one")};
        }
        store_.Erase(ctx.session_id, "killed by python_restart");
        return ToolResult{false, ctx.ResolveToolReferences(
                                     "interpreter killed; all state discarded. The next "
                                     "{tool:python_exec} starts a fresh interpreter in the "
                                     "current environment.")};
    }

private:
    InterpreterStore& store_;
    tools::ToolSpec spec_;
};

}  // namespace

std::unique_ptr<tools::Tool> MakePythonExecTool(PythonSettings settings, InterpreterStore& store) {
    return std::make_unique<PythonExecTool>(std::move(settings), store);
}

// --- python_tasks and python_output -----------------------------------------------

namespace {

// Shared by python_tasks and python_output.
std::string FormatSeconds(double s) {
    std::ostringstream out;
    out << std::fixed << std::setprecision(1) << s << "s";
    return out.str();
}

std::string FormatBytes(std::uint64_t n) {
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

// One task's state line, as python_tasks and python_output show it.
std::string StateLine(const TaskStatus& t) {
    switch (t.state) {
        case TaskStatus::State::kRunning:
            return t.id + " -- running " + FormatSeconds(t.seconds);
        case TaskStatus::State::kQueued:
            return t.id + " -- queued behind " + std::to_string(t.queued_behind) + " request(s)";
        case TaskStatus::State::kFinished:
        default:
            return t.id + " -- finished (" + (t.ok ? "ok" : "failed") + ") in " +
                   FormatSeconds(t.seconds);
    }
}

// --- python_tasks ------------------------------------------------------------------

class PythonTasksTool : public tools::Tool {
public:
    explicit PythonTasksTool(InterpreterStore& store) : store_(store) {
        spec_.name = "python_tasks";
        spec_.definition.name = "python_tasks";
        // Pure read of the plugin's own buffers: nothing runs, nothing is
        // written -- checking must not cost a permission prompt.
        spec_.definition.description =
            "List the requests of this session's Python interpreter, one line each: running "
            "(age, output so far), queued behind N, or finished (ok or failed, runtime); then "
            "the running one's latest output. A result is delivered on its own when the code "
            "finishes: do not call this in a loop, only when you need a mid-run value.";
        spec_.definition.input_schema = {{"type", "object"},
                                         {"properties", nlohmann::json::object()}};
        spec_.definition.input_schema["additionalProperties"] = false;
    }

    const tools::ToolSpec& spec() const override { return spec_; }
    bool parallel_safe() const override { return false; }

    ToolResult execute(const nlohmann::json& input, tools::ToolContext& ctx) override {
        (void)input;
        auto interp = store_.Find(ctx.session_id);
        if (!interp || !interp->alive()) {
            return ToolResult{true, "no python interpreter is running in this session"};
        }
        const auto tasks = interp->TaskStatuses();
        if (tasks.empty()) return ToolResult{false, "no python tasks in this session"};
        std::string text;
        for (const auto& t : tasks) {
            if (!text.empty()) text += "\n";
            text += StateLine(t);
            // No deadline: the one armed may be the operator's cap, which
            // is not the model's business; its own timeout its ack repeated.
            if (t.state == TaskStatus::State::kRunning) {
                text += ", " + FormatBytes(t.stream_total) + " output so far";
            }
        }
        // The running task's tail: live progress without a second call.
        for (const auto& t : tasks) {
            if (t.state != TaskStatus::State::kRunning) continue;
            const auto tail = interp->ReadTaskOutput(
                t.id,
                t.stream_total > kListOutputTailBytes ? t.stream_total - kListOutputTailBytes : 0,
                kListOutputTailBytes);
            if (!tail.slice.text.empty()) {
                text += "\n--- " + t.id + " output (tail) ---\n" + tail.slice.text;
            }
            break;
        }
        return ToolResult{false, text};
    }

private:
    InterpreterStore& store_;
    tools::ToolSpec spec_;
};

// --- python_output -----------------------------------------------------------------

class PythonOutputTool : public tools::Tool {
public:
    PythonOutputTool(PythonSettings settings, InterpreterStore& store)
        : settings_(std::move(settings)), store_(store) {
        spec_.name = "python_output";
        spec_.definition.name = "python_output";
        // Pure read of the plugin's own buffers: nothing runs, nothing is
        // written -- reading must not cost a permission prompt.
        spec_.definition.description =
            "Read a slice of one request's output (stdout) from this session's Python "
            "interpreter: a running request's live buffer, or a finished one's final capture. "
            "Returns its state, the stream's total size, the slice and the next offset; "
            "output a running request's buffer no longer holds shows as a '[..., N bytes lost "
            "...]' marker. The result arrives on its own: call this only for a mid-run value, "
            "never in a loop.";
        spec_.definition.input_schema = nlohmann::json{
            {"type", "object"},
            {"properties",
             {{"task_id",
               {{"type", "string"},
                {"description", "A py-N id from {tool:python_exec} or {tool:python_tasks}."}}},
              {"offset",
               {{"type", "integer"},
                {"description", "Byte offset in the stream to start at; negative counts back "
                                "from the end (-8192: the last 8 KiB)."}}},
              {"length", {{"type", "integer"}, {"minimum", 1}, {"description", "Bytes to read."}}},
              {"grep",
               {{"type", "string"},
                {"description", "RE2 regex (no lookarounds or backreferences): only the "
                                "slice's matching lines, each prefixed with [its byte offset "
                                "in the stream]. Omitted: the whole slice."}}}}},
            {"required", {"task_id", "offset", "length"}}};
        spec_.definition.input_schema["additionalProperties"] = false;
    }

    const tools::ToolSpec& spec() const override { return spec_; }
    bool parallel_safe() const override { return false; }

    ToolResult execute(const nlohmann::json& input, tools::ToolContext& ctx) override {
        const nlohmann::json args = input.is_object() ? input : nlohmann::json::object();
        const auto task_id = StringField(args, "task_id");
        if (task_id.empty()) return Error("task_id is required: a py-N id");
        const auto offset_it = args.find("offset");
        if (offset_it == args.end() || !offset_it->is_number_integer()) {
            return Error("offset is required: an integer byte offset (negative: from the end)");
        }
        const auto length_it = args.find("length");
        if (length_it == args.end() || !length_it->is_number_integer() ||
            length_it->get<std::int64_t>() < 1) {
            return Error("length is required: an integer of at least 1");
        }
        // A wrong-typed grep is refused, not read as none: the model would
        // take the whole slice for the filtered one.
        if (const auto it = args.find("grep"); it != args.end() && !it->is_null() &&
                                               !it->is_string()) {
            return Error("grep must be a string: an RE2 regex");
        }
        const auto grep = StringField(args, "grep");
        auto interp = store_.Find(ctx.session_id);
        if (!interp || !interp->alive()) {
            return Error("no python interpreter is running in this session");
        }

        // A negative offset counts back from the stream's end, as it is now.
        const auto total = interp->ReadTaskOutput(task_id, 0, 0).slice.total;
        const std::int64_t requested = offset_it->get<std::int64_t>();
        std::uint64_t offset = 0;
        if (requested < 0) {
            const auto back = static_cast<std::uint64_t>(-(requested + 1)) + 1;
            offset = back >= total ? 0 : total - back;
        } else {
            // Past the end reads from the end: an empty slice, never a range
            // that runs backwards.
            offset = std::min(static_cast<std::uint64_t>(requested), total);
        }
        // One slice is at most what one result may show.
        const auto cap = static_cast<std::uint64_t>(std::max<std::int64_t>(settings_.max_output_bytes, 1));
        const bool capped = length_it->get<std::uint64_t>() > cap;
        const auto length = static_cast<std::size_t>(std::min(length_it->get<std::uint64_t>(), cap));

        const auto read = interp->ReadTaskOutput(task_id, offset, length);
        if (!read.found) {
            return Error("no such task: " + task_id +
                         ctx.ResolveToolReferences(" (it may be older than the last few "
                                                   "completions; {tool:python_tasks} lists what "
                                                   "is tracked)"));
        }

        std::string text = task_id;
        // The task's state line comes free from the listing scan.
        for (const auto& t : interp->TaskStatuses()) {
            if (t.id != task_id) continue;
            text = StateLine(t);
            if (t.state == TaskStatus::State::kQueued) text += "; no output yet";
            break;
        }
        text += "\n[stream " + std::to_string(read.slice.total) + " bytes; showing " +
                std::to_string(offset) + ".." + std::to_string(read.slice.next) +
                (read.finished ? " of the final capture" : "") +
                (capped ? "; length capped at " + std::to_string(cap) + " bytes" : "") + "]";
        if (read.slice.lost > 0) {
            text += "\n[" + std::to_string(read.slice.lost) +
                    " bytes inside this range are no longer retained]";
        }

        std::string body = read.slice.text;
        // Where a cut grep listing stops: the next read starts there.
        std::optional<std::uint64_t> grep_cut;
        if (!grep.empty()) {
            // RE2, not std::regex: `grep` is model-authored, and RE2 is the
            // linear-time guarantee that decision rests on (see
            // tools-search/CMakeLists.txt). std::regex offers neither a
            // linear-time bound (catastrophic backtracking on a pattern like
            // `(a+)+$`) nor a bounded call stack (both libstdc++ and libc++
            // implement matching recursively).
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
                // Matched without its newline, so `$` anchors at the line's end.
                const std::size_t text_size = line.size() - (line.ends_with('\n') ? 1 : 0);
                if (read.slice.InMarker(pos)) {
                    // A gap marker is not output: its "offset" would point
                    // into the dropped range, which no read can return.
                } else if (re2::RE2::PartialMatch(re2::StringPiece(line.data(), text_size), matcher)) {
                    // Stream offsets, not slice offsets: directly usable as
                    // an offset, also past a gap marker (whose bytes are not
                    // stream bytes).
                    const auto at = read.slice.StreamOffsetAt(offset, pos);
                    std::string row = "[" + std::to_string(at) + "] " + std::string(line);
                    if (row.back() != '\n') row += "\n";
                    // The prefixes count too: a slice of short lines grew
                    // several times past what one result may show. The
                    // first row always goes in: it is one slice line.
                    if (!filtered.empty() && filtered.size() + row.size() > cap) {
                        grep_cut = at;
                        break;
                    }
                    filtered += row;
                }
                pos = line_end;
            }
            body = filtered.empty() ? "(no matches)" : filtered;
            if (grep_cut) {
                body += "[matches cut at " + std::to_string(cap) + " bytes]\n";
            }
        }
        if (body.empty()) body = "(no output in this range)";
        text += "\n" + body;
        if (grep_cut) {
            text += "\n[next: offset=" + std::to_string(*grep_cut) + "]";
        } else if (read.slice.next < read.slice.total) {
            text += "\n[next: offset=" + std::to_string(read.slice.next) + "]";
        }
        return Ok(text);
    }

private:
    static ToolResult Ok(std::string text) { return ToolResult{false, std::move(text)}; }
    static ToolResult Error(std::string text) { return ToolResult{true, std::move(text)}; }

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
        spec_.definition.input_schema["additionalProperties"] = false;
    }

    const tools::ToolSpec& spec() const override { return spec_; }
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

std::unique_ptr<tools::Tool> MakePythonTasksTool(InterpreterStore& store) {
    return std::make_unique<PythonTasksTool>(store);
}

std::unique_ptr<tools::Tool> MakePythonRestartTool(InterpreterStore& store) {
    return std::make_unique<PythonRestartTool>(store);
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
