# session-view

The session and subagent pickers, and the unit's member tree and finder.

## What it adds

- **View** `sessions` (modal): this project's stored sessions, newest first,
  with a `+ new session` row -- the top level only: a run another session
  launched and a run group's member fold under their launcher or group.
  The project's run groups stand among them by latest activity (by title,
  else name, under the name sort; a group first on a tie), one row each
  (`13:42 · review-main · 22 sessions · 1 failed · partial · report.md`):
  when it started (the time today, else the date), its title or name -- with
  its id's last four characters (`#7k2q`) when another group row shows the
  same one, as a tool's reruns titled by one request do -- and its status,
  `unfinished` for a group still `running` with no member live (its tool
  stopped before `minimal group finish`; the stored status is unchanged) --
  and, listing every project's, whose it is. `enter` (which also folds) or
  `→` unfolds one to its members, all of them up to the first 5000 (from any
  project, labelled with theirs; a larger group says it lists only those),
  `←` folds it. A session row carries its retention badge (blank for `keep`,
  the time left, `due` once it is up, `end` for a class purged when it ends,
  `?` for a class the server no longer defines, `rec` for a purged run's
  record) and `+N` when it has children; `→` on it opens the children view.
  `ctrl+k` sets the retention class of the highlighted session or group (a
  chooser of the server's classes). Arrow-down past the last row loads the
  next page (with no filter typed; the groups all come with the first, so
  one older than every session loaded sits last until its page is in); `tab`
  sorts by recency or name; `ctrl+a` lists every project's; `ctrl+d` deletes
  the highlighted session -- with
  its subagents and the runs it launched (the count is shown) -- or group
  (its members; the group's record stays) after a confirmation (`y`
  deletes; `n` or Escape cancels; Enter answers nothing) -- not a live (`●`)
  one, or a group with a live member, which the server keeps until it has
  ended (said up front, not after the confirmation). Enter opens a session's
  unit -- the tab already holding it, its run group's tab for a group's
  member, else a tab of its own: attached when it is still live, resumed
  from its transcript otherwise (`HostActions::OpenSession` / `NewTab`).
- **View** `subagents` (modal): a session's children -- the subagents it
  spawned and the runs its processes launched (`run`), active first with
  their state (`running`, `idle`, `waiting (permission)`), an ended one with
  its outcome (`✓` a result, `✗` a failure, `…` cut off) and retention
  badge. The focused session's, or the one `→` named in the session list.
  The server filters and pages the list: the active children by default,
  `ctrl+a` asks for the ended ones too, and arrowing past the last row loads
  the next page. Enter shows the run in the focused tab -- a run is a member
  of its launcher's unit: attached when live, its transcript when stored (a
  message sent there resumes it) -- or, outside the unit, opens its own
  (`HostActions::SelectMember`).

- **View** `unit.tree` (side view, `alt+s`): the focused tab's unit of work
  -- its session and the runs under it, or a run group's members -- as a
  tree in the side column. Each node's runs come from the store a page at a
  time (`ListSessions` `children_of`, a group's `group_id`; `… more` loads
  the next), the live ones first and ranked -- waiting on you (`!`), running
  (`●`), idle (`○`), finished but open -- then the stored ones newest first
  (`✓` done, `✗` failed, `…` cut off). What the TUI hears live -- the unit's
  streams and its status watch, `TabActivity::unit_members` -- is laid over
  each row and refetches what is shown when it moves, so a row's state
  follows the watch. A branch with something live under it is open, a
  finished one folded; the user's own folds win, remembered per unit with
  the filters and the cursor. A run a session's bash started (`minimal run`)
  is a dim `run` row. `◂` marks the run the chat shows.
  The cost column, at a row's right edge (`$0.12`; `<$0.01`; a `+` when
  part of it could not be priced, the figure a floor), is what the run
  spent, the runs it launched included -- the `{cost}` figure. It comes
  from the `cost-tracker` server plugin, one `totals_many` call
  (`PluginCall`) per page of rows (a page past 500 rows takes several, and
  shows its costs whole or not at all), fetched again whenever the live set
  refetches the rows. A row shows none when the cost-tracker has nothing
  for it, when nothing of it could be priced or it spent nothing, or
  without the cost-tracker.
  The header row is the filters, as controls: status checkboxes (`you`
  needs you, `run` running or idle, `fail`, `done`) and a preset drop-down
  (the server's presets). Unticking a box or choosing a preset lists the
  unit's matching runs flat (`root_session_id`, a group's `group_id`): a
  tree filtered node by node would hide a waiting run under a parent the
  filter left out. Navigation only -- the prompt stays the one text input:
  `↑`/`↓` move, `←`/`→` fold, Enter shows the run in the tab
  (`HostActions::SelectMember`), `/` opens the finder, a printable key or
  Escape hands the keyboard back to the prompt. Its own keys act on the
  cursor's run: `alt+w` pops it out into a tab of its own (`PopOut`),
  `ctrl+x` interrupts its turn (`StopMember`), `ctrl+alt+x` pressed twice
  ends it and the runs it owns (`TerminateMember`) -- a switch to another
  unit's tab in between drops the question; a `run` row is its own
  client's and is not stopped from here. The boxes and the preset: `ctrl+a`,
  `ctrl+r`, `ctrl+f`, `ctrl+d`, `ctrl+g` (all rebindable: `unit.tree.*`).
  It opens by itself, without taking the keyboard, the first time a tab's
  unit gains a second session -- when that tab is focused, or once it is
  (`Observer::OnUnitMembers`); a tab it was closed on stays closed. Open
  that way, `alt+s` gives it the keyboard; pressed again, it closes it.
- **View** `unit.find` (modal, `alt+/`, or `/` in the tree): the member
  finder -- the unit's runs flat, the same checkboxes and drop-down, and
  free text matched against a run's title, preset and id. The server pages
  and filters by state and preset; the text is matched here, a scan of at
  most a few pages per answer before `… more`. Enter shows the run and
  closes it; it opens with no text each time. Its model is its own, so a
  search never reshapes the tree.

The ids are roles: core opens `sessions` for `ctrl+o` and a bare `/sessions`
on a tab without a session, and the server's `/sessions` and `/subagents`
results name these views in their view hints. Lists, retention and deletes
go through `ClientApi` (`ListSessions`, `ListGroups`,
`RetentionClasses`, `SetSessionRetention`, `SetGroupRetention`,
`DeleteSession`, `DeleteGroup`); the tree's costs through `PluginCall`
(`cost-tracker` `totals_many`).

## Configuration

`client-plugins.d/session-view.json`:

- `auto_open_tree` (boolean, default `true`): open `unit.tree` by itself at a
  unit's second session. `false` leaves it to its key. A bad value is
  warned about and the default used (the pickers load either way).
