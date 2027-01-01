#include "bash_tool.hpp"

#include <fcntl.h>
#include <unistd.h>

#include <algorithm>
#include <chrono>
#include <cstdint>

#include <cstring>
#include <filesystem>
#include <functional>
#include <limits>
#include <map>
#include <optional>
#include <set>
#include <string>
#include <utility>
#include <vector>

#include "background_registry.hpp"
#include "bash_process.hpp"
#include "command_scanner.hpp"
#include "permission.hpp"
#include "stage_normalize.hpp"
#include "minimal/tools/tool_output_spill.hpp"
#include "minimal/common/utf8.hpp"
#include "minimal/sidecar/drain.hpp"
#include "minimal/common/units.hpp"
#include "minimal/common/clock.hpp"
#include "policy.hpp"

namespace minimal::tools_bash {
namespace {

using tools::GrantOffer;
using tools::PermissionDisclosure;
using tools::ToolContext;
using tools::ToolResult;
using tools::ToolSpec;

ToolResult Error(std::string message) { return ToolResult{true, std::move(message)}; }

// The process display payload carries only the output's TAIL: the text result
// already holds the whole capped output for the model, a client renders a
// tail anyway, and a full copy would blow tools.max_display_bytes (dropping
// the payload) for exactly the long runs where the exit badge matters most.

// `pwd -P` reports the physical path while project_root (and the seeded cwd)
// may be a logical one (/tmp vs /private/tmp): compare resolved forms.
std::filesystem::path Resolved(const std::filesystem::path& path) {
    std::error_code error;
    auto resolved = std::filesystem::weakly_canonical(path, error);
    return error ? path.lexically_normal() : resolved;
}

// "[cwd: X; project_root: Y]" while the shell is away from the project root,
// and on the call that brings it back (so the model sees the return land);
// empty at the root otherwise.
std::string CwdNote(const std::filesystem::path& before, const std::filesystem::path& after,
                    const std::filesystem::path& project_root) {
    const bool moved = Resolved(before) != Resolved(after);
    if (project_root.empty()) return moved ? "[cwd: " + after.string() + "]" : std::string();
    const bool away = Resolved(after) != Resolved(project_root);
    if (!away && !moved) return {};
    return "[cwd: " + after.string() + "; project_root: " + project_root.string() + "]";
}

// Bracketed one-line notes appended after the output, one per line; either
// may be empty.
std::string JoinNotes(const std::string& first, const std::string& second) {
    if (first.empty()) return second;
    return second.empty() ? first : first + "\n" + second;
}

void AppendNote(ToolResult& result, const std::string& note) {
    if (note.empty()) return;
    result.content_text =
        result.content_text.empty() ? note : result.content_text + "\n" + note;
}

nlohmann::json ProcessDisplay(const std::string& command, const std::filesystem::path& cwd,
                              std::int64_t duration_ms, const std::string& output) {
    const std::size_t start = common::Utf8CeilToBoundary(
        output, output.size() > kDisplayOutputTailBytes ? output.size() - kDisplayOutputTailBytes : 0);
    return {{"kind", "process"},        {"command", command},
            {"cwd", cwd.string()},      {"duration_ms", duration_ms},
            {"output", output.substr(start)}, {"output_truncated", start > 0},
            {"cancelled", false},       {"timed_out", false}};
}

ToolResult WithDisplay(ToolResult result, nlohmann::json display) {
    result.display = std::move(display);
    return result;
}

std::int64_t ElapsedMs(std::chrono::steady_clock::time_point started) {
    return std::chrono::duration_cast<std::chrono::milliseconds>(
               std::chrono::steady_clock::now() - started)
        .count();
}

// --- Synchronous execution ---------------------------------------------------------
//
// The whole process lifecycle on the CALLING thread -- the session worker,
// which is the one thread permitted to block. The drain-and-reap loop itself
// is the SHARED sidecar runner (minimal/sidecar/drain.hpp) -- the same one
// the background watcher and the python plugin's captured runs use; what
// remains here is this tool's per-pipe policy (a capped output sink with a
// live emit tap, a bounded fd-9 state sink) and the state adoption rules.

struct RunOutcome {
    bool io_error = false;
    std::string io_error_message;
    bool timed_out = false;
    bool cancelled = false;
    // waitpid returned -1 (ECHILD): the pid was reaped out from under us, so
    // wait_status is meaningless and must not be read as "exit 0".
    bool reap_error = false;
    // A grandchild inherited the output pipe and outlived the shell; the
    // idle-after-reap rule killed the group (see DrainOptions).
    bool detached_grandchild = false;
    int wait_status = 0;   // valid unless the spawn itself failed
    std::string output;    // the capped, rendered stdout+stderr captured so far
    // Bytes read, and how many of them `output` shows (less: it was cut).
    std::size_t total = 0;
    std::size_t shown = 0;
    std::string state_payload;
    bool state_overflow = false;  // fd-9 payload exceeded the cap; state untouched
    // The operator moved the command to the background (ctrl+alt+b) mid-drain:
    // `proc` is the still-running shell, `output` what it printed so far.
    bool handed_off = false;
    minimal::sidecar::Launched proc;
};

// `handoff` (may be empty): DrainOptions::handoff -- true stops waiting
// without killing, and the outcome carries the live process back.
//
// `spill` is the CALL's, shared by every drain of it (a refused ctrl+alt+b drains
// the same process twice), and stays open: FinishSpill closes it once the
// output is final. `spill_lead`: what earlier drains printed that never
// reached the file (uncut, so it is the raw text), written ahead of this
// drain's first spilled chunk so the file stays the whole output.
// `output_cap`: what this drain may show -- the call's max_output_bytes less
// what earlier drains already show, so the call's result stays within it.
RunOutcome RunProcess(minimal::sidecar::Launched launched, std::int64_t output_cap,
                      std::int64_t timeout_ms, ToolContext& ctx, tools::ToolOutputSpill& spill,
                      std::string spill_lead, std::function<bool()> handoff = {}) {
    // `launched` arrives as the real sidecar::Launched LaunchProcess got back
    // from Launch() -- DrainAndReap takes it by value and closes it, so it
    // just moves straight through. The previous shape released real ScopedFds
    // to raw ints in LaunchProcess and re-wrapped fresh ones here, a window
    // where a throw in between would leak both fds and the child.
    std::vector<minimal::sidecar::PipeSink> sinks(2);
    sinks[0].mode = minimal::sidecar::PipeSink::Mode::kCapped;
    sinks[0].cap = output_cap;
    // Live channel to the operator, lossy by design; the capped record is
    // the sink's rendered text below.
    if (ctx.emit_output) sinks[0].emit = ctx.emit_output;
    // Past the cap the whole stream goes to a project-local file the model
    // can read or grep, streamed -- never held in memory.
    sinks[0].spill = [&spill, lead = std::move(spill_lead)](std::string_view chunk) mutable {
        if (!lead.empty()) {
            spill.Append(lead);
            lead.clear();
        }
        spill.Append(chunk);
    };
    sinks[1].mode = minimal::sidecar::PipeSink::Mode::kBounded;
    sinks[1].cap = kMaxStatePayloadBytes;
    // The state channel is internal bookkeeping the user's command never
    // knows about and cannot redirect or close; a daemon that inherits it
    // says nothing about whether the command's OWN stdio was left connected,
    // so it must not trip the idle-after-reap "detached grandchild" kill
    // meant for exactly that (see bash_process.cpp's fd-9 comment).
    sinks[1].detect_detached_grandchild = false;

    minimal::sidecar::DrainOptions options;
    options.timeout_ms = timeout_ms;
    // Fail fast when a grandchild holds the output pipe after the shell exits
    // (the `nohup cmd &` trap): idle-after-reap ends the run in ~2 s with a
    // teaching note instead of the full deadline.
    options.idle_after_reap_ms = kIdleAfterReap.count();
    options.handoff = std::move(handoff);

    // Sliced inside the runner so cancellation is noticed within a slice,
    // not at the deadline.
    auto drained = minimal::sidecar::DrainAndReap(
        std::move(launched), std::move(sinks), options,
        [&] { return ctx.is_cancelled && ctx.is_cancelled(); });

    RunOutcome outcome;
    outcome.io_error = drained.io_error;
    outcome.io_error_message = drained.io_error_message;
    outcome.timed_out = drained.timed_out;
    outcome.cancelled = drained.cancelled;
    outcome.reap_error = drained.reap_error;
    outcome.detached_grandchild = drained.detached_grandchild;
    outcome.wait_status = drained.wait_status;
    outcome.output = std::move(drained.sinks[0].text);
    outcome.total = drained.sinks[0].total;
    outcome.shown = std::min(outcome.total, static_cast<std::size_t>(output_cap));
    // Uncut, after an earlier drain of this call was cut: the file already
    // holds that part, and this one belongs after it.
    if (outcome.shown == outcome.total && spill.started()) spill.Append(outcome.output);
    outcome.state_payload = std::move(drained.sinks[1].text);
    outcome.state_overflow = drained.sinks[1].overflow;
    outcome.handed_off = drained.handed_off;
    outcome.proc = std::move(drained.proc);
    return outcome;
}

// Once the call's output is final: when any part of it was cut, closes the
// spill and says where the whole of it is.
void FinishSpill(RunOutcome& outcome, tools::ToolOutputSpill& spill) {
    if (!spill.started()) return;
    spill.Finish();
    outcome.output += "\n" + spill.Note(outcome.shown, outcome.total);
}

// Resolves a command word against the SESSION's PATH, so `export PATH=...` in an
// earlier call changes what a later one names. Display and grant keys use the
// result: `cp /bin/bash /tmp/git` then `git ...` discloses /tmp/git, not `git`.
// That does not *prevent* anything -- nothing at this layer does -- it makes it
// visible at the moment consent is given, which is the only place it can be.
std::optional<std::filesystem::path> ResolveOnPath(const SessionShellState& state,
                                                    const std::string& word) {
    std::error_code ec;
    if (word.find('/') != std::string::npos) {
        std::filesystem::path p = state.cwd;
        p /= word;  // absolute `word` replaces, relative appends
        const auto canonical = std::filesystem::canonical(p, ec);
        // is_regular_file, same as the PATH branch below -- the two branches
        // had drifted, and without it `access(dir, X_OK)` succeeds for a
        // DIRECTORY, offering a grant for a path that cannot be a program.
        // Over-discloses only, but disclosure is what consent is given against.
        // Executable for the EFFECTIVE uid, the one execve checks
        // (access(2) tests the real uid); FindEnvProgram checks the same way.
        if (ec) return std::nullopt;
        const bool regular = std::filesystem::is_regular_file(canonical, ec);
        if (!regular || ec || ::faccessat(AT_FDCWD, canonical.c_str(), X_OK, AT_EACCESS) != 0) return std::nullopt;
        return canonical;
    }

    const auto path_it = state.env.find("PATH");
    if (path_it == state.env.end()) return std::nullopt;

    std::string_view dirs = path_it->second;
    for (;;) {
        const auto colon = dirs.find(':');
        const std::string_view dir = dirs.substr(0, colon);
        // An empty element means the current directory, like in a shell --
        // and so does any OTHER relative entry: `std::filesystem::path(dir)`
        // for a relative `dir` resolves filesystem calls against THIS
        // process's cwd, not the session's, unless prefixed with state.cwd
        // explicitly. `export PATH=./node_modules/.bin:$PATH` left every
        // relative entry but "" looked up against the server's cwd instead
        // of the session's, offering no grant for the binary the shell
        // would actually run (and, for a same-named file relative to the
        // server's cwd, a wrong grant key and wrong hook `program`).
        const std::filesystem::path dir_path(dir);
        std::filesystem::path candidate;
        if (dir.empty()) {
            candidate = state.cwd / word;
        } else if (dir_path.is_absolute()) {
            candidate = dir_path / word;
        } else {
            candidate = state.cwd / dir_path / word;
        }
        if (std::filesystem::is_regular_file(candidate, ec) && !ec &&
            ::faccessat(AT_FDCWD, candidate.c_str(), X_OK, AT_EACCESS) == 0) {
            // Canonical so the grant key is stable: /var/... and /private/var/...
            // are the same binary, and must not need granting twice.
            const auto canonical = std::filesystem::canonical(candidate, ec);
            return ec ? candidate : canonical;
        }
        // The check precedes the break so the LAST element is searched too.
        if (colon == std::string_view::npos) break;
        dirs.remove_prefix(colon + 1);
    }
    return std::nullopt;
}

// The deadline a call's work runs under, foreground and background
// together: the model's `timeout` when it passed one, else none of its own,
// and never past the operator's cap (ToolContext::max_runtime). 0 = none.
struct Deadline {
    std::int64_t ms = 0;
    bool supplied = false;  // the model's own timeout set it
    bool capped = false;    // the model asked for longer than the cap
};

Deadline CallDeadline(const ToolContext& ctx, std::optional<std::int64_t> requested_ms) {
    const std::int64_t cap = ctx.max_runtime.count();
    Deadline deadline;
    if (!requested_ms) {
        deadline.ms = cap;
        return deadline;
    }
    deadline.supplied = true;
    deadline.capped = cap > 0 && *requested_ms > cap;
    // Without a cap, still no later than the clock can represent.
    deadline.ms = deadline.capped ? cap : std::min<std::int64_t>(*requested_ms, common::kMaxDeadline.count());
    return deadline;
}

// What a timed-out result adds after "timed out after N s": whose limit it
// was -- the definition carries no numbers (see the tool's `timeout`
// description), so this is where the model learns them.
std::string TimeoutReason(const Deadline& deadline) {
    if (deadline.supplied && !deadline.capped) return " (the timeout you passed)";
    return " (the longest a command may run)";
}

// How a detached task's result reaches the model, worded once for the `detach`
// description and the ack: it is a separate User-role <task-result> message
// (llm::MakeTaskResultMessage), never a second tool_result, so a model told
// "tool result" waits for something that never comes. When the session is
// idle it lands in the next turn -- the one background_wake starts, or the
// next user prompt. `tool_use_id` empty = the description's placeholder. It
// holds a tool reference: the description's is rendered with every
// definition, the ack's through ToolContext::ResolveToolReferences.
std::string ResultDelivery(const std::string& tool_use_id) {
    return "When it finishes, the result arrives as a separate <task-result tool_use_id=\"" +
           (tool_use_id.empty() ? std::string("...") : tool_use_id) +
           "\" status=\"ok|error\"> message -- not a user message, and not this call's "
           "result; if you end your turn first, it arrives in the next turn. If "
           "{tool:wait_task} is among your tools, calling it with the task's id returns the "
           "result inside this turn instead.";
}

// A model with nothing else to do burns rounds re-checking a task whose
// result is delivered anyway. Names no wait_task: it always follows
// ResultDelivery, which offers it only to a model that has it.
constexpr char kNoPolling[] =
    "Do not poll in a loop: do other work or end your turn; check progress only when you need "
    "a mid-run value.";

// --- The tool ------------------------------------------------------------------------

class BashTool : public tools::Tool {
public:
    BashTool(std::shared_ptr<const common::LiveValue<BashSettings>> live,
             BashSessionStateStore& store, BackgroundTaskRegistry& background,
             hooks::HookPoint before_command)
        : live_(std::move(live)),
          store_(store),
          background_(background),
          before_command_(std::move(before_command)) {
        spec_.name = "bash";
        spec_.definition.name = spec_.name;
        // The file-tool steer names no tools: a preset may grant bash without
        // them (explore has read/grep/glob but no edit/write), and tools-fs
        // can be disabled.
        //
        // No kill deadline the model must guess: a command still running
        // after the operator's foreground wait moves to the background as a
        // task, so a guess that was too short no longer throws the work away.
        //
        // The shell is named but not quoted from the config: `shell` is an
        // operator choice of POSIX shell, and the default /bin/sh is dash on
        // Debian/Ubuntu -- a model that writes bash-only syntax for a tool
        // named `bash` gets a syntax error it cannot attribute.
        spec_.definition.description =
            "Run a shell command through a POSIX shell (`/bin/sh -c` by default), not bash: "
            "bash-only syntax ([[ ]], arrays, `set -o pipefail`, {a,b} brace expansion) may "
            "fail. stdout and stderr are returned together; very long output "
            "is truncated in the middle; a non-zero exit status is an error. Everything "
            "returned enters the context: pipe to a filter (`| tail -50`, `| grep -i error`) "
            "rather than returning a huge log. To read, search or edit files, prefer dedicated "
            "file tools when you have them over cat/grep/find/sed/echo-redirects; use "
            "{tool:bash} to run programs. The working directory and environment PERSIST across "
            "calls (except the cd/export of a command that ran on in the background): use `cd` "
            "and `export` normally; restart=true resets both. "
            "While the shell is anywhere but the project root (and on the call that moves it "
            "back), the result ends with `[cwd: ...; project_root: ...]`; no such line means you "
            "are at the project root, unless the call was denied or cancelled before it ran. "
            "A command still running after a while continues in the background as a task: the "
            "result says so and gives its id, and the rest of its output and its exit status come "
            "later. To start "
            "one there at once (a server, a watcher), pass detach=true -- never nohup/&: a "
            "backgrounded child left holding the output is killed with the whole process group "
            "shortly after the shell exits.";
        spec_.definition.input_schema = {
            {"type", "object"},
            {"properties",
             {{"command",
               {{"type", "string"}, {"description", "The command line, in POSIX sh syntax"}}},
              {"timeout",
               {{"type", "integer"},
                {"minimum", 1},
                // No configured numbers here: the definition must not change
                // with the config (a live change, and the prompt cache). A
                // timed-out result says whose limit it was (TimeoutReason).
                {"description",
                 "Kill deadline in seconds, only when you know one is right (a probe that "
                 "must answer within seconds): at it the command's process group is killed, "
                 "in the foreground or the background. Omitted (the usual case): only the "
                 "operator's safety limit applies."}}},
              {"restart",
               {{"type", "boolean"},
                {"description", "Reset cwd and environment to their defaults before running"}}},
              {"detach",
               {{"type", "boolean"},
                {"description",
                 "Start in the background now: returns a task id and pid at once. It starts in "
                 "the shell's current directory and environment. " +
                     ResultDelivery("") + " " + kNoPolling +
                     " For mid-run output, redirect it to a file in the command and read that "
                     "file. The task is killed when the session ends; stop it sooner with "
                     "kill -- -PID."}}}}},
            {"required", nlohmann::json::array({"command"})}};
        spec_.definition.input_schema["additionalProperties"] = false;
    }

    const ToolSpec& spec() const override { return spec_; }

    // Not parallel-safe: the per-session cwd/env map below is adopted wholesale
    // after each command, so two concurrent invocations in one session would
    // race the adopt step (`cd A` in one call landing under another call's
    // result). Serialized per session by the agent loop; see Tool::parallel_safe.
    bool parallel_safe() const override { return false; }

    // ctrl+alt+b: a running foreground command can become a background task.
    bool backgroundable() const override { return true; }

    // Pattern rules match the command line (trimmed, its inert redirects cut
    // -- ScanResult::line): the one subject bash has. The executor matches
    // with the command flavor -- '/' is an ordinary character, so "git *"
    // covers "git status src/x".
    std::optional<std::string> PatternSubject(const nlohmann::json& input) const override {
        if (!input.is_object() || !input.contains("command") || !input.at("command").is_string()) {
            return std::nullopt;
        }
        const auto command = input.at("command").get<std::string>();
        if (command.find_first_not_of(" \t\r\n") == std::string::npos) return std::nullopt;
        std::string line = ScanCommand(command).line;
        if (line.empty()) return std::nullopt;
        return line;
    }

    // Stages: what the scanner already parses out of the command string (one
    // per `command` node -- pipeline stages, subshells, substitutions), handed
    // to the pattern layer. Eligibility is the scanner's call, surfaced through
    // PatternAllowEligible below: when the parse is shaky or a stage writes a
    // file, allow rules go inert and this list is extra matching surface for
    // ask/deny rules only.
    std::optional<std::vector<std::string>> PatternStages(
        const nlohmann::json& input) const override {
        if (!input.is_object() || !input.contains("command") ||
            !input.at("command").is_string()) {
            return std::nullopt;
        }
        const auto command = input.at("command").get<std::string>();
        if (command.find_first_not_of(" \t\r\n") == std::string::npos) return std::nullopt;
        // A filter on a pipe needs no allow (ScanResult::filter_stages);
        // PatternRestrictSubjects still hands it to ask/deny rules.
        ScanResult scan = ScanCommand(command);
        std::vector<std::string> stages;
        for (auto& stage : scan.stages) {
            if (std::find(scan.filter_stages.begin(), scan.filter_stages.end(), stage) ==
                scan.filter_stages.end()) {
                stages.push_back(std::move(stage));
            }
        }
        return stages;
    }

    // Alternate spellings of every stage (stage_normalize.hpp), for ask/deny
    // rules only: `"rm *": deny` also catches `/bin/rm`, `'rm'`, `sudo rm`,
    // `command rm`, `xargs rm` -- and `FOO=1 rm`, through the stage without
    // its env prefix; `"grep -r*"` catches `grep -nR`, `grep x --recursive`.
    std::vector<std::string> PatternRestrictSubjects(const nlohmann::json& input) const override {
        if (!input.is_object() || !input.contains("command") ||
            !input.at("command").is_string()) {
            return {};
        }
        const ScanResult scan = ScanCommand(input.at("command").get<std::string>());
        std::vector<std::string> out;
        for (const auto& stage : scan.stages) {
            for (auto& variant : NormalizedStageVariants(stage)) out.push_back(std::move(variant));
        }
        // The filters PatternStages leaves to no allow: ask/deny rules see
        // them as written too.
        for (const auto& stage : scan.filter_stages) out.push_back(stage);
        for (const auto& stage : scan.unprefixed_stages) {
            out.push_back(stage);
            for (auto& variant : NormalizedStageVariants(stage)) out.push_back(std::move(variant));
        }
        // Every recursive grep as `grep -r ...`, so `"grep -r*"` names them
        // all (ScanResult::recursive_grep_spellings).
        for (const auto& spelling : scan.recursive_grep_spellings) out.push_back(spelling);
        return out;
    }

    // The scanner's verdict: an incomplete parse (`$X args`, `eval "$CMD"`) is
    // not what an allow rule on `git log` vouched for, so allow rules stay
    // inert for it. An input redirect (`head < f`) is a read, judged on its
    // own. An output redirect (`git log > f`) keeps them inert only while its target
    // is unknown: a resolved target is reported through WritesFiles and
    // judged as a write by `bash_redirect`, so the stages' allows no longer
    // have to vouch for it.
    bool PatternAllowEligible(const nlohmann::json& input) const override {
        if (!input.is_object() || !input.contains("command") ||
            !input.at("command").is_string()) {
            return false;
        }
        const ScanResult scan = ScanCommand(input.at("command").get<std::string>());
        if (scan.allow_eligible) return true;
        const bool stages_eligible = scan.complete && !scan.stages.empty() && !scan.expands_braces;
        return stages_eligible && scan.writes_files && scan.write_targets_known;
    }

    std::string_view write_rule() const override { return kRedirectRule; }

    // The redirect targets (and a known reader's output files), resolved
    // against the session's cwd -- where the command starts; a `cd` in it is
    // not followed (README, "Known limits"). When any target is unknown (`>
    // ~/x`, `> $OUT`) the call is reported as writing where it cannot say:
    // the executor then judges it as a write outside the project, so `bash:
    // allow` alone never waves it through (PatternAllowEligible is false
    // for it too). The literal targets are reported beside it all the same:
    // each is judged on its own and can only tighten the verdict, so `echo a
    // > .env && echo b > $OUT` is denied for `.env`, not merely asked about.
    FileWrites WritesFiles(const nlohmann::json& input, const ToolContext& ctx) const override {
        if (!input.is_object() || !input.contains("command") ||
            !input.at("command").is_string()) {
            return {};
        }
        const ScanResult scan = ScanCommand(input.at("command").get<std::string>());
        if (!scan.writes_files) return {};
        FileWrites writes;
        const auto state = StateForCall(input, ctx);
        for (const auto& target : scan.write_targets) {
            writes.paths.push_back(state.cwd / target);  // an absolute target replaces
        }
        writes.unresolved = !scan.write_targets_known;
        return writes;
    }

    std::string_view read_rule() const override { return kReadRule; }

    // The files the call names as reads (ScanResult::read_targets),
    // resolved against the session's cwd as the writes are, and those named
    // from `~` under the session's $HOME; for a path the scan could not
    // name, the call is reported as reading where it cannot say (refused
    // only where reads outside the project are denied). A recursive read's
    // directory is one path like any other: what lies under it is not
    // enumerated. The grep tool is the search that judges each file it
    // opens.
    FileReads ReadsFiles(const nlohmann::json& input, const ToolContext& ctx) const override {
        if (!input.is_object() || !input.contains("command") ||
            !input.at("command").is_string()) {
            return {};
        }
        const ScanResult scan = ScanCommand(input.at("command").get<std::string>());
        FileReads reads;
        reads.unresolved = !scan.read_targets_known;
        if (scan.read_targets.empty() && scan.home_read_targets.empty()) return reads;
        const auto state = StateForCall(input, ctx);
        for (const auto& target : scan.read_targets) reads.paths.push_back(state.cwd / target);
        if (!scan.home_read_targets.empty()) {
            const auto home = state.env.find("HOME");
            if (home == state.env.end() || !std::filesystem::path(home->second).is_absolute()) {
                reads.unresolved = true;  // `~` expands to nothing that can be named
            } else {
                for (const auto& rest : scan.home_read_targets) {
                    reads.paths.push_back(std::filesystem::path(home->second) / rest);
                }
            }
        }
        return reads;
    }

    // The live row's header: the command itself, as a shell would show it.
    std::string Summary(const nlohmann::json& input) const override {
        const auto it = input.find("command");
        return it != input.end() && it->is_string() ? "$ " + it->get<std::string>() : std::string();
    }

    // Bash keeps the interface default for path confinement: there is no sound
    // way to know which paths an arbitrary command touches. A background
    // command is the same command string through the same shell, so disclosure
    // and the grant conjunction are identical either way -- detach changes
    // WHEN the operator waits, never WHAT is being approved.
    // The state the call's command will run in: the seed when it restarts
    // the shell (execute resets before launching), the session's otherwise.
    // Disclosure, the read/write targets and the hook resolve against it, so
    // a PATH an earlier call exported cannot name the binary a restarted call
    // is granted for.
    SessionShellState StateForCall(const nlohmann::json& input, const ToolContext& ctx) const {
        const auto restart = input.is_object() ? input.find("restart") : input.end();
        if (input.is_object() && restart != input.end() && restart->is_boolean() &&
            restart->get<bool>()) {
            return store_.Fresh(ctx.project_root);
        }
        return store_.Snapshot(ctx.session_id, ctx.project_root, ctx.session_lifetime);
    }

    PermissionDisclosure Disclose(const nlohmann::json& input,
                                  const ToolContext& ctx) const override {
        PermissionDisclosure disclosure;
        if (!input.contains("command") || !input.at("command").is_string()) {
            disclosure.summary = "bash: <invalid input>";
            disclosure.complete = false;
            return disclosure;
        }
        const auto command = input.at("command").get<std::string>();
        disclosure.summary = "bash: " + command;

        const auto state = StateForCall(input, ctx);
        const auto scan = ScanCommand(command);
        disclosure.complete = scan.complete;

        std::set<std::string> offered;
        for (const auto& word : scan.command_words) {
            const auto resolved = ResolveOnPath(state, word);
            // A word that resolves to nothing -- a builtin like `export`, or a
            // typo that will fail at exec -- has no binary to grant, so it
            // contributes no offer.
            //
            // No builtin table, deliberately. It would have to track the
            // *configured* shell's builtin set to be right, and getting it wrong
            // in the permissive direction is the dangerous half. Resolution
            // instead errs the safe way: macOS ships /usr/bin/cd, so `cd sub &&
            // ls` offers a grant for a binary the shell will never actually
            // exec. That over-discloses, which only ever makes the conjunction
            // stricter -- more keys to hold, never fewer.
            if (!resolved) continue;
            const auto path = resolved->string();
            // Two spellings of one binary (`ls`, `/bin/ls`) are one grant.
            if (!offered.insert(path).second) continue;
            // The label carries the blanket wording itself (consent-scoping
            // rule 5): the modal prints labels verbatim, and not every
            // tool's grant is about arguments.
            disclosure.grants.push_back(GrantOffer{"bash:" + path, path + " * (any arguments)"});
        }
        return disclosure;
    }

    ToolResult execute(const nlohmann::json& input, ToolContext& ctx) override {
        const auto started = std::chrono::steady_clock::now();

        if (!input.contains("command") || !input.at("command").is_string()) {
            return Reject(ctx, started, "missing required string field: command", "<invalid>");
        }
        const auto command = input.at("command").get<std::string>();

        // Checked rather than value(): a mistyped flag is a clear error, not an
        // exception that would unwind out of execute() with no one to catch it.
        bool restart = false;
        if (input.contains("restart")) {
            if (!input.at("restart").is_boolean()) {
                return Reject(ctx, started, "restart must be a boolean", command);
            }
            restart = input.at("restart").get<bool>();
        }

        // One name for the background mode: a second spelling (an alias once
        // kept for a post-trained habit) let a model send both with
        // conflicting values. The schema is closed, so a model still sending
        // the old name is refused by the executor, naming the field.
        bool detach = false;
        if (input.contains("detach")) {
            if (!input.at("detach").is_boolean()) {
                return Reject(ctx, started, "detach must be a boolean", command);
            }
            detach = input.at("detach").get<bool>();
        }
        const bool background = detach;

        // One snapshot for the whole call: a reconfigure lands between calls.
        const std::shared_ptr<const BashSettings> settings = live_->Get();
        std::optional<std::int64_t> requested_ms;
        if (input.contains("timeout")) {
            if (!input.at("timeout").is_number_integer()) {
                return Reject(ctx, started, "timeout must be an integer", command);
            }
            const auto seconds = input.at("timeout").get<std::int64_t>();
            if (seconds <= 0) {
                return Reject(ctx, started, "timeout must be positive", command);
            }
            // Range-checked before the widening to ms, not after: an
            // unchecked `seconds` near INT64_MAX overflowed the multiply
            // (UB), and a wrapped negative deadline passed every std::min
            // below, reaching DrainAndReap as a negative deadline.
            if (seconds > common::MillisToSeconds(std::numeric_limits<std::int64_t>::max())) {
                return Reject(ctx, started, "timeout is out of range", command);
            }
            requested_ms = common::SecondsToMillis(seconds);
        }
        const Deadline deadline = CallDeadline(ctx, requested_ms);

        // --- tools-bash.before_command: this plugin's own hook point ----------
        //
        // Veto-capable and synchronous, on the session worker: the natural
        // seam is right before spawn, so a guard script can refuse one
        // invocation at a finer grain than core's pre_tool_use -- the payload
        // carries the RESOLVED program path (the same disclosure-time
        // resolution the Ask prompt shows, session PATH included), not just
        // the tool name. A block becomes an error ToolResult; a broken script
        // fails open at the dispatcher, never here.
        //
        // Resolved against the state the command will run in (the seed for
        // a restart, without resetting yet), and placed BEFORE the restart
        // below: a blocked invocation must not have wiped the session's cwd
        // and environment on its way out -- the same rule the restart line's
        // own comment states.
        if (before_command_.enabled()) {
            const auto hook_state = StateForCall(input, ctx);
            const auto scan = ScanCommand(command);
            std::vector<std::string> resolved_programs;
            for (const auto& word : scan.command_words) {
                if (auto program = ResolveOnPath(hook_state, word)) {
                    resolved_programs.push_back(program->string());
                }
            }
            // Filters match one string field exactly (docs/EXTENSIBILITY.md:
            // "exact equality on declared string fields"), so a single
            // payload can carry only one "program" value. Emitting once per
            // resolved program -- instead of once with just the first -- is
            // what makes a filter on `program` see every program the line
            // will exec: "echo starting && rm -rf build" resolves `echo`
            // first, so stopping at the first resolution let a guard hook
            // written for rm never fire. First Block wins, same rule a
            // hooks.json action list already uses for one payload.
            // A command with no resolvable program (an assignment, a
            // builtin) still emits once with no "program" field, matching
            // hooks that filter on something else or nothing at all.
            if (resolved_programs.empty()) resolved_programs.emplace_back();
            for (const auto& program : resolved_programs) {
                nlohmann::json payload{{"session_id", ctx.session_id}, {"command", command}};
                if (!program.empty()) payload["program"] = program;
                if (auto blocked = before_command_.Emit(std::move(payload), ctx.is_cancelled)) {
                    ctx.logger.warn("bash[{}] before_command hook blocked '{}': {}",
                                    ctx.session_id, command, *blocked);
                    return WithStandingCwdNote(Error("blocked by hook: " + *blocked), ctx);
                }
            }
        }

        // After validation, never before: a rejected invocation must not have
        // wiped the session's cwd and environment on its way out.
        if (restart) store_.Reset(ctx.session_id, ctx.project_root);

        if (background) {
            return WithStandingCwdNote(ExecuteBackground(ctx, *settings, command, deadline), ctx);
        }

        const auto state =
            store_.Snapshot(ctx.session_id, ctx.project_root, ctx.session_lifetime);
        // For every result that adopts no state (spawn failure, io error,
        // cancel, timeout, ctrl+alt+b): the shell stays where `state` put it, and
        // the description promises the note whenever that is away from the
        // root -- its absence is read as "at the project root".
        const std::string standing_note = CwdNote(state.cwd, state.cwd, ctx.project_root);
        const auto with_standing_note = [&standing_note](ToolResult result) {
            AppendNote(result, standing_note);
            return result;
        };

        // The RLIMIT_CPU backstop is fixed at launch and cannot be raised on
        // a running process portably: sized from the whole run's deadline,
        // which a move to the background keeps, so a CPU-bound command
        // handed off mid-run does not die of SIGXCPU instead of finishing.
        auto proc =
            LaunchProcess(WrapCommand(command), state, *settings, deadline.ms, ctx.logger);
        if (!proc.ok) {
            const auto duration_ms = ElapsedMs(started);
            ctx.logger.warn("bash[{}] spawn failed: {} ({} ms)", ctx.session_id, proc.spawn_error,
                            duration_ms);
            return with_standing_note(Error(kShellNotStarted));
        }
        // Degraded backstops (host caps RLIMIT_* below the request) still run:
        // say so, or a capped host's commands run silently weaker than asked.
        if (!proc.warnings.empty()) {
            ctx.logger.warn("bash[{}]: rlimit backstops clamped by the host: {}", ctx.session_id,
                            proc.warnings);
        }

        // Stop waiting, keep the process: on ctrl+alt+b (BackgroundToolCalls), or
        // once the call has held the turn for the operator's foreground wait
        // (ToolContext::auto_detach). Only when the result can be collected
        // later at all; for ctrl+alt+b only a request that landed while THIS call
        // runs (ToolContext::background_base). A refused attempt rebases, or
        // for the automatic one switches it off, so each is one attempt.
        // What fired it, recorded when it fires: read again after the drain
        // returned, a press landing in between would be mislabeled and
        // swallowed by the rebase below.
        bool fired_by_user = false;
        std::uint64_t fired_generation = 0;
        const auto handoff = [&ctx, started, &fired_by_user, &fired_generation] {
            if (!ctx.schedule_injection) return false;
            if (ctx.BackgroundRequested()) {
                fired_by_user = true;
                fired_generation = ctx.cancel_token->BackgroundGeneration();
                return true;
            }
            if (ctx.auto_detach.count() > 0 && ElapsedMs(started) >= ctx.auto_detach.count()) {
                fired_by_user = false;
                return true;
            }
            return false;
        };
        tools::ToolOutputSpill spill = tools::ToolOutputSpill::For(ctx);
        auto outcome =
            RunProcess(std::move(proc), settings->max_output_bytes, deadline.ms, ctx, spill,
                       std::string(), handoff);
        while (outcome.handed_off) {
            const bool by_user = fired_by_user;
            if (auto ack = HandOff(ctx, *settings, command, state, started, deadline, by_user,
                                   outcome, spill)) {
                return with_standing_note(std::move(*ack));
            }
            // Refused: the process is back in outcome.proc, untouched. Keep
            // waiting in the foreground on the remaining budget; what was
            // read so far leads what comes next -- in the result and in the
            // one spill file (a second spill under this tool_use_id would
            // truncate the file the first part may already have filled).
            // A refused press is spent (a later one still counts); the
            // automatic move is spent too, by either refusal: it would be
            // refused again for the same reason.
            if (by_user) ctx.background_base = fired_generation;
            ctx.auto_detach = std::chrono::milliseconds::zero();
            const std::int64_t remaining =
                deadline.ms > 0 ? std::max<std::int64_t>(1, deadline.ms - ElapsedMs(started)) : 0;
            // The cap is the call's, not each drain's: what was shown so far
            // comes off it, or every refused press added another cap's worth.
            const std::int64_t cap_left = std::max<std::int64_t>(
                0, settings->max_output_bytes - static_cast<std::int64_t>(outcome.shown));
            auto rest = RunProcess(std::move(outcome.proc), cap_left, remaining, ctx, spill,
                                   spill.started() ? std::string() : outcome.output, handoff);
            rest.output = outcome.output + rest.output;
            rest.total += outcome.total;
            rest.shown += outcome.shown;
            rest.state_payload = outcome.state_payload + rest.state_payload;
            // Each drain's cap is its own: together they can pass it.
            rest.state_overflow = rest.state_overflow || outcome.state_overflow ||
                                  rest.state_payload.size() > kMaxStatePayloadBytes;
            // Never adopted once over: not kept either, or it grew per press.
            if (rest.state_overflow) rest.state_payload.clear();
            // A pipe an earlier drain lost stays lost (drain.hpp: io_error
            // survives a handoff).
            // The first error names the first loss.
            if (outcome.io_error) {
                rest.io_error = true;
                rest.io_error_message = std::move(outcome.io_error_message);
            }
            outcome = std::move(rest);
        }
        FinishSpill(outcome, spill);
        const auto duration_ms = ElapsedMs(started);

        // A grandchild held the output pipe past the shell's exit and was
        // killed by the idle rule. The shell's real status stays the primary
        // fact (success OR error); the note rides on top on both paths.
        const std::string grandchild_note =
            outcome.detached_grandchild
                ? "[a process this command left running is holding the output pipe; the "
                  "process group was killed. For long-running work use detach=true, or fully "
                  "redirect the child's stdio: cmd > log 2>&1 < /dev/null &]"
                : "";

        // The captured output leads every failure result: it is usually the most
        // useful thing the model can see (the error message, the partial log).
        // With no note, the output is returned verbatim -- no separator churn.
        // Only the io-error, cancel and timeout returns use it: they adopt no
        // state.
        const auto with_output = [&](const std::string& footer) {
            return ComposeResult(outcome.output, footer, JoinNotes(grandchild_note, standing_note));
        };
        // What was read before the error, and FinishSpill's note on where the
        // rest is saved, lead this one too.
        if (outcome.io_error) {
            ctx.logger.warn("bash[{}] io error running '{}': {} ({} ms)", ctx.session_id, command,
                            outcome.io_error_message, duration_ms);
            return Error(
                with_output("[failed reading command output: " + outcome.io_error_message + "]"));
        }
        // The run's facts as fields -- a client shows the status as a badge
        // instead of parsing the footer text the model gets.
        const auto display = [&](const nlohmann::json& facts) {
            auto payload = ProcessDisplay(command, state.cwd, duration_ms, outcome.output);
            payload.update(facts);
            if (outcome.detached_grandchild) payload["detached_grandchild"] = true;
            return payload;
        };

        if (outcome.cancelled) {
            ctx.logger.info("bash[{}] cancelled '{}' after {} ms", ctx.session_id, command,
                            duration_ms);
            return WithDisplay(
                Error(with_output("[cancelled after " + std::to_string(duration_ms) + " ms]")),
                display({{"cancelled", true}}));
        }
        if (outcome.timed_out) {
            ctx.logger.warn("bash[{}] timed out: '{}' ({} ms)", ctx.session_id, command,
                            duration_ms);
            return WithDisplay(
                Error(with_output("[timed out after " + FormatDuration(deadline.ms) +
                                  TimeoutReason(deadline) + "; process group killed]")),
                display({{"timed_out", true}}));
        }

        // Adoption happens only AFTER the failure returns above, and that
        // ordering is load-bearing: a cancelled or timed-out command was
        // killed mid-drain, so a payload that still parses is a truncated
        // prefix of the real trailer -- adopting it wholesale-replaces the
        // session env with a partial one (a dropped PATH strands every later
        // call). Same all-or-nothing rule as the overflow latch in
        // RunProcess; the all-or-nothing PARSE (ParseStatePayload) cannot see
        // this case, because a valid prefix is indistinguishable from a
        // complete state.
        // Told to the model (not just the UI) so it has real grounding for
        // "am I already there" instead of defensively re-`cd`-ing every call:
        // ToolResult::display is UI-only and never reaches content_text.
        // Every call while the shell is away from the project root, not just
        // the one that moved it: a `cd` many calls back is out of the
        // model's view, and later commands silently ran somewhere else.
        std::filesystem::path final_cwd = state.cwd;
        // A shell killed by a signal, or one whose status is unknown (ECHILD),
        // may have written only part of its state before dying, and a prefix
        // parses: adopted, it would replace the environment with a partial
        // one. Its state stays as it was.
        const bool finished = !outcome.reap_error && !WIFSIGNALED(outcome.wait_status);
        if (!finished) {
            // Nothing adopted.
        } else if (outcome.state_overflow) {
            ctx.logger.warn("bash[{}] fd-9 state payload exceeded {} bytes; cwd and environment "
                            "left unchanged",
                            ctx.session_id, kMaxStatePayloadBytes);
        } else if (const auto new_cwd =
                       AdoptShellState(ctx, state.generation, outcome.state_payload)) {
            final_cwd = *new_cwd;
        }
        const std::string cwd_note = CwdNote(state.cwd, final_cwd, ctx.project_root);
        // Combines the grandchild teaching note with the cwd note: both are
        // bracketed one-liners appended after the output, same join rule
        // ComposeResult already uses for footer+note.
        const std::string notes = JoinNotes(grandchild_note, cwd_note);
        const auto with_notes = [&](const std::string& footer) {
            return ComposeResult(outcome.output, footer, notes);
        };

        if (outcome.reap_error) {
            // ECHILD: the pid was reaped out from under us, so the status in
            // wait_status is meaningless. Reporting it (0 would mean success)
            // instead of silently calling the command a clean exit.
            return WithDisplay(
                Error(with_notes("[could not determine exit status (process already reaped)]")),
                display(nlohmann::json::object()));
        }
        if (WIFSIGNALED(outcome.wait_status)) {
            const int sig = WTERMSIG(outcome.wait_status);
            ctx.logger.warn("bash[{}] '{}' terminated by signal {} ({} ms)", ctx.session_id,
                            command, sig, duration_ms);
            return WithDisplay(
                Error(with_notes(SignalFooter(sig, *settings, ctx.logger))),
                display({{"signal", sig}}));
        }

        const int code = WIFEXITED(outcome.wait_status) ? WEXITSTATUS(outcome.wait_status) : -1;
        if (code == 0) {
            ctx.logger.info("bash[{}] ok: '{}' ({} ms)", ctx.session_id, command, duration_ms);
            // Verbatim when there is no note; the note (with_notes) only when
            // the detached-grandchild or cwd-change note applies.
            return ToolResult{false, notes.empty() ? outcome.output : with_notes(""),
                              display({{"exit_code", 0}})};
        }
        ctx.logger.warn("bash[{}] exit {}: '{}' ({} ms)", ctx.session_id, code, command,
                        duration_ms);
        return WithDisplay(Error(with_notes("[exit status: " + std::to_string(code) + "]")),
                           display({{"exit_code", code}}));
    }

private:
    // The background path. The tool call returns an acknowledgment immediately;
    // the watcher thread drains output, reaps, and reports the result through
    // the deferred-completion handles on the context. Session state is NOT
    // adopted from a background command: its final cwd/env is stale by the time
    // it reports, and adopting it would stomp whatever foreground calls set up
    // in between.
    ToolResult ExecuteBackground(ToolContext& ctx, const BashSettings& settings,
                                 const std::string& command, const Deadline& deadline) {
        if (!ctx.schedule_injection) {
            // Without the injection channel the result would be silently lost
            // at completion. The synchronous path always works; refuse this
            // one with the reason rather than start work nobody can collect.
            return Error("background execution is unavailable in this session "
                         "(no deferred-completion channel); run the command in the "
                         "foreground, or leave a long-running process behind with full "
                         "redirection: cmd > log 2>&1 < /dev/null &");
        }
        // The same deadline as in the foreground: the model's timeout, else
        // only the operator's cap -- a long-running build is the entire point
        // of the mode. 0 = none.
        const std::int64_t bg_timeout = deadline.ms;

        const auto state =
            store_.Snapshot(ctx.session_id, ctx.project_root, ctx.session_lifetime);

        BackgroundTaskRegistry::WatchHandles handles;
        handles.emit_output = ctx.emit_output;
        handles.schedule_injection = ctx.schedule_injection;
        handles.emit_task_event = ctx.emit_task_event;
        handles.session_lifetime = ctx.session_lifetime;
        handles.tool_use_id = ctx.tool_use_id;
        handles.logger = &ctx.logger;

        std::string error;
        auto started_task =
            background_.Start(ctx.session_id, command, state, settings, bg_timeout,
                              std::move(handles), tools::ToolOutputSpill::For(ctx), &error);
        if (!started_task) {
            ctx.logger.warn("bash[{}] background start rejected: {} ({})", ctx.session_id, error,
                            command);
            return Error(error);
        }
        ctx.logger.info("bash[{}] background {}: '{}' (pid {}, timeout {} ms)", ctx.session_id,
                        started_task->id, command, started_task->pid, bg_timeout);

        // The acknowledgment. pid == pgid (the child setsid()s), so `kill -- -pid`
        // reaches the whole tree -- the model can clean up its own task with an
        // ordinary bash call. Mid-run output is the command's own redirect-to-file,
        // not a bespoke output tool: pipes and redirection are the reason this
        // tool has no schema knobs, and detach changes nothing. The ack names
        // this call's tool_use_id so the model can match the later <task-result>.
        return ToolResult{
            false,
            "running detached as task " + started_task->id + " (pid " +
                std::to_string(started_task->pid) +
                (deadline.supplied ? ", timeout " + FormatDuration(bg_timeout) +
                                         (deadline.capped ? " -- capped: the longest a "
                                                            "command may run"
                                                          : "")
                                   : std::string()) +
                "). " +
                ctx.ResolveToolReferences(ResultDelivery(ctx.tool_use_id) + " " + kNoPolling) +
                " Mid-run output is readable only if the command redirects it to a file. The "
                "task is killed when this session ends; to stop it sooner: kill -- -" +
                std::to_string(started_task->pid)};
    }

    // The handoff, on ctrl+alt+b or the automatic foreground wait: the foreground
    // command's live process becomes a background task
    // (BackgroundTaskRegistry::Adopt), and the model gets the output so far
    // plus how its result arrives. nullopt = refused (limit, budget spent,
    // no watcher): the process stays in outcome.proc and the caller keeps
    // waiting on it. Session state is not adopted, as for any background
    // command -- it reports after the fact.
    std::optional<ToolResult> HandOff(ToolContext& ctx, const BashSettings& settings,
                                      const std::string& command,
                                      const SessionShellState& state,
                                      std::chrono::steady_clock::time_point started,
                                      const Deadline& deadline, bool by_user,
                                      RunOutcome& outcome, tools::ToolOutputSpill& spill) {
        const std::int64_t elapsed_ms = ElapsedMs(started);
        // The deadline bounds the WHOLE run, the foreground part included:
        // a move must not become a way to run past it. 0 = none.
        const std::int64_t remaining = deadline.ms > 0 ? deadline.ms - elapsed_ms : 0;
        const auto refuse = [&](const std::string& reason) -> std::optional<ToolResult> {
            ctx.logger.info("bash[{}] background handoff refused for '{}': {}", ctx.session_id,
                            command, reason);
            // The operator pressed a key and is watching this row (or the
            // automatic move just failed under their eyes): say why nothing
            // happened, on the row itself.
            if (ctx.emit_output) {
                ctx.emit_output("\n[not moved to the background: " + reason + "]\n");
            }
            return std::nullopt;
        };
        if (deadline.ms > 0 && remaining <= 0) {
            return refuse("it already ran past its deadline of " + FormatDuration(deadline.ms));
        }

        BackgroundTaskRegistry::WatchHandles handles;
        handles.emit_output = ctx.emit_output;
        handles.schedule_injection = ctx.schedule_injection;
        handles.emit_task_event = ctx.emit_task_event;
        handles.session_lifetime = ctx.session_lifetime;
        handles.tool_use_id = ctx.tool_use_id;
        handles.logger = &ctx.logger;

        // Its own file: the foreground part may already have spilled under
        // the call's tool_use_id, and the result below names that file.
        tools::ToolOutputSpill background_spill(
            ctx.project_root, ctx.session_id,
            ctx.tool_use_id.empty() ? std::string() : ctx.tool_use_id + "-background.txt");
        std::string error;
        const auto task = background_.Adopt(ctx.session_id, command, outcome.proc, settings,
                                            remaining, std::move(handles),
                                            std::move(background_spill), &error);
        if (!task) return refuse(error);
        // Only now: a refusal keeps draining into the same spill.
        FinishSpill(outcome, spill);
        // The note calls the file "the full output", but it holds only what
        // ran before the move: the mirror of the task's own spill note.
        if (spill.started() && spill.ok()) {
            outcome.output += "\n[the saved file ends where the command moved to the background; "
                              "the rest comes with the task's result]";
        }
        ctx.logger.info("bash[{}] moved to background ({}) as {} after {} ms: '{}' (pid {}, {} ms "
                        "left)",
                        ctx.session_id, by_user ? "the user" : "auto-detach", task->id,
                        elapsed_ms, command, task->pid, remaining);

        const std::string footer =
            (by_user ? "[moved to the background by the user after " + FormatSpan(elapsed_ms) +
                           ": it continues as task "
                     : "[still running after " + FormatSpan(elapsed_ms) +
                           ": it continues in the background as task ") +
            task->id + " (pid " + std::to_string(task->pid) +
            (deadline.supplied
                 ? ", " + FormatSpan(remaining) +
                       (deadline.capped
                            ? " left: its timeout was capped at the longest a command may run"
                            : " left of its timeout")
                 : "") +
            "); the output above is what it printed so far. " +
            ctx.ResolveToolReferences(ResultDelivery(ctx.tool_use_id) + " " + kNoPolling) +
            " To stop it: kill -- -" + std::to_string(task->pid) + "]";
        auto display = ProcessDisplay(command, state.cwd, elapsed_ms, outcome.output);
        display["background_task"] = task->id;
        // A pipe lost before the handoff is not the task's to report: said
        // here, or the output above would pass for all it printed so far.
        const std::string lost = outcome.io_error ? "[failed reading command output: " +
                                                        outcome.io_error_message + "]"
                                                  : std::string();
        // Ahead of the footer, which says the output above is all so far.
        return ToolResult{false,
                          ComposeResult(outcome.output, lost.empty() ? footer : lost + "\n" + footer,
                                        ""),
                          std::move(display)};
    }

    // Returns the newly adopted cwd on success, so the caller can tell the
    // model when a command actually moved the shell, or the store's cwd when
    // a reset while it ran refused the adoption (nullopt: nothing was
    // adopted -- the command exited before the trailer ran, or the payload
    // was malformed).
    std::optional<std::filesystem::path> AdoptShellState(ToolContext& ctx,
                                                          std::uint64_t generation,
                                                          const std::string& payload) {
        if (payload.empty()) return std::nullopt;  // the command exited before the trailer ran
        const ShellState reported = ParseStatePayload(payload);
        if (!reported.ok) {
            ctx.logger.warn("bash[{}] ignoring malformed shell state ({} bytes); "
                            "cwd and environment left unchanged",
                            ctx.session_id, payload.size());
            return std::nullopt;
        }
        // Not adopted: the state was reset while the command ran, and the
        // reset stands -- so the cwd note names where the next command
        // starts, not where this one did.
        if (!store_.SetState(ctx.session_id, generation, reported.cwd, reported.env)) {
            return store_.Cwd(ctx.session_id).value_or(ctx.project_root);
        }
        return reported.cwd;
    }

    ToolResult Reject(ToolContext& ctx, std::chrono::steady_clock::time_point started,
                      const std::string& reason, const std::string& command) {
        ctx.logger.info("bash[{}] rejected: {} (command: '{}', {} ms)", ctx.session_id, reason,
                        command, ElapsedMs(started));
        return WithStandingCwdNote(Error(reason), ctx);
    }

    // The cwd note for a result that ran nothing in the foreground (rejected,
    // blocked, detached): the shell stays where the session state has it.
    // Read without seeding: an error path must not create the session's
    // state, and a session with none is at the project root.
    ToolResult WithStandingCwdNote(ToolResult result, const ToolContext& ctx) {
        if (const auto cwd = store_.Cwd(ctx.session_id)) {
            AppendNote(result, CwdNote(*cwd, *cwd, ctx.project_root));
        }
        return result;
    }

    ToolSpec spec_;
    std::shared_ptr<const common::LiveValue<BashSettings>> live_;
    BashSessionStateStore& store_;
    BackgroundTaskRegistry& background_;
    // This plugin's veto-capable hook point. See plugin.cpp for registration
    // and kBeforeCommandPoint for the name.
    hooks::HookPoint before_command_;
};

}  // namespace

std::unique_ptr<tools::Tool> MakeBashTool(
    std::shared_ptr<const common::LiveValue<BashSettings>> live, BashSessionStateStore& store,
    BackgroundTaskRegistry& background, hooks::HookPoint before_command) {
    return std::make_unique<BashTool>(std::move(live), store, background,
                                      std::move(before_command));
}

std::unique_ptr<tools::Tool> MakeBashTool(BashSettings settings, BashSessionStateStore& store,
                                          BackgroundTaskRegistry& background,
                                          hooks::HookPoint before_command) {
    return MakeBashTool(std::make_shared<common::LiveValue<BashSettings>>(std::move(settings)),
                        store, background, std::move(before_command));
}

}  // namespace minimal::tools_bash
