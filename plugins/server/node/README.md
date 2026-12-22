# node

Runs an agent preset as a pipeline step with JSON contracts. JSON goes in,
the agent works, and one JSON value comes out. Each end is checked against a
JSON Schema (draft-7) that the preset declares.

```sh
echo '{"text":"Total 12.50 EUR"}' \
  | minimal --agent node-extract -p - --output-format result
# {"currency":"EUR","total":12.5}
```

## What it adds

- **`submit_result` tool**:
  - A preset definition builder swaps in the preset's `output_schema` as the
    tool's input schema. The schema is sent `strict` when it is closed and
    fully required at every level, so providers enforce it while decoding.
  - Every call is validated against the same schema. Violations come back to
    the model as an error result listing each JSON-pointer path, and it
    retries.
  - A valid call finishes the turn: its arguments become the turn's
    structured result (`TurnCompletedEvent.result_json`).
- **`report_failure` tool**: offered wherever `submit_result` is. `{reason}`
  ends the turn as FAILED: `TurnCompletedEvent.result_failure` carries the
  reason, and `minimal -p` exits 7 with it on stderr (jsonl: `failure` on the
  `turn_completed` line). A task the input does not support is a failure,
  reported as one -- never a value invented or shaped to pass the schema.
  `submit_result`'s description points at it only when the preset grants it
  (for a subagent: when its parent's tools grant it too, since the child's
  tools are intersected with the parent's).
- **Input gate** (`minimal_plugin_register_turn_gates`): for a preset with an
  `input_schema`, the turn's prompt must parse as JSON and satisfy that schema.
  Otherwise the turn is rejected before anything runs or is persisted
  (`STOP_REASON_REJECTED`; `minimal -p` exits 65).

Both schemas compile, and are checked against the draft-7 meta-schema, when
the preset is resolved. A broken contract fails the preset when it is
selected, not on the first turn. Schemas must be self-contained: a `$ref`
outside the schema is refused.

## Configuration

Per preset, in the agent's frontmatter. There is no `plugins.d` file.

```yaml
tool_choice: final             # core: the turn ends only through a tool call
tools: [submit_result, report_failure] # plus whatever the node may use first
context_contributors: {enable: [permissions-brief]} # core: no AGENTS.md, memory, ...
tool_config:
  node:
    input_schema:  {...}       # optional: the prompt's contract
    output_schema: {...}       # optional: the result's contract (enables submit_result)
    description: "..."         # optional: appended to submit_result's description
```

A preset without `tool_config.node` is not a node, and the plugin does nothing
for it. See `examples/agents/node-extract.md`.

- `context_contributors: {enable: [permissions-brief]}` is core's preset key
  too. Without it the node's prompt also carries every plugin's context
  section: the `AGENTS.md` of a trusted directory it runs in, saved memory
  entries. Those can change its behaviour from one directory or one day to
  the next. `permissions-brief` stays: it describes the operator's own
  permission rules, which a headless run is held to.
- `tool_choice` is core's preset key, not this plugin's. Without it the
  model may end the turn in prose. `--output-format result` then exits 6 ("no
  structured result").
- With `tool_choice: final`, the model works freely, and the turn ends only
  through a valid `submit_result`, a `report_failure`, or the turn ceiling.
  The last round the preset's `steps` allow asks for the call that submits
  what the node has: a result submitted then is flagged
  (`TurnCompletedEvent.hit_max_turns`), `minimal -p --output-format result`
  prints it and exits 2, and a parent sees it labelled as possibly partial. A
  reply that ends the turn in prose costs one more request: a reminder, with a
  tool call demanded. A backend that ignores the demand ends the turn there.
- `tool_choice: required` demands a call on every request instead. Anthropic
  refuses a forced call together with extended thinking, so the Anthropic
  provider sends a forcing request without `thinking`: under `required` that
  is every request, under `final` only the reminder.

A node that starts background work (`bash` with `detach: true`, an async
`python_exec`, a non-blocking subagent) cannot end its turn to wait for the
result: the result arrives at the next turn boundary, and the node's turn
ends only through `submit_result`. Grant the `tasks` plugin's `wait_tasks`
too, and have the prompt say to call it before `submit_result`: it waits
inside the turn and returns the results inline.

```yaml
tools: [bash, wait_tasks, submit_result, report_failure]
```

Keep `output_schema` the shape of a SUCCESSFUL result. Don't add a status
field to carry failure: the contract would then pass a "failed" value as a
result. Grant `report_failure` instead; `submit_result` tells the model never
to invent a value and, when granted, to report failure through it. Without
it, the description tells the model to submit the part of the result the
input supports, which a schema with required fields may then reject.

The input gate applies to top-level turns, i.e. headless runs and TUI turns,
except a turn that continues the node's own task: the session has a history
and its last turn ran under the same preset. `minimal --resume <id> -p
"continue"` after an exit 2 is such a turn; its input was checked when the
task started. A turn under another preset (`--resume <id> --agent <node>`
on someone else's session, an `/agent` switch) is gated.
A node spawned as a subagent gets its task from its parent model, unchecked.
Its `submit_result` contract still holds.

## Permissions

`submit_result` and `report_failure` default to `allow`: ending the turn
with a result, or a failure, changes nothing outside it. Neither takes
patterns, so each tool's rule is a mode only:

| Key | Default |
|---|---|
| `default` | -- (each tool's own) |
| `submit_result` | `allow` |
| `report_failure` | `allow` |

Set by the operator in `plugins.d/node.json` `"permissions"`, or per preset
(`plugins: - node: {...}`, or `tools: - submit_result: ask`). Defaults:
[permission.hpp](permission.hpp); layering and the slice shape:
[docs/CONFIGURATION.md](../../../docs/CONFIGURATION.md#permissions).

## Disabled

`submit_result`, `report_failure` and the gate are gone. A node preset that
lists them in `tools:` simply doesn't get them, and
`--output-format result` exits 6.
