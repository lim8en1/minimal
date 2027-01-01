# checklist-view

The client-side UI for the [checklist](../../server/checklist/) server plugin's
data: two presentation surfaces over one fetch path.

## What it provides

- **`{todo}` status segment** — `todo 2/5 (1 active)` for the focused
  session; unfilled while the list is empty or not yet known; ` (stale)`
  appended while the server connection is down. Placed on the left at 50,
  after cost-view's segments and before tasks-view's `{tasks}`.
- **`checklist.panel` view** — a toggleable side view (the column at the
  frame's left, `ui.json`'s `side_panel`, which holds one side view at a
  time; drawn over the chat, and only while it has the keyboard, on a
  terminal under 100 columns or where the column would leave the chat fewer
  than 40; default binding `alt+l`, rebindable under that id in
  `keybindings.json`) with two surfaces, flipped with `Tab`
  (`checklist.panel.surface`) while the view has focus. The list keys scroll
  it (`list.up`/`list.down`, the page keys, `list.last`; `list.first`, Home,
  goes back to following the item in progress); a stale warning stays above
  the rows and the done count below them:
  - **This tab** — the focused session's tasklist (`[x]` done, `→` in
    progress, `[ ]` pending) with a `N/M done` footer; long lists scroll to
    the item in progress.
  - **All tabs** — one line per open tab with tasks (`display_name  d/t`,
    plus an active count), the focused tab marked. Display names come from
    the client's focus seam; closed tabs and tabs without tasks are not
    listed.

The view is strictly read-only: the model owns checklist mutations through
the checklist tools; a user edit here would race it.

## How the data moves

One background worker (`ChecklistFeed`, on the SDK's shared `SessionFeed` in
`sdk/session_feed.hpp`) owns every call to the server
plugin. It holds the `changes` push stream and caches each session's list;
both surfaces read the cache and nothing ever calls out from a render path
(the `StatusSegment::Render` cheap/never-block contract). Open tabs the
stream has not pushed yet are seeded with one filtered `list` call, so a tab
switch shows that tab's list at once.

If the stream is unavailable (an older server, a restart, transport loss),
cached lists are marked stale and the open tabs are polled with `list` every
3 s; the stream is retried after 30 s, backing off to 5 min while it keeps
failing.

Degrades, never crashes: no `client_api` seam → the plugin registers
nothing; no `focus` seam → the panel view is not registered (the segment
still runs, keyed by the frame's focused session id).
