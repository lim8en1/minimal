# subagents

Subagents: the `spawn_subagent` tool, which runs a task in a child session
-- a fresh context on a preset of its own -- and hands the parent its
answer. Bundled and **enabled by default**; disabling it is the off switch:
no session is offered the tool and no child is started, and nothing of it
remains.

Core starts the child (`core.child_sessions`,
`minimal/agent/child_session_service.hpp`): a launched run of the parent, in
its unit (root and depth stored with it), its own preset resolved for the
parent's project, the parent's run mode, ownership while the task runs. Once
its task is done the child is a session like any other -- resumable,
forkable, listed under its parent -- and a later call can give it another
task (`session_id`). A
child's **role** -- its tools and rules -- is its own preset's, never its
parent's: a read-only orchestrator may start executors that write. It
inherits the **stance**: your config (every preset resolves with
it) and the run mode the user picked, allow-only and bypass included. A
grant a person gave "for this run" in any session of the unit covers it
too (it only answers an ask the child's own rules raise). This plugin decides
everything else -- whether a spawn may start (the allow-list, the spawn
permission per target) and how many, the model, the prompt, and what the
parent reads.

## What it provides

- **Tool `spawn_subagent`** `{agent_preset, task, session_id?, blocking?,
  max_turns?, model?}` -- one operation: run `task` on `agent_preset`:
  - `agent_preset` (required) is the preset that runs the task; `task` is
    the child's whole brief -- or, for a node preset, its input: a JSON
    object matching the preset's input schema (a form of `task` in the
    schema), also accepted as text holding one (surrounding blanks, a code
    fence and comments are tolerated); `max_turns` lowers the preset's
    `steps` bound, never raises it; `model` (`<provider>/<model>`) picks
    the task's model (omitted: the default model for subagents, below).
  - `session_id` continues that child instead of starting one, live or
    stored -- only the caller's own child, or one below a child of its
    (never an unrelated session's; a person continues any child from its
    tab). The child keeps its context; `agent_preset` and `model` mean what
    they mean for a new child, so a different preset SWITCHES the child to
    it (and is gated by the spawn permission for that target, as a spawn
    is) -- explore, then build to fix, in one context. A stored child is
    reopened at its stored place (launcher, root, depth); a child whose task
    is still running is refused; a continued child takes a place under
    `max_concurrent` like a new one. A refusal says why: no such session,
    not a subagent, not one of the caller's, still running, or its
    conversation pruned.
  - `blocking: true` (default): the call waits and the child's answer is its
    result. A cancel of the parent's turn ends the child.
  - A blocking call's answer, a non-blocking call's acknowledgement, and
    the child's answer inside that call's later `<task-result>` each end
    with their own line, after a blank one, that says how to continue the
    child: `[to continue this child: spawn_subagent with session_id
    "<id>" and agent_preset "<preset>"]` (the tool named as the caller's
    model calls it, an alias included; the preset the child ran under, so a
    copied call does not switch it), so a node child's JSON answer stays
    alone above it.
  - `blocking: false`: the call returns at once with the child's id; the
    answer arrives later as a `<task-result>` message at a turn boundary
    (or inside the turn through `wait_task`, when the parent's preset has
    that tool). Refused in a session with no injection channel, where the
    answer could never arrive. The task is one of the parent's background tasks meanwhile
    (`STARTED`, then `completed`, `failed` or `killed`; label
    `<preset>: <task's first line>`, the preset alone for a JSON task; a
    parent whose bounded turn reaches its last round waits for it first; a
    continue's task id is `<child>@<tool_use_id>`, since a
    task that ended stays ended), and `/tasks` and its panel list it.
  - The answer: the child's final text; a node child's `submit_result`
    value, as JSON; a node child's `report_failure` is an error with its
    reason. A child that failed says why and whether trying again may help;
    one cut off by its round bound is delivered, labelled as possibly
    incomplete.
- **A per-preset definition**: the tool's description lists the presets the
  caller may spawn (a node preset noted as taking and answering JSON), its
  `agent_preset` carries a JSON-schema `enum` of exactly those names, and
  its `task` has one form per spawnable node preset -- the preset's input
  schema, titled with its name, in an `anyOf` beside the plain-text brief
  (on the property, never at the schema's root), while the forms fit a
  budget. A preset past the budget, or whose schema is not an object schema
  or uses `$ref`, has no form: it is noted as taking its JSON as text, and a
  call that does not match is refused with the schema. What the model reads names no
  config file, key or plugin.
- **Command `/subagent-model [provider/model|inherit]`**: the model this
  session's children run on when a spawn names none. Bare, it opens the
  client's `subagent-models` picker; `inherit` clears it. Kept in the
  plugin's storage under the session id, so it survives a restart and a
  resume -- not a fork, which is a new session.
- **Hook points** (observe-only), for `hooks.json`:
  - `subagents.started` -- payload `parent_session_id` (the session whose
    call started the task: its owner while it runs), `child_session_id`,
    `continued`, `blocking`,
    `agent_preset`, `task` (a JSON task as its text); not filterable (the
    task is the parent model's own text).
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
the tool is not offered. There is no default: a call names the preset
that runs its task, the caller's own included, and each is checked the same
way. A preset that is not allowed is refused before any child exists. An entry naming no preset warns when the preset resolves; a
malformed slice fails it.

A preset gets the tool by listing it (`tools: [spawn_subagent]`) or the
plugin (`plugins: [subagents]`).

## The child

- **Model**, by precedence -- for a new child and a continue alike: the
  call's `model`; the session's `/subagent-model` choice; the child preset's
  own `model:` (a preset's `model:` applies only when it runs as a child);
  `default_model` below, when it resolves; the parent's model.
- **Prompt**: `prompts/subagent.md` from the config dir, prepended to the
  child preset's body. The plugin only names it; core reads the file when
  the child starts, reopens or `/reload`s, so an edit reaches every new
  child without a restart, and `/agent` in the child's tab keeps the
  prefix. Absent: no prefix; unreadable: the spawn is refused.
- **Seed**: the task, plus a line stating its round budget when it has one
  (a child that cannot see its limit cannot pace itself).
- **A node preset** (one whose `tool_config.node` declares an
  `input_schema`, read through the node plugin's exported contract,
  `node.contracts`): its `task` is a JSON object, checked against the schema
  before anything starts; prose, or an object breaking it, is refused at
  once with the violations and the schema, so the model can fix the call.
  The child's seed is that JSON alone, as a `minimal run` of the node
  gets it. A JSON task given to a preset without an input schema is
  refused. Without the node plugin, no preset is a node.
- **Channels**: when the child starts, it and its parent are subscribed to
  the internal `sessions` signal source (`core.signals`), so either can
  message the other (`message_session`, signals-message). Core gives a
  child no default subscription of its own.
- **Depth**: a child at the deepest level allowed (`max_depth`) is never
  offered `spawn_subagent`, and a call that reaches for it anyway is
  refused. Each level runs its own preset's rules and passes its own spawn
  permission; the cost multiplies, and `max_per_run` bounds it. The depth
  is core's record, stored with the child (`root_session_id`, `depth`), so
  it holds when the child is continued or resumed: a continue reopening it
  withholds the tool again, and a spawn from it is refused past the limit
  whatever it is offered. A person resuming a child from the picker is the
  authority there (no tool is withheld, and the settings' advisor applies as
  in any session they open); the depth limit on its spawns still holds.
- **Its end**: once its task is done, the child is an ordinary session. Its
  retention class is its root's at the time it started (source `inherited`),
  then its own. Terminating the parent while a child's task runs
  terminates the child too (and what it owns); a finished child stays.
- **A deleted session**: when a session is deleted or purged by retention,
  its `/subagent-model` choice goes with it (`OnSessionDeleted`).

## Configuration

`plugins.d/subagents.json`, every field optional and live (the next spawn
reads it):

| Key | Default | |
|---|---|---|
| `max_concurrent` | `4` | children one session may have running at once (≥ 1). Past it a spawn is refused -- an error the model adapts to, never a queue. Past 8 the config check warns |
| `max_depth` | `1` | how deep children nest; `1` = a subagent spawns nothing |
| `max_per_run` | `8` | children running at once under one top-level session, nested ones included; enforced once `max_depth` > 1, where `max_concurrent` multiplies per level |
| `default_model` | `""` | `<provider>/<model>` for a child whose spawn names no model, whose parent session chose none with `/subagent-model`, and whose preset declares none; empty = the parent's model. The config check says whether it resolves; at spawn an unresolvable one is skipped, logged |

The counts are the plugin's own, in memory: a task counts from the moment
its spawn (or continue) is admitted until its turn ends. A person may go on
working in a finished child's tab; that work takes no slot, and what the
child spawns then still nests under it (its place is stored). Concurrent
spawns of one round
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
| `spawn_subagent` | per target preset: `allow` for a target a trusted (your own or a bundled) preset's explicit allow-list names; `ask` from a trusted preset with no list, and from a project-local preset for a target its list allows; `deny` for a target an explicit allow-list excludes | a child's authority comes from trusted definitions -- the spawning preset's allow-list, this rule, the child preset's own rules -- never from what its parent may do |

The plugin's own permission model, per **target preset** (the call's
`agent_preset` -- for a continue, the preset it switches the child to):

```json
{"permissions": {"default": "allow", "targets": {"general": "ask", "build": "deny"}}}
```

or a mode alone, the default. A preset's rule goes on its entry (`plugins:
[{subagents: {targets: {general: ask}}}]`; a `tools:` entry cannot carry
it) and, for the same target (or default), replaces the default;
`plugins.d/subagents.json` `"permissions"` can redefine the default itself
(rarely needed). A project-local preset can only narrow what the defaults
give.

- Unset, a spawn from a **trusted** preset (your own or a bundled one)
  of a target its explicit `tool_config.subagents.allowed` names (`["*"]`
  included) is **allowed**: the list is your own word on what it
  may start.
- A trusted preset with **no list** vouches for nothing: each start
  **asks**, naming the target.
- From a **project-local** preset it **asks**: a repository's file may name
  children, never grant them; its slice only narrows.
- A target an explicit allow-list excludes is **denied**, whatever a rule
  says: the tool would refuse it, so nobody is asked first.
- A **project-local target** preset runs under its own rules, which only
  narrow the defaults, as anywhere.

When a spawn asks, the prompt names the target and shows the task's first
line (or a node child's JSON task); a continue says so and names the child.
It offers no grant -- each start is one decision. `/permissions` lists the rules per target; the model's
permissions brief names a target a rule denies.

## Known gap

A model with a shell can start `minimal run` itself. That run is a launched
run, not a child: it inherits no stance and passes no spawn permission. Not
this plugin's to close.
