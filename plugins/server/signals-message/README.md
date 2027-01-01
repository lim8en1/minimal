# signals-message

Cross-session talk over the core signals service: an agent can find the other
sessions on its server and message them -- its parent, the children it
launched, or any other live session.

## What it adds

- **Tool `message_session(target_session, content)`**: sends a message to a
  live session, by id or `"parent"` (the session that launched the caller:
  its model, for a subagent, or its process, for a `minimal run`). It
  arrives wrapped as `<signal source="sessions" from="<id>">` (each `<` and
  `&` in the body escaped as `&lt;` and `&amp;`), between the recipient's model rounds, or wakes it if
  idle and not paused; the recipient replies the same way, to the `from` id, if
  it chooses to. The result says whether it was delivered and, if not, why.
  The recipient's chat shows it as a notice, not as the person's message:
  `↯ sessions  from <sender>`, the sender named as its tab names it (else
  the start of its id), the message under it.
  A subagent whose task has finished is an ordinary session: it wakes for a
  message like any other.
- **Tool `search_sessions(pattern?, project = true, active = true)`**: lists
  sessions, newest activity first, one line each: id, relation to the caller
  (`self`, `parent`, `child`, `sibling`, `other` -- by the launch link: the
  caller's launcher, what it launched, runs of one launcher), live or stored,
  preset, name.
  `pattern` is a case-insensitive regex over name and id; `project: false`
  lists every project and adds each session's project root to its line;
  `active: false` adds stored sessions (which cannot receive). At most 50
  lines; narrow with a pattern past that. With `active: false` only the 500
  most recently active sessions are scanned before the pattern applies, and
  the result says so when older ones were left out (no pattern reaches them).
  Stored runs another session started, and a run group's members, are
  folded under the session that started them (or the group) when that one
  is in the same project; otherwise they are listed themselves.

Gated twice: the sender by `message_session`'s permission (default allow), the
receiver by its `sessions` subscription -- which this plugin registers for every
top-level and resumed session when it loads. A subagent gets no default
subscription from core: the `subagents` plugin subscribes it and its parent
to `sessions` when it starts the child, so the two can talk. `search_sessions` is
read-only.

A preset gets both tools by listing `"signals-message"` in its `plugins`; of
the bundled presets, helper, build, plan and review do (explore, general,
research, review-node and review-lead do not). A preset
seeded into your config dir before that keeps its own list until you add it.

## Permissions

| Key | Default |
|---|---|
| `default` | -- (each tool's own) |
| `message_session` | `allow` |
| `search_sessions` | `allow` |

A message changes nothing but the recipient's conversation, arrives framed
with its sender, and the recipient decides what to do with it, so sending one
does not ask: a confirmation on every message is one nobody reads. Listing
who is there to message changes nothing. No patterns; an operator who wants
sends gated sets `message_session: ask`. Set per preset (`plugins: {signals-message: {permissions: ask}}`, or for one tool
`signals-message: {permissions: {message_session: deny}}`). Defaults:
[permission.hpp](permission.hpp), which `plugins.d/signals-message.json` `"permissions"` can redefine (rarely needed); the slice shape: [docs/CONFIGURATION.md](../../../docs/CONFIGURATION.md#permissions).

## Configuration

None. Ships ENABLED -- it spends no tokens unprompted. Disabling the plugin
turns cross-session messages off: nothing can send, and no top-level session
subscribes to `sessions` (the subagents plugin still links a parent and its
children, which then hear only what another producer sends).
