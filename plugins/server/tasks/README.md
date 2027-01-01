# tasks

Background tasks -- work started by a tool call that outlives the call (a
detached or ctrl+alt+b-moved `bash` command, an async or demoted `python_exec`
request, a non-blocking `spawn_subagent` child): the operator's view of them,
and the model's way to wait for them inside its turn. The client half is
[tasks-view](../../client/tasks-view/).

## What it provides

- **`/tasks`** — opens the client's `tasks.panel` (display=View); a client
  without that view, `minimal run` among them, gets the session's tasks as the
  command's message: id, state, elapsed time, tool, pid, label.
- **`tasks.endpoint`** — the data path for any frontend, over the generic
  PluginCall/PluginSubscribe channel:
  - `list {"session_ids": [...]}` →
    `{"sessions": [{"session_id", "tasks": [...]}]}` — only sessions with
    tasks; `session_ids` omitted lists every one.
  - `changes` (subscribe) — `{"type": "tasks", "session_id", "tasks"}` on
    every change (an empty `tasks` is authoritative: none left), and
    `{"type": "heartbeat"}` while idle.

  A task is `{id, tool_use_id, tool, label, pid, state, elapsed_ms}`; `state`
  is `running`, `completed`, `failed`, `timed_out` or `killed`. `elapsed_ms`
  is as of the answer (a running task's keeps growing; consumers advance it
  themselves between pushes).
- **`tasks.rpc`** — the same `list` for other plugins.
- **`wait_tasks`** and **`wait_task`** — the tools: the model waits, inside
  its turn, for the calling session's background tasks and gets their
  results in the call's result instead of as a `<task-result>` message at a
  later turn. One operation each, every field it needs required:
  - `wait_tasks {"until": "all" | "any", "wait_s": N}`: `all` returns when
    none is left running, `any` when the first one finishes.
  - `wait_task {"task_id": "bg-1", "wait_s": N}` waits for that task (an
    unknown id is an error naming the running ones; one that already
    finished returns its result, or a note that it is not held here: an
    earlier wait returned it, or it comes as the `<task-result>` message --
    normally already delivered, see How it works). The id alone matches:
    each producer's ids carry their own prefix, so an id names one task.
  - Each finished task's result is the `<task-result>` text the injection
    would have carried, under a line naming the task. It is taken out of the
    session's injection queue (`ToolContext::claim_task_result`), so it is
    delivered once and, with `background_wake` on, wakes no turn afterwards.
  - `wait_s` (optional; seconds, fractions allowed, rounded to
    milliseconds) defaults to 10 minutes; a larger value than 1 hour waits 1
    hour (policy.hpp); `0` returns what has finished without waiting. It is
    a wait, never a kill: on timeout the call returns what finished and
    names what still runs; the tasks keep running and report on their own.
    With nothing pending `wait_tasks` returns once the index has had up to
    250 ms (`kIndexSettle`) to catch up with a task started a moment before,
    whatever `wait_s` says.
  - A turn cancel or the session's end ends the wait at once (it waits on
    the turn's cancel token), so it never holds up a shutdown.

  This is how a preset whose turn may only end through a tool call -- a
  node's `tool_choice: final`/`required` -- waits for work it detached,
  instead of polling or submitting early. `wait_tasks`' description tells
  the model that something that never ends (a server, a watcher) never
  finishes a wait: `all` would wait out the whole `wait_s`, so it waits on
  one task with `wait_task` or passes a short `wait_s`.

## How it works

It owns no tasks. Producers report lifecycle events through
`ToolContext::emit_task_event`; core forwards each one to session observers
as `SessionObserver::OnBackgroundTask` (tool name stamped), and this plugin
folds them into an in-memory index keyed by (tool, task id). Running tasks
come first, oldest first; the newest 20 finished ones are kept per session.
When a session ends its records are dropped: its tasks are being killed, and
no event for them follows.

Nothing is persisted. A background task cannot survive its session or the
server, so there is nothing for a restart or resume to show.

The wait tools read the same index: it waits on the turn's cancel token, which
the observer also notifies after every change to the waiting session's tasks. The index is fed
asynchronously, so an answer of "nothing pending" or "no such task" first
waits `kIndexSettle` (250 ms, policy.hpp) for it to catch up. Every producer
stages a task's result before it reports the end
(`ToolContext::schedule_injection`), so a task the index has seen end either
has its result in the queue, claimed at once, or had it delivered at a turn
boundary already -- or dropped (the injection queue refused it, or the task
was killed with its session, whose result is never staged), so `wait_task`'s
note names the `<task-result>` message without vouching that it is above. A
notification the observer dispatch dropped under load leaves a task out of
the index; its result then simply arrives as a `<task-result>` message.

Disabled, `/tasks`, the endpoint and the wait tools are gone; tasks still run
and report to the model and the transcript as before.

## Permissions

| Key | Default |
|---|---|
| `default` / `wait_tasks` / `wait_task` | `allow` |

Waiting changes nothing outside the turn: the tasks it waits on were started
-- and gated -- by their own tools. No patterns. Set per preset (`plugins: {tasks:
{permissions: ask}}`, or for one tool `tasks: {permissions: {wait_tasks: ask}}`). Defaults:
[permission.hpp](permission.hpp), which `plugins.d/tasks.json` `"permissions"` can redefine (rarely needed); the slice shape:
[docs/CONFIGURATION.md](../../../docs/CONFIGURATION.md#permissions).

## Configuration

None.

## Not here (yet)

Stopping a task from the operator's side. Today a task ends by itself: a
command or python run at the operator's runtime cap (`tools.max_runtime_s`,
state `timed_out`), when the model kills it (`kill -- -PID` for bash,
`python_interrupt`), or with its session.
