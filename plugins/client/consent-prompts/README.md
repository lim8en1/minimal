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
answers; with none, Escape answers nothing and the first Enter only arms the
modal. A replacement must keep the kinds' wording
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
As in the permission modal (whose `1` and `2` are allow and deny too), a
key typed while the user is typing never answers: a character before the
list is armed, or one that is none of its keys, is typing, and the list
waits for an arrow or Tab before it takes its keys. So prose that starts
with an action key answers nothing. When the user is not typing, only an
arrow, Tab or Enter arms the list (Enter itself answering nothing); Escape
always answers.

A new request joining the list rebuilds it without undoing the user's work:
the cursor stays on its item, a list they armed stays armed, and the items
they ticked stay ticked. The new item arrives unticked. After another prompt
showed in between (an item they opened, one left alone, or another kind of
question), the items still listed keep their ticks, but the list starts
unarmed at the top: the keys typed since were meant for that prompt.

Another member's items carry the same marking as its prompt, and where the
run sits (`in auth-refactor › explore-api`), since two children may share a
title.

To replace it, disable this plugin in `client-plugins.json` and enable one
that renders all three kinds. With any of them unrendered the TUI refuses to
start.

## Configuration

None.
