# consent-prompts

The permission and confirmation modals, and the batched approvals list: how
core asks the user.

## What it adds

Prompt renderers for core's three required prompt kinds
(`docs/EXTENSIBILITY.md` §4.2): `permission` (a tool call the permission
model resolved to Ask, with its grant offers), `permission_batch` (several
permissions waiting in one tab's unit at once, as one list) and
`confirmation` (the server's confirmations, e.g. `/clear`, and the TUI's own
quit confirmation). All draw their chrome with the widget kit.

Core sends the payload, keeps the prompt layer topmost and fails closed; this
plugin decides only the look. A confirmation's `safe_option` (the option that
backs out, named by whoever asks) is where focus starts and what Escape
answers; with none, Escape answers nothing and the first Enter on a modal
nothing has touched yet (an arrow, Tab, a click, an earlier Enter) only arms
it. A replacement must keep the kinds' wording
obligations: grant labels verbatim (they are blanket, for the whole binary,
and hold for the run: every session of the tab's unit), an incomplete
disclosure says what it does not cover, another member's question is marked
as such, and nothing is answered on the user's behalf.

## Another member's question

A tab answers for every run in its unit. A question from a run its chat is
not showing leads with a badge on the theme's `tool` color,
`⤷ from <preset> › "<its title>"`, and where the run sits (`in auth-refactor
› explore-api › grep-callers`) -- in the permission and confirmation modals
and on each item of the approvals list. The shown session's own question has
neither.

## Grants

The permission modal lists each offer as `[ ] allow <label> · this run`:
ticked, it rides the allow and covers the same ask in every session of the
run until the run ends (ARCHITECTURE.md "Consent scoping"), or until
`/permissions revoke <key>|all` drops it. Nothing ticked, allow is for this
call only.

## The approvals list

Several permissions waiting at once are one list, never a modal after a
modal. Each item shows its tool, its summary and, under the cursor, why it
asks, the lower-bound warning when the disclosure is incomplete and the
start of its preview.

| Key (action) | Default | Does |
|---|---|---|
| ↑ / ↓ (Tab / shift+Tab) | | moves the cursor; a click on an item moves it there |
| `approvals.allow` | `1` | allows the item under the cursor |
| `approvals.deny` | `2` | denies it |
| `approvals.allow_all` | `3` | allows every item still waiting |
| `approvals.deny_all` | `4` | denies every item still waiting |
| `approvals.grant` | `space` | ticks "allow what it offers · this run" for the item; an allow (its own or allow all) then sends it |
| `approvals.open` | `enter` | opens the item in its own permission prompt: deny with a message, deny and stop, its whole preview |
| Esc | | denies every item still waiting |

The keys are rebindable in `keybindings.json` and act only while the list is
up. Each answer goes out at once -- a worker waits on it -- and the item
stays in the list marked ✓, ✗ or ↗ (opened) until core closes the list.
The list has no text field: a message goes through the item's own prompt.
The typing guard (below) holds its keys as it holds the permission modal's
(whose `1` and `2` are allow and deny too).

A new request joining the list rebuilds it without undoing the user's work:
the cursor stays on its item, a list they armed stays armed, and the items
they ticked stay ticked. The new item arrives unticked. After another prompt
showed in between (an item they opened, one left alone, or another kind of
question), the items still listed keep their ticks, but the list starts at
the top under the typing guard: the keys typed since were meant for that
prompt.

Another member's items carry the same marking as its prompt, and where the
run sits (`in auth-refactor › explore-api`), since two children may share a
title.

To replace it, disable this plugin in `client-plugins.json` and enable one
that renders all three kinds. With any of them unrendered the TUI refuses to
start.

## The typing guard

All three prompts take every key the moment they show, so one that appears
mid-sentence would take the rest of it -- and a `1` in it would allow a
call nobody read. A prompt that appears within `typing_guard_ms` of the
user's last key, wherever it went (the host's `HostUi::LastKeyAt`: the
prompt editor's keys included), takes every key but Escape as typing -- its
digits and the sentence's Enter too -- until the keys stop for that long;
then it arms by itself, and the footer's `typing went here` (shown once a key
went to it) gives way to the usual hints. ↑/↓ (←/→ in the confirmation),
Tab or a left click anywhere in the modal arms it at once; a click on a row
does what that row does. A key that is none of the prompt's own (a letter, a
space on an answer row, a Backspace) is typing too, armed or not, and the
wait starts again. A prompt that appears while the user is idle takes its
first key: `1` allows. Escape is never typing: it denies (in the
confirmation it picks the safe option, and does nothing without one). Ctrl+C
is the turn's cancel, never the prompt's.

## Configuration

`client-plugins.d/consent-prompts.json`:

| Key | Default | Does |
|---|---|---|
| `typing_guard_ms` | `600` | the quiet window above, in milliseconds (`0` to `5000`); `0` turns the guard off: every key answers at once |

An unknown key or a value out of range is an error naming the file and the
field, and the plugin does not load -- and since its prompts are required,
the TUI does not start.
