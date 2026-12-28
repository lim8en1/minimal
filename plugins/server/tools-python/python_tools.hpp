#pragma once

#include <memory>

#include "minimal/common/live_value.hpp"
#include "minimal/tools/tool.hpp"

#include "python_settings.hpp"
#include "python_store.hpp"

namespace minimal::tools_python {

// python_exec -- run code in this session's persistent interpreter.
//
//   detach = true: async. Acknowledges immediately ("py-N started"); the
//     result is INJECTED at a turn boundary as a separate <task-result>
//     message keyed to the original tool_use_id (llm::MakeTaskResultMessage)
//     -- not a tool result; on an idle session it lands in the next turn.
//     python_tasks and python_output read progress and partial stdout
//     meanwhile.
//   otherwise: sync. Blocks up to the operator's foreground wait
//     (ToolContext::auto_detach); then (or on ctrl+alt+b, or CancelTurn) the
//     request DEMOTES to async -- the interpreter and its state are
//     untouched, and the result still arrives by injection. Waits demote,
//     never destroy.
//   timeout (seconds, optional): the request's kill deadline, counted from
//     when it starts RUNNING (queue time excluded), never past the operator's
//     cap (ToolContext::max_runtime), which applies when it is omitted. On
//     expiry the request is soft-interrupted; if it ignores SIGINT for
//     grace_seconds, the interpreter is hard-killed (state LOST).
//   A ModuleNotFoundError result carries how to install the package
//     (RequestHandles::module_not_found_note), not the description.
//
// A fresh interpreter is started on first use. The environment is PER-PROJECT
// and shared by every agent in it: <project_root>/.venv, created on demand
// when the preset declares packages/requirements. The preset's DECLARED
// package contract is diffed against the interpreter's on EVERY call:
// additive entries are auto-installed; spec conflicts are reported loudly,
// once, and left to the model.
//
// `live` is read per call: a reconfigure applies from the next call.
// Everything an interpreter copies at spawn stays restart. The settings
// overload is fixed (tests).
std::unique_ptr<tools::Tool> MakePythonExecTool(
    std::shared_ptr<const common::LiveValue<PythonSettings>> live, InterpreterStore& store);
std::unique_ptr<tools::Tool> MakePythonExecTool(PythonSettings settings,
                                                InterpreterStore& store);

// python_tasks -- one status line per task, without blocking: running (with
// age and live-stream size), queued behind N, or finished (ok/failed, total
// runtime), then the running task's tail.
std::unique_ptr<tools::Tool> MakePythonTasksTool(InterpreterStore& store);

// python_output -- one task's output, without blocking: task_id, offset and
// length, all required. The offset is absolute in the LOGICAL stream (a
// running task's live ring; a finished task's capped capture), and a
// negative one counts back from its end. Responses carry the stream total
// and the next offset; bytes that fell out of the running ring come back as
// explicit gap markers. grep (optional regex) filters the slice's lines,
// matches carrying their stream byte offsets.
std::unique_ptr<tools::Tool> MakePythonOutputTool(PythonSettings settings,
                                                  InterpreterStore& store);

// python_input -- feed the stdin channel of the running code.
//
// Executed code's sys.stdin reads a dedicated pipe: a blocking input() parks
// the interpreter until python_input feeds a line (a newline is appended when
// absent). Interruptible like any blocking call (python_interrupt).
std::unique_ptr<tools::Tool> MakePythonInputTool(PythonSettings settings,
                                                 InterpreterStore& store);

// python_interrupt -- stop the currently-running request. Out-of-band
// SIGINT (never through the serialized queue -- a stuck driver cannot read
// one). The running request fails with KeyboardInterrupt; the interpreter
// and its state survive. Reports honestly whether it landed.
std::unique_ptr<tools::Tool> MakePythonInterruptTool(PythonSettings settings,
                                                     InterpreterStore& store);

// python_restart -- kill the interpreter: SIGTERM, then SIGKILL, to its
// process group, and reap. Pending requests
// get injected error results; the next python_exec starts a fresh
// interpreter. State is lost as an explicit choice. A separate tool from
// python_interrupt: the two have opposite consequences, and one boolean
// between them hid that.
std::unique_ptr<tools::Tool> MakePythonRestartTool(InterpreterStore& store);

}  // namespace minimal::tools_python
