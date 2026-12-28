# tasks-view

The client-side UI for the [tasks](../../server/tasks/) server plugin: the
session's background tasks (`bash` commands, detached or moved there with
ctrl+alt+b; async `python_exec` requests; non-blocking subagents), on three
surfaces over one fetch path.

## What it provides

- **`{tasks}` status segment** — `bg 2` while the focused session has two
  tasks running; unfilled when none runs; ` (stale)` appended while the server
  connection is down. Placed on the left at 55, right after `{todo}`.
- **`tasks.panel` view** — a toggleable panel (default binding `alt+r`,
  rebindable under that id in `keybindings.json`; `/tasks` opens it too) on
  the widget kit's list widget. Its header holds the filters:
  - **scope** — a drop-down, `ctrl+a` steps it: **this tab** (the focused
    session's tasks, running first: state, elapsed time ticking while one
    runs, tool, and the command or request; finished tasks stay listed, the
    newest 20, until the session ends; "N running, M finished" below) or
    **all tabs** (one row per open tab with tasks -- how many run, how many
    finished -- unfolding with → to that tab's tasks);
  - **state chips** — `[x] running` (`ctrl+r`), `[x] done` (`ctrl+d`),
    `[x] failed` (`ctrl+f`; timed out and killed count as failed).

  Navigation only: ↑/↓, ←/→ to fold, Enter on a row of another tab focuses
  that tab; Tab then Space reaches the controls, a click works too. `/`
  opens the finder. Esc, or typing, gives the keyboard back to the prompt
  (what you typed goes there). The filters, what is unfolded and the cursor
  are kept per session: switching tabs and back finds the list as you left
  it.
- **`tasks.find` view** — the panel's finder, a modal over the same list
  and state: type to filter by a task's label, tool or id (the panel then
  shows `/ text` in its header), Enter shows the chosen task in the panel
  (in all tabs, a task of another tab focuses that tab, whose own list
  state then shows), Esc clears the text and then closes. No default key; bind `tasks.find` in `keybindings.json` to reach it
  from anywhere.

Every key is rebindable: the `list.*` actions shared by every list, and
`tasks.panel.running`, `tasks.panel.done`, `tasks.panel.failed`,
`tasks.panel.scope`.

Read-only: stopping a task from here is not offered yet.

The server's `list` answers a session's tasks whole (it does not page), so the
rows are paged on this side, behind the same data-source contract a
server-paged list uses (`tasks_list.hpp`).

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
nothing; no `focus` or `widgets` seam → no panel (the segment still runs). With the server
plugin disabled, the segment stays empty and the panel says `fetching…`.
