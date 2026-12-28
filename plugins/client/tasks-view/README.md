# tasks-view

The client-side UI for the [tasks](../../server/tasks/) server plugin: the
session's background tasks (`bash` commands, detached or moved there with
ctrl+alt+b; async `python_exec` requests; non-blocking subagents), on two
surfaces over one fetch path.

## What it provides

- **`{tasks}` status segment** — `bg 2` while the focused session has two
  tasks running; unfilled when none runs; ` (stale)` appended while the server
  connection is down. Placed on the left at 55, right after `{todo}`.
- **`tasks.panel` view** — a toggleable panel (default binding `alt+r`,
  rebindable under that id in `keybindings.json`; `/tasks` opens it too) with
  two surfaces, flipped with `Tab` while the panel has focus:
  - **This tab** — the focused session's tasks, running first: state,
    elapsed time (ticking while one runs), tool, and the command or request.
    Finished tasks stay listed (the newest 20) until the session ends.
  - **All tabs** — one line per open tab with tasks: how many run, how many
    finished.

Read-only: stopping a task from here is not offered yet.

## How the data moves

One background worker (`TasksFeed`, on the SDK's shared `SessionFeed` in
`sdk/session_feed.hpp`) owns every call to the server plugin: the
`changes` push stream, a cache per session, one filtered `list` call to seed
open tabs the stream has not pushed yet. If the stream is unavailable, cached
lists are marked stale and the open tabs are polled every 3 s; the stream is
retried after 30 s, backing off to 5 min while it keeps failing.

The server pushes on state changes only. A running task's elapsed time is
advanced on this side from when its push arrived (this machine's clock, never
the server's), and the panel asks for a redraw each second while it shows one.

Degrades, never crashes: no `client_api` seam → the plugin registers
nothing; no `focus` seam → no panel (the segment still runs). With the server
plugin disabled, the segment stays empty and the panel says `fetching…`.
