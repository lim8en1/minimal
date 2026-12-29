# auto-naming

Names sessions and run groups via the LLM. The second layer of session naming:
the free default (first user text, truncated) is always there; this plugin
replaces it with a generated title once, asynchronously, after turn 1. A run
group keeps its public name (the slug people type, which only
`minimal group rename` changes); what this plugin gives a group is a
**display title**, made from its first member's first message.

Formerly `session-titler`. `minimal-server --migrate-config` (run by
`cmake --install` when there is something to move) renames
`plugins.d/session-titler.json` to `plugins.d/auto-naming.json` and the
`plugins.json` entry, keeping whether you enabled it.

## What it adds

- **SessionObserver**: after a session's first turn completes, generates a
  title from the first user message and renames the session. One title per
  new session; subagents (named by their task) and resumed sessions are
  skipped, and a name the user chose is never replaced.
- **Group titles**: when a member of a run group finishes its first turn and
  the group has never had a title, it titles the group from the group's
  **first member's** first message (the earliest-created top-level member).
  When that member is the session just titled, its title is reused: one model
  call, not two. A group is titled once: a title the user set with
  `minimal group title` (or cleared with `""`) is never replaced, and a failed
  try is not repeated for each later member. Lists (the session picker,
  `minimal group show`, `minimal sessions list`) show the title, or the name
  when there is none.
- The work runs on one plugin-owned worker thread, never on the shared
  observer dispatcher; at shutdown queued jobs are dropped and only an
  in-flight call is waited on. The database is authoritative; the plugin
  holds no state beyond one-shot guards.
- Titles are cleaned to a tab-label shape (trimmed, control bytes dropped,
  whitespace collapsed, wrapping quotes/markdown, a `Title:` label and a
  trailing period removed, capped at 60 code points). Empty model output keeps
  the default.

## Configuration

The plugin's own file, `plugins.d/<name>.json` (one per plugin, beside
`plugins.json`). A missing key takes its default; an unknown key or a bad
value is a startup error naming the field, like every bundled plugin's.

`plugins.d/auto-naming.json`:

```json
{
  "model": "openrouter/openai/gpt-5-mini",
  "max_tokens": 1024,
  "input_char_budget": 2000,
  "prompt": ""
}
```

| Key | Default | Meaning |
| --- | --- | --- |
| `model` | *(empty = the session's own model)* | `<provider>/<model>` override, for session and group titles alike. The default costs no second connection (a group's title then goes through its first member's model). Set a small model to spend less. |
| `max_tokens` | `64` | Max tokens for a title request. Enough for a non-reasoning model; a **reasoning model** (like the example's `gpt-5-mini`) spends hidden tokens first and needs far more, or the reply comes back empty. That case logs a warning naming this key. |
| `input_char_budget` | `2000` | The first user message is truncated to this before it is sent (a prompt can carry inlined @-mention file content; only enough to title by is needed). |
| `prompt` | *(empty = built-in instruction)* | Replaces the default titling instruction (the system prompt). The first message always arrives as the user turn inside `<message>` tags, so an override should say to title it, not answer it. |

## Enabled state

Ships **DISABLED** (built with `minimal_add_plugin(... DISABLED_BY_DEFAULT)`): its
entire job is to spend the user's tokens on its own initiative (~100 per
session, plus one per run group whose first member is not the session being
titled). Trusted code, but a cost the operator should opt into — enable it
with one `plugins.json` edit (`"enabled": true`).

## Config check

`/config` checks this plugin's settings after each save and on `c` (docs/PLUGINS.md, `minimal_plugin_check_config`). `model` must resolve through providers.json -- checked only while the server runs the plugin (it ships disabled: enable it first).
