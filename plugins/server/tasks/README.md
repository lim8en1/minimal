# tasks

The operator's view of background tasks: work a tool started that outlives
the call (a detached or alt+b-moved `bash` command, an async or demoted
`python_exec` request, a non-blocking `spawn_subagent` child). The client
half is
[tasks-view](../../client/tasks-view/).

## What it provides

- **`/tasks`** — opens the client's `tasks.panel` (display=View); a client
  without that view, `minimal -p` among them, gets the session's tasks as the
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

Disabled, `/tasks` and the endpoint are gone; tasks still run and report to
the model and the transcript as before.

## Not here (yet)

Stopping a task from the operator's side. Today a task ends by itself, at its
timeout, when the model kills it (`kill -- -PID` for bash,
`python_interrupt`), or with its session.
