# scheduler

The model schedules a prompt to come back to its own session later: once,
after a delay or at a time, or on a cron schedule. A pending schedule keeps
the server up until it fires, with or without a client attached.

## What it adds

- **Tools**, one way of saying "when" each, every field required:
  - `schedule_prompt_after {"delay_minutes": N, "prompt": "..."}` — once, N
    whole minutes from now (1 to a year).
  - `schedule_prompt_at {"time": "YYYY-MM-DD HH:MM", "prompt": "..."}` —
    once, at a local date and time (a `T` between date and time is taken
    too), in the future and at most a year away.
  - `schedule_recurring_prompt {"cron": "...", "prompt": "..."}` — on a
    5-field cron schedule in local time, until cancelled.
  - `list_schedules {}` — this session's schedules: id, next run, the
    prompt's first line, and the local time now.
  - `cancel_schedule {"schedule_id": "sch-3"}` — cancels one of this
    session's schedules.

  Each scheduling tool answers with the schedule's id (`sch-<n>`, never
  reused) and its next run. A schedule belongs to the session that set it:
  only that session's model lists or cancels it, and it fires there.
- **Commands**, for the person: `/schedules` lists every schedule on the
  server, whichever session set it (the current session's marked), with the
  local time now; `/unschedule <id>` cancels any of them, and tells the
  session that set it (below). Both run beside a turn and in a tab with no
  session.

## When it fires

A due schedule's prompt arrives in its session as a signal on this plugin's
`scheduler` channel:

```
<signal source="scheduler" signal="prompt" schedule="sch-3">
check whether the nightly build passed
</signal>
```

A late one (below) also names when it was due, `due="2027-01-15 09:30"`,
beside the note its prompt opens with. In the chat it reads as a notice, not
as your message: `↯ scheduler · prompt  schedule sch-3`, the prompt under it
(late: `↯ scheduler · prompt  due 2027-01-15 09:30 · schedule sch-3`).

It takes the path every signal takes: an idle session wakes for a turn of
its own; a busy one reads it between its model rounds; a paused one writes
it into the transcript at once and answers it when it is resumed -- kept
through a server exit or a reopen, which is paused too.
The turn runs under the session's own permission mode,
and a permission prompt nobody answers waits as it would for any unattended
turn (`sessions.unattended_prompt_timeout_seconds`).

- **A session the reaper closed** is reopened from the store first, the way
  `minimal run --resume` reopens one: its preset, model and group come back,
  and its run mode is its preset's own (a run mode is a client's choice and
  is not stored). Nobody is attached, so once its work is done it is
  collected again after `sessions.initial_attach_guard_seconds`.
- **A deleted session's** schedules are dropped, with a log line, when it is
  deleted (or at its next fire, if the deletion was missed).
- **A fire the server cannot take yet** (it is still starting, the
  session's queue is full, or reopening it failed -- its preset no longer
  resolves, say) is retried every 2 seconds for about two minutes, then that
  run is skipped with a log line. One the signal path refuses outright is
  skipped at once. A
  one-time schedule is done either way; a recurring one goes on.

## When the person cancels one

`/unschedule` tells the session that set the schedule, on the same channel,
or its model would go on believing the schedule pending:

```
<signal source="scheduler" signal="cancelled" schedule="sch-3">
The user cancelled scheduled prompt sch-3 ("check whether the nightly build passed"): it will not run again.
</signal>
```

The chat shows it as `↯ scheduler · cancelled  schedule sch-3`, the notice
under it. The model's own `cancel_schedule` sends nothing: it knows. A schedule being
fired as you cancel it is told once that fire is over: its prompt may still
arrive, and the notice comes after it. The notice takes
the signal path too, so it wakes an idle session for a short turn of its own
(the path has no delivery that waits for the session's next turn); a busy
one reads it between its model rounds; a paused one writes it down and reads
it when it is resumed. Only
a live session is told: one the reaper closed is not reopened for a notice
(`list_schedules` says what is left when it next runs), and a deleted one has
nothing to tell.

## Keeping the server up

While any schedule is pending the server does not exit when idle: the
scheduler holds one pending task (`scheduler: pending schedules`) for as long
as a schedule exists -- the same hold a starting server's wait for its first
client is. A schedule an hour or a week away keeps the server waiting that
long. When the last one fires, the session it woke holds the server while
it works (a paused one only until the prompt is in its transcript). (When the last schedule goes any other way -- cancelled, or
dropped with its session -- the hold goes with it.) After that the server
exits by the normal idle rules
(`server.idle_grace_ms`). `minimal run` can schedule and exit: the server it
leaves behind fires the prompt with no client attached.

## Catch-up after a restart

Schedules are kept in plugin storage and survive a restart. If the server was
not running (or the machine was asleep) when a schedule came due, it fires
once when the server is back, best effort:

- the prompt opens with a note saying it is late and when it was due, and
  its frame carries `due` (when it is 2 minutes late or more: a fire a
  moment late is just on time, and its due minute is now);
- a recurring schedule's runs missed after that one are not replayed: the note
  counts them, and the schedule goes on from now (its next run after the
  moment it fired late). Past 1000 missed runs the note says "more than
  1000".

Nothing starts a server for a schedule: the catch-up happens when something
next starts it (a client, `minimal run`).

## Cron expressions

Five fields, local time: `minute hour day-of-month month day-of-week`. Each
is a comma list of `*`, `N` or `N-M`, each with an optional `/STEP` (`N/STEP`
runs from N to the field's end). Months and weekdays take names (`jan`,
`mon`, any case); weekday `7` is Sunday like `0`. When both day fields are
restricted (neither starts with `*`) a day matching either runs. The macros
`@yearly` (`@annually`), `@monthly`, `@weekly`, `@daily` (`@midnight`) and
`@hourly` stand for what they say. An expression that never fires (`0 0 30 2
*`) is refused. On a daylight-saving night a time the clock skips still runs
once, moved by the jump (02:30 on the night 02:00 becomes 03:00 runs at
03:30), and a time it repeats runs once.

## Bounds

[policy.hpp](policy.hpp): at most 20 schedules per session and 200 on the
server, a prompt of at most 16 KiB, and a one-time schedule at most a year
ahead. Past a bound the tool refuses and says which.

## Permissions

| Key | Default |
|---|---|
| `default` | -- (each tool's own) |
| `schedule_prompt_after` | `allow` |
| `schedule_prompt_at` | `allow` |
| `schedule_recurring_prompt` | `allow` |
| `list_schedules` | `allow` |
| `cancel_schedule` | `allow` |

Scheduling grants nothing: the prompt comes back to the same session, under
its own preset, and every tool call of the turn it starts is gated then as it
would be now. What it adds is a turn later -- as a non-blocking
`spawn_subagent` adds one beside, which is allowed from a preset that lists
its target. Here the preset listing this plugin is that word, and the bounds
cap how much one session can set up. Listing and cancelling a session's own
schedules change nothing else. An operator who wants each schedule confirmed
sets the scheduling tools to `ask` (`plugins: {scheduler: {permissions:
{schedule_recurring_prompt: ask}}}`). Defaults:
[permission.hpp](permission.hpp), which `plugins.d/scheduler.json`
`"permissions"` can redefine; the slice shape:
[docs/CONFIGURATION.md](../../../docs/CONFIGURATION.md#permissions).

A preset gets the tools by listing `"scheduler"` in its `plugins`. Of the
bundled presets, helper and build do: the interactive presets that do work.
plan, review and review-lead only investigate, and the child presets
(explore, general, research, review-node) run one task for a parent, not a
timetable of their own. A preset seeded into your config dir before that keeps its own list
until you add it.

## Configuration

None. Ships ENABLED -- it does nothing until a model schedules something.
Disabling the plugin is the off switch: nothing fires and no schedule holds
the server; stored schedules wait for it to be enabled again, and fire late
then.
