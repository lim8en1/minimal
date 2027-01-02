# node

Runs an agent preset as a pipeline step with JSON contracts. JSON goes in,
the agent works, and one JSON value comes out. Each end is checked against a
JSON Schema (draft-7) that the preset declares.

```sh
echo '{"text":"Total 12.50 EUR"}' \
  | minimal run --agent node-extract - --output-format result
# {"currency":"EUR","total":12.5}
```

## What it adds

- **`submit_result` tool**:
  - A preset definition builder swaps in the preset's `output_schema` as the
    tool's input schema. The schema is sent `strict` when its root is an
    object (not an `anyOf`/`oneOf`), it is closed and
    fully required at every level and uses only keywords the check walks
    (no `not`, `if`/`then`/`else`, `oneOf`/`allOf` at any level,
    `patternProperties`, `prefixItems`, `unevaluated*` and the like) and
    every subschema has a shape (a `type`, `anyOf`, `$ref`, `enum`, `const`,
    `items`, `properties` or `additionalProperties`; not `{}` or `true`), so
    providers enforce it while decoding.
    Any other schema is still enforced, by the tool's own validation.
  - Every call is validated against the same schema. Violations come back to
    the model as an error result listing each JSON-pointer path, and it
    retries.
  - A valid call finishes the turn: its arguments become the turn's
    structured result (`TurnCompletedEvent.result_json`).
- **`report_failure` tool**: offered wherever `submit_result` is. `{reason}`
  ends the turn as FAILED: `TurnCompletedEvent.result_failure` carries the
  reason, and `minimal run` exits 7 with it on stderr (jsonl: `failure` on the
  `turn_completed` line). A task the input does not support is a failure,
  reported as one -- never a value invented or shaped to pass the schema.
  `submit_result`'s description names it as that exit.
- **Both tools come with `output_schema`**: the plugin implies them (a preset
  extension), so a node preset gets them whatever its `enabled_tools` say. A node
  without either cannot end its task. A node spawned as a subagent has them
  too: a child's tools are its own preset's.
- **Input gate** (`minimal_plugin_register_turn_gates`): for a preset with an
  `input_schema`, the turn's prompt must parse as JSON and satisfy that schema.
  Otherwise the turn is rejected before anything runs or is persisted
  (`STOP_REASON_REJECTED`; `minimal run` exits 65). With an `input_template`
  the gate then replaces the prompt with the input rendered through it
  (see Input template).

Both schemas compile, and are checked against the draft-7 meta-schema, when
the preset is resolved; the input template compiles then too. A broken
contract fails the preset when it is selected, not on the first turn. Schemas must be self-contained: a `$ref`
outside the schema is refused.

## Configuration

Per preset, in the agent's frontmatter. The options below have no
`plugins.d` counterpart; `plugins.d/node.json` carries only the generic
`permissions` (see Permissions).

```yaml
tool_choice: final             # core: the turn ends only through a tool call
context_contributors: {enable: [permissions-brief]} # core: no AGENTS.md, memory, ...
plugins:
  tools-fs: {enabled_tools: [read]}   # only what the node uses before it submits
  node:
    options:
      input_schema:  {...}     # optional: the prompt's contract
      output_schema: {...}     # optional: the result's contract (brings
                               # submit_result and report_failure); its
                               # root is `type: object`: it becomes the
                               # tool's parameters
      description: "..."       # optional: appended to submit_result's description
      input_template: "..."    # optional, needs input_schema: the prompt
                               # the input becomes (see Input template)
```

Another key in `options` is an error. The options are read once per
preset, when it resolves: both schemas and the input template compile
there, and an unknown key, a schema or a template that does not compile
fails the preset, naming it -- no session
ever runs with a broken contract. A preset without `node` options is not
a node, and the plugin does nothing
for it. See `examples/agents/node-extract.md`.

- `context_contributors: {enable: [permissions-brief]}` is core's preset key
  too. Without it the node's prompt also carries every plugin's context
  section: the `AGENTS.md` of a trusted directory it runs in, saved memory
  entries. Those can change its behaviour from one directory or one day to
  the next. `permissions-brief` stays: it describes the session's own
  permission rules, which a headless run is held to.
- `tool_choice` is core's preset key, not this plugin's. Without it the
  model may end the turn in prose. `--output-format result` then exits 6 ("no
  structured result").
- With `tool_choice: final`, the model works freely, and the turn ends only
  through a valid `submit_result`, a `report_failure`, or the turn ceiling.
  With `steps` set, the last round they allow is a cache-safe nudge: its
  request is a normal round's (same tools, tool choice, thinking and
  parameters, so the prompt cache holds), behind a notice that asks for the
  call that submits what the node has, naming the tools that end the turn
  (`Tool::ends_turn()`: `submit_result` and `report_failure`); only calls to
  them run, and any other call is answered unrun. If that round still does
  not end the turn, the hard yank follows: one more request that offers
  only those two tools, with a call demanded (a reply without the call gets
  the reminder ahead of it). It is the one request at the limit that misses
  the cache. A turn that reached its last round is flagged
  (`TurnCompletedEvent.hit_max_turns`; in jsonl, on the `turn_completed`
  line): `minimal run --output-format result` still prints a result submitted
  there, and exits 2, and a parent sees it labelled as possibly partial. A
  reply that ends the turn in prose earlier costs one more request: a
  reminder, with a tool call demanded. A backend that ignores the demand ends
  the turn there.
- `tool_choice: required` demands a call on every request instead; its last
  round works the same way, and a reply that makes no call anyway (thinking
  alone) before the last round gets the same one reminder. Anthropic refuses
  a forced call together with extended thinking, so the Anthropic provider
  sends a forcing request without `thinking`: under `required` that is every
  request, under `final` the requests that demand a call (the reminder's and
  the yank's; never the last round's nudge).

A node that starts background work (`bash` or `python_exec` with
`detach: true`, or still running past the foreground wait, a non-blocking
subagent) cannot end its turn to wait for the
result: the result arrives at the next turn boundary, and the node's turn
ends only through `submit_result`. Grant the `tasks` plugin's `wait_tasks`
and `wait_task` too, and have the prompt say to call one before
`submit_result`: they wait inside the turn and return the results inline.
A `submit_result` called while any of the session's background tasks still
runs is refused, naming them and the wait tools (`ToolContext::running_tasks`):
the result would end the session and kill that work unseen, and a long
command moves to the background on its own. A bounded turn that reaches its
limit mid-work loses nothing: before the last round core waits for every
background task the turn started -- commands, python code, subagents --
stops none, and appends their results; the last round then submits from
them. On that round (`ToolContext::final_round`) the submit is taken even
if work an earlier turn started still runs: a refusal there would end the
turn with no result.

```yaml
plugins:
  tools-bash: {enabled_tools: [bash]}
  tasks: {}                    # wait_tasks, wait_task
```

Keep `output_schema` the shape of a SUCCESSFUL result. Don't add a status
field to carry failure: the contract would then pass a "failed" value as a
result. Failure is `report_failure`'s job: `submit_result` tells the model
never to invent a value, and to report failure through `report_failure`
when the input does not support a valid result.

The input gate applies to top-level turns, i.e. headless runs and TUI turns,
except a turn that continues the node's own task: the session has a history
and its last turn ran under the same preset. `minimal run --resume <id>
"continue"` after an exit 2 is such a turn; its input was checked when the
task started. A turn under another preset (`--resume <id> --agent <node>`
on someone else's session, an `/agent` switch) is gated.
Text steered into a running node turn is a continuation too: it passes.
A node spawned as a subagent does not meet the gate: a child's task is a
seeded turn (another session's model wrote it), which skips the turn gates.
The `subagents` plugin checks it instead, through this plugin's exported
contract (below), before the child starts. Its `submit_result` contract
holds either way.

## Input template

Without `input_template` the node's prompt is its input document as sent.
With one, the input is checked against `input_schema` first, then rendered
through the template, and the text is the prompt the run receives. This
happens on both ways in: a `minimal run` prompt (the input gate replaces it)
and a node spawned as a subagent (the `subagents` plugin seeds the child
with it, through the exported contract). The model sees the rendered
prompt, not the input document. The system prompt (the body) is not templated, so the prompt cache
holds across inputs.

The syntax is Jinja's, as the SDK's template module implements it
(`minimal/common/template.hpp`): `{{ ... }}` values, `{% if %}` and
`{% for %}`, functions like `upper(x)`, `join(list, ", ")`, `default(x, "y")`.
The input is `input`, whatever its type, so a schema whose root is an array
or a string works as well as an object. A value is inserted as text and never evaluated again, and the
prompt is not scanned for `@`-mentions, so a value naming a file does not
inline it. `{% include %}` and `{% extends %}` are refused.

```yaml
plugins:
  node:
    options:
      input_schema:
        type: object
        required: [priority, items]
        properties:
          priority: {type: string, enum: [low, high]}
          items:
            type: array
            items:
              type: object
              required: [name, qty]
              properties:
                name: {type: string}
                qty: {type: integer}
          note: {type: string}
      input_template: |
        Priority: {{ upper(input.priority) }}
        {% for item in input.items %}- {{ item.name }} x{{ item.qty }}
        {% endfor %}{% if existsIn(input, "note") %}Note: {{ input.note }}
        {% endif -%}
```

`{"priority": "high", "items": [{"name": "bolt", "qty": 4}, {"name": "nut",
"qty": 2}]}` becomes:

```text
Priority: HIGH
- bolt x4
- nut x2
```

Errors:

- A template that does not compile fails the preset when it resolves (at
  startup, `/reload` and `--check`), naming the preset and the spot:
  `agent preset 'orders': plugins: node: options.input_template does not
  compile: <line>:<col>: <what>` (a refused `{% include %}` or
  `{% extends %}` has no position).
- The input schema is checked first. An input that breaks it is rejected with
  the violations, before the template is asked.
- A name the input does not define is an error, not an empty string. A typo
  must not render as silence. An optional field is tested with
  `existsIn(input, "note")` or given a `default(input.note, "")`. An input
  that does not render is rejected like a violation (`minimal run` exits 65;
  a spawn is refused), with the template's line:col. So is one whose prompt
  would be blank, or past the template module's output cap (1 MiB); those
  carry no position.
- An empty string is true in a test: compare it, `!= ""`.

A continuation (`--resume <id> "continue"`, steered text) is not rendered:
the task's prompt was made when it started.

## Exported contract

`include/minimal/ext/node/contracts.hpp`, Provided as `node.contracts`
(`ContractService`), for a plugin built with `USES node`:

- `ContractOf(states)` -- a preset's node contract (its `node` entry's
  `input_schema` and `output_schema`, verbatim), read from the state node
  bound for the preset (`config::PresetStates`: `AgentPreset::plugin_states`,
  or a listed preset's `AgentPresetSummary::states`), or nothing for a
  preset that is not a node. A preset whose contract does not compile has
  no states to ask: it neither resolves nor lists.
- `CheckInput(schema, input)` -- the input gate's check on a value: "" when
  it satisfies the schema, else the violations as `path: message` lines,
  capped as the gate caps them.
- `PromptFor(states, input)` -- the prompt a checked input becomes: its
  rendering through the preset's `input_template` (`text`), nothing for a
  preset without one (the input, as JSON, is the prompt), or why it does not
  render (`error`).

The `subagents` plugin is the consumer: it makes a node preset's input schema
a form of `spawn_subagent`'s `task`, refuses a spawn whose task breaks it or
does not render, with the reason, so the parent model can retry, and seeds
the child with the prompt. With this
plugin disabled, `Find` returns null and no preset is a node there.

## Permissions

`submit_result` and `report_failure` default to `allow`: ending the turn
with a result, or a failure, changes nothing outside it, and a headless node
(allow-only: an `ask` is denied) must be able to take either exit. Neither
takes patterns, so each tool's rule is a mode only:

| Key | Default |
|---|---|
| `default` | -- (each tool's own) |
| `submit_result` | `allow` |
| `report_failure` | `allow` |

Set per preset
(`plugins: {node: {permissions: {submit_result: ask}}}`). Implying a tool
offers it, never permits it: a `deny` still refuses every call, and so does a
spawning parent's `deny` for its child. Defaults:
[permission.hpp](permission.hpp), which `plugins.d/node.json` `"permissions"` can redefine (rarely needed); the slice shape:
[docs/CONFIGURATION.md](../../../docs/CONFIGURATION.md#permissions).

## Disabled

`submit_result`, `report_failure` and the gate are gone, and a node preset
gets neither tool: `--output-format result` exits 6.
