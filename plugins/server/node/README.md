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
    fully required at every level and uses only keywords the check walks
    (no `not`, `if`/`then`/`else`, `patternProperties`, `prefixItems`,
    `unevaluated*` and the like), so providers enforce it while decoding.
    Any other schema is still enforced, by the tool's own validation.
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
  `submit_result`'s description names it as that exit.
- **Or the final reply** (`result: structured_output`, below): the result is
  the text the node ends its task with, decoded under the provider's native
  structured outputs and validated against `output_schema`. `report_failure`
  stays; `submit_result` is gone.
- **Both tools come with `output_schema`**: the plugin implies them (a preset
  extension), so a node preset gets them whatever its `tools:` says. A node
  without either cannot end its task. A node spawned as a subagent has them
  too: a child's tools are its own preset's. (In `structured_output`:
  `report_failure` alone, and `submit_result` is withheld even where
  `tools:` lists it.)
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
tools: [...]                   # only what the node uses before it submits
context_contributors: {enable: [permissions-brief]} # core: no AGENTS.md, memory, ...
tool_config:
  node:
    input_schema:  {...}       # optional: the prompt's contract
    output_schema: {...}       # optional: the result's contract (brings
                               # submit_result and report_failure)
    description: "..."         # optional: appended to submit_result's description
                               # (structured_output: to the result brief)
    result: tool_call          # optional: tool_call (the default) or
                               # structured_output (below)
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
  line): `minimal -p --output-format result` still prints a result submitted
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
tools: [bash, wait_tasks, wait_task]
```

Keep `output_schema` the shape of a SUCCESSFUL result. Don't add a status
field to carry failure: the contract would then pass a "failed" value as a
result. Failure is `report_failure`'s job: `submit_result` tells the model
never to invent a value, and to report failure through `report_failure`
when the input does not support a valid result.

The input gate applies to top-level turns, i.e. headless runs and TUI turns,
except a turn that continues the node's own task: the session has a history
and its last turn ran under the same preset. `minimal --resume <id> -p
"continue"` after an exit 2 is such a turn; its input was checked when the
task started. A turn under another preset (`--resume <id> --agent <node>`
on someone else's session, an `/agent` switch) is gated.
A node spawned as a subagent does not meet the gate: a child's task is a
seeded turn (another session's model wrote it), which skips the turn gates.
The `subagents` plugin checks it instead, through this plugin's exported
contract (below), before the child starts. Its `submit_result` contract
holds either way.

## `result: structured_output`

```yaml
tools: [read]                  # tool_choice stays auto: the turn ends in a reply
tool_config:
  node:
    result: structured_output
    output_schema: {...}       # required in this mode
```

The node's result is its final reply instead of a `submit_result` call: the
plugin sets the preset's response format (core's
`AgentPreset::response_format`), and core sends `output_schema` as the
request's response schema (`ChatRequest::response_schema`), which each
provider maps to its native structured outputs:

| Backend | Wire | Beside callable tools |
|---|---|---|
| `anthropic` | `output_config.format: {type: json_schema, schema}` (merged with an `@effort`'s `output_config`) | yes |
| `openai` (plain), `openrouter`, `litellm` dialects | `response_format: {type: json_schema, json_schema: {name: "result", schema, strict}}` | yes |
| `openai`, `llamacpp` dialect | the same `response_format`; llama-server compiles it to a grammar | no: only on a request with no callable tool |
| `openai`, `vllm` dialect | the same `response_format` | no: only on a request with no callable tool |
| `openai`, `deepseek` dialect | -- (json_object only) | refused |

- **The verdict.** The text of the reply that ends the turn cleanly
  (`end_turn`, no tool call) is parsed as JSON -- surrounding whitespace, or
  one code fence around the whole of it, allowed -- and validated against
  `output_schema`. Valid, it is the turn's result
  (`TurnCompletedEvent.result_json`; `--output-format result` prints it as in
  `tool_call` mode). Anything else ends the turn as FAILED with why
  (`result_failure`: "not a JSON value", or the violations as `path:
  message` lines; `minimal -p` exits 7). A reply cut by its output limit, a
  refusal, a cancel or a guard stop ends as itself, with neither.
- **`report_failure` stays**, implied as in `tool_call` mode: the exit for a
  task the input does not support. A brief in the system prompt (a framed
  `Result` section) tells the model that its final reply is the result, gives
  the schema, and names `report_failure`.
- **With tools off** (the yank past the last round of `steps` when that
  round did not end the turn, the result round below) no tool runs, so the form itself carries the failure exit: the
  request's schema is `anyOf: [output_schema, {"report_failure": {"reason":
  string}}]` (the schema's `$defs`/`definitions` moved to the new root), and
  a reply in the failure branch fails the turn with its reason, as the call
  would. The brief names that form too. A reply in that shape is read as a
  failure in any round, unless `output_schema` itself accepts it, and it is
  final: a reported failure is never asked for again.
- **A stray `submit_result` call** (a preset that lists it, or a model that
  guesses) is answered with where the result goes instead: the final reply.
- **`strict`** is sent when the schema is closed and fully required (the same
  test `submit_result` uses); OpenAI then enforces it exactly, else loosely.
  The tool-less form (below) is never strict: its root `anyOf` is outside
  OpenAI's strict subset.
  Anthropic and llama.cpp always enforce. The plugin's own validation is the
  contract either way.
- **A backend that cannot take the pair** (llama.cpp refuses a schema beside
  callable tools, vLLM decodes the whole reply under it) gets the schema only
  on a request with no callable tool. Its tool rounds are decoded freely; a
  free reply that ends the turn and passes the verdict is the result. One
  that does not gets the **result round**: one more request, with a
  final-round notice asking for the result again, tool choice `none` (the
  tools array unchanged, so llama-server keeps its cached prompt) and the
  tool-less form enforced. Its verdict is final, and so is any reply of a
  tool-less round that makes a call instead (no tool runs there: the turn
  fails, "the final reply is empty"). The last round of a `steps` budget is
  a normal request (its nudge: calls other than `report_failure` refused,
  the reply judged as above); the tool-less yank past it, when one follows,
  carries the form the same way. On a backend that takes the pair no result
  round is needed: every request carries the schema, the yank its tool-less
  form.
- **A backend with no structured outputs refuses the preset** where it meets
  its provider -- session start, a resume, `/agent`, `/model`, a per-turn
  model, a spawn -- naming the preset, the model, the backend and the
  dialect, before any request. Nothing runs with the form unenforced.
- **Unsupported schema features** are the backend's to report: Anthropic and
  OpenAI's strict mode refuse keywords they cannot enforce (Anthropic:
  numeric bounds, `oneOf`, `not`, recursion, open `additionalProperties`)
  with a 400 naming the keyword, on the first request -- a request error, so
  the turn fails with the backend's message, never with free text. The
  limits differ per backend and model generation, so the plugin does not
  guess at them; it checks only what holds everywhere (a valid draft-7
  schema, self-contained).
- **`tool_choice`** must stay `auto` (the default): `final` or `required`
  would demand a call after the result. Core refuses the pair at resolve.
- **Prompt caching**: the schema is constant per preset, so it does not move
  the cached prefix; the last round of `steps` sends a normal round's
  request; on a backend without the pair, the schema of the yank or a result
  round rides a request whose tools array is unchanged (tool choice `none`).
- **Background work** is not waited for inside the turn: unlike a
  `submit_result` call, which is refused while the session's work runs, the
  final reply ends the turn as it is. A node that detaches work calls
  `wait_tasks` or `wait_task` before it replies (see above).

## Exported contract

`include/minimal/ext/node/contracts.hpp`, Provided as `node.contracts`
(`ContractService`), for a plugin built with `USES node`:

- `ContractOf(tool_config)` -- a preset's node contract (its
  `input_schema` and `output_schema`, verbatim), or nothing for a preset
  that is not a node (or one whose slice does not parse; that preset fails
  to resolve on its own).
- `CheckInput(schema, input)` -- the input gate's check on a value: "" when
  it satisfies the schema, else the violations as `path: message` lines,
  capped as the gate caps them.

The `subagents` plugin is the consumer: it makes a node preset's input schema
a form of `spawn_subagent`'s `task` and refuses a spawn whose task breaks
it, with the violations, so the parent model can retry. With this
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

Set by the operator in `plugins.d/node.json` `"permissions"`, or per preset
(`plugins: - node: {...}`, or `tools: - submit_result: ask`). Implying a tool
offers it, never permits it: a `deny` still refuses every call, and so does a
spawning parent's `deny` for its child. Defaults:
[permission.hpp](permission.hpp); layering and the slice shape:
[docs/CONFIGURATION.md](../../../docs/CONFIGURATION.md#permissions).

## Disabled

`submit_result`, `report_failure`, the gate and the response format are gone,
and a node preset gets neither tool: `--output-format result` exits 6 (a
`structured_output` node's reply is then plain text).
