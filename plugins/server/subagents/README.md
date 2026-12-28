# subagents

Subagents: the `spawn_subagent` tool, which runs a task in a child session
-- a fresh context on a preset of its own -- and hands the parent its
answer. Bundled and **enabled by default**; disabling it is the off switch:
no session is offered the tool and no child is started, and nothing of it
remains.

Core starts the child (`core.child_sessions`,
`minimal/agent/child_session_service.hpp`): its own preset resolved for the
parent's project, the parent's run mode, ownership while the task runs. A
child's **role** -- its tools and rules -- is its own preset's, never its
parent's: a read-only orchestrator may start executors that write. It
inherits the **stance**: the operator's config (every preset resolves with
it) and the run mode the user picked, allow-only and bypass included. It
starts with none of its parent's session grants. This plugin decides
everything else -- whether a spawn may start (the allow-list, the spawn
permission per target) and how many, the model, the prompt, and what the
parent reads.

## What it provides

- **Tool `spawn_subagent`** `{task, agent_preset?, input?, blocking?,
  max_turns?, model?}`:
  - `task` is the child's whole brief; `agent_preset` its preset (omitted:
    the caller's own); `max_turns` lowers the preset's `steps` bound, never
    raises it; `model` (`<provider>/<model>`) picks the child's model.
  - `blocking: true` (default): the call waits and the child's answer is its
    result. A cancel of the parent's turn ends the child.
  - `blocking: false`: the call returns at once with the child's id; the
    answer arrives later as a `<task-result>` message at a turn boundary
    (or inside the turn through `wait_task`, when the parent's preset has
    that tool). The child is one of the parent's background tasks meanwhile
    (`STARTED`, then `completed`, `failed` or `killed`; label
    `<preset>: <task's first line>`; kind `session`, not `process`, so
    stopping the parent's background work does not reach it), and `/tasks`
    and its panel list it.
  - The answer: the child's final text; a node child's `submit_result`
    value, as JSON; a node child's `report_failure` is an error with its
    reason. A child that failed says why and whether trying again may help;
    one cut off by its round bound is delivered, labelled as possibly
    incomplete.
- **A per-preset definition**: the tool's description names the caller's own
  preset as the default, lists the presets it may spawn (a node preset with
  its input and output schemas, while they fit a listing budget; past it the
  preset is named, and a call without `input` returns its schema in the
  refusal), and its `agent_preset` carries a JSON-schema `enum` of exactly
  those names.
- **Command `/subagent-model [provider/model|inherit]`**: the model this
  session's children run on when a spawn names none. Bare, it opens the
  client's `subagent-models` picker; `inherit` clears it. Kept in the
  plugin's storage under the session id, so it survives a restart and a
  resume -- not a fork, which is a new session.
- **Hook points** (observe-only), for `hooks.json`:
  - `subagents.started` -- payload `parent_session_id`, `child_session_id`,
    `blocking`, `agent_preset`, `task`; not filterable (the task is the
    parent model's own text).
  - `subagents.completed` -- payload `child_session_id`, `stop_reason`,
    `hit_max_turns`, `is_error` (the parent's reading: a node's submitted
    result is not an error); filterable on `stop_reason`. Fires on every way
    a child ends, cancellation and teardown included.

## Which presets a preset may spawn

A preset's `tool_config.subagents.allowed` (agent preset KEYS, the
`agents/<name>.md` file stems):

```yaml
tool_config:
  subagents:
    allowed: [explore, general]
```

Absent, or `["*"]`: every preset may be named -- but with no list each
start asks you first (see Permissions); `["*"]` says every preset may start
without asking. A list: exactly those. An empty list: no spawns at all, and
the tool is not offered. The caller's own preset is the
default, and is checked like any other: a preset that does not list itself
must name one. A preset that is not allowed is refused before any child
exists. An entry naming no preset warns when the preset resolves; a
malformed slice fails it.

A preset gets the tool by listing it (`tools: [spawn_subagent]`) or the
plugin (`plugins: [subagents]`).

## The child

- **Model**, by precedence: the call's `model`; the session's
  `/subagent-model` choice; the child preset's own `model:` (a preset's
  `model:` applies only when it runs as a child); `default_model` below,
  when it resolves; the parent's model.
- **Prompt**: `prompts/subagent.md` from the config dir, read at plugin
  load, prepended to the child preset's body. Absent: no prefix.
- **Seed**: the task, plus a line stating its round budget when it has one
  (a child that cannot see its limit cannot pace itself).
- **A node preset** (one whose `tool_config.node` declares an
  `input_schema`, read through the node plugin's exported contract,
  `node.contracts`): `input` is required, and checked against the schema
  before anything starts; a violation is refused at once with the
  violations and the schema, so the model can fix the call. The child's
  seed is the `input` JSON alone, as a `minimal -p` run of the node gets it
  -- the task only labels the run. `input` given to a preset without an
  input schema is refused. Without the node plugin, no preset is a node.
- **Channels**: when the child starts, it and its parent are subscribed to
  the internal `sessions` signal source (`core.signals`), so either can
  message the other (`message_session`, signals-message). Core gives a
  child no default subscription of its own.
- **Depth**: a child at the deepest level allowed (`max_depth`) is never
  offered `spawn_subagent`, and a call that reaches for it anyway is
  refused. Each level runs its own preset's rules and passes its own spawn
  permission; the cost multiplies, and `max_per_run` bounds it.

## Configuration

`plugins.d/subagents.json`, every field optional and live (the next spawn
reads it):

| Key | Default | |
|---|---|---|
| `max_concurrent` | `4` | children one session may have running at once (≥ 1). Past it a spawn is refused -- an error the model adapts to, never a queue. Past 8 the config check warns |
| `max_depth` | `1` | how deep children nest; `1` = a subagent spawns nothing |
| `max_per_run` | `8` | children running at once under one top-level session, nested ones included; enforced once `max_depth` > 1, where `max_concurrent` multiplies per level |
| `default_model` | `""` | `<provider>/<model>` for a child whose spawn names no model, whose parent session chose none with `/subagent-model`, and whose preset declares none; empty = the parent's model. The config check says whether it resolves; at spawn an unresolvable one is skipped, logged |

The counts are the plugin's own, in memory: a child counts from the moment
its spawn is admitted until its task's turn ends. A person may go on working
in a finished child's tab; that work takes no slot, and what the child spawns
then still nests under it. Concurrent spawns of one round
are admitted one at a time, so the limit holds exactly; which sibling wins
is not defined.

These were settings.json's `max_concurrent_subagents` and
`default_subagent_model`, a preset's `allowed_subagents:` and hooks.json's
`core.subagent_started` / `core.subagent_completed`;
`minimal-server --migrate-config` moves each, and a `max_concurrent_subagents`
of `0` (spawning off) becomes this plugin disabled in `plugins.json`.

## Permissions

| Key | Default | |
|---|---|---|
| `spawn_subagent` | per target preset: `allow` for a target a trusted (operator's or bundled) preset's explicit allow-list names; `ask` from a trusted preset with no list, and from a project-local preset for a target its list allows; `deny` for a target an explicit allow-list excludes | a child's authority comes from trusted definitions -- the spawning preset's allow-list, this rule, the child preset's own rules -- never from what its parent may do |

The plugin's own permission model, per **target preset** (the call's
`agent_preset`, else the caller's own preset):

```json
{"permissions": {"default": "allow", "targets": {"general": "ask", "build": "deny"}}}
```

or a mode alone, the default. An operator rule goes in
`plugins.d/subagents.json` `"permissions"`, a preset's on its entry
(`plugins: [{subagents: {targets: {general: ask}}}]`; a `tools:` entry
cannot carry it). For the same target (or default), the operator's layer
replaces the plugin's default, and a trusted preset's replaces the
operator's; a project-local preset's only narrows.

- Unset, a spawn from a **trusted** preset (the operator's or a bundled one)
  of a target its explicit `tool_config.subagents.allowed` names (`["*"]`
  included) is **allowed**: the list is the operator's own word on what it
  may start.
- A trusted preset with **no list** vouches for nothing: each start
  **asks**, naming the target.
- From a **project-local** preset it **asks**: a repository's file may name
  children, never grant them; its slice only narrows.
- A target an explicit allow-list excludes is **denied**, whatever a rule
  says: the tool would refuse it, so nobody is asked first.
- A **project-local target** preset runs under its own rules, which only
  narrow the operator's, as anywhere.

When a spawn asks, the prompt names the target and shows the task's first
line (or a node child's input); it offers no grant -- each start is one
decision. `/permissions` lists the rules per target; the model's
permissions brief names a target a rule denies.

## Known gap

A model with a shell can start `minimal -p` itself. That run is a launched
run, not a child: it inherits no stance and passes no spawn permission. Not
this plugin's to close.
