---
name: minimal-headless-node
description: Run a minimal node preset as a pipeline step (JSON in, schema-checked JSON out via `--output-format result`) and write such a preset.
---

See `minimal-headless` for flags and permissions.

```sh
jq -n --arg t "$text" '{text: $t}' \
  | minimal --agent node-extract -p - --output-format result
```

stdout is the result, one JSON line. Exit codes: 0 result · 7 the node
refused, reason on stderr (do not retry unchanged) · 65 input not JSON or
fails `input_schema` · 6 no result (preset lacks `tool_choice: required`) ·
2 turn ceiling (a result on stdout was submitted on the last round: maybe
partial) · 3 model error · 69 no server.

After 2 or 3, `minimal --resume "$id" -p "continue" --output-format result`
gives the node another `steps` budget on the same task; a follow-up is not
checked against `input_schema`.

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
