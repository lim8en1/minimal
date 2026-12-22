---
name: minimal-headless-node
description: Run a minimal node preset as a pipeline step (JSON in, schema-checked JSON out via `--output-format result`) and write such a preset.
---

See `minimal-headless` for flags and permissions.

```sh
jq -n --arg t "$text" '{text: $t}' \
  | minimal --agent node-extract -p - --output-format result
```

stdout is the result, one JSON line; a JSON line there is the result
whatever the exit code. stderr carries `[session <id>]` and any reason.
Exit codes: 0 result · 7 the node reported failure (`report_failure`),
reason on stderr (do not retry unchanged) · 65 rejected: input not JSON or fails `input_schema`, or a hook
refused it · 6 no result (preset lacks `tool_choice: required`) · 2 turn
ceiling: with a result on stdout, the node submitted it on its last round
(use it; it may be partial), without one it ran out first · 8 a plugin
stopped it (a spend limit, a repeating loop), reason on stderr · 3 model
or provider error (an `error:` line on stderr), or, without one, the model
refused or its output was filtered · 69 no server.

After 2 with no result, or 3 with an `error:` line, `minimal --resume "$id"
-p "continue" --output-format result` (the id from `[session <id>]`) gives
the node another `steps` budget on the same task; a follow-up is not checked
against `input_schema`. Do not resume a refusal: it is refused again.

**Preset** (`agents/<name>.md`; see `examples/agents/node-extract.md`):

```yaml
hidden: true
tool_choice: required
tools: [...]           # only what it uses; output_schema brings
                       # submit_result and report_failure
tool_config:
  node:
    input_schema: {...}    # optional, draft-7
    output_schema: {...}   # enables submit_result
    description: "..."     # appended to submit_result's description
```

- `output_schema`: closed and fully required at every level (providers then
  enforce it); success only -- failure is `report_failure`, not a field.
- No external `$ref`. Tools that ask are denied: `allow` what it needs.
- Anthropic: no extended thinking with `tool_choice: required`.
- The body says what the input means, what to submit, when to fail.

Test a good input, one it must refuse (7) and a malformed one (65).
