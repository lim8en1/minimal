---
name: minimal-headless-node
description: Run a minimal node preset as a pipeline step (JSON in, schema-checked JSON out via `--output-format result`) and write such a preset.
---

See `minimal-headless` for flags and permissions.

```sh
minimal run --agent node-extract --prompt-file input.json --output-format result
```

The input is the file's content, verbatim: write the JSON document alone to
the file (e.g. with `write`), nothing around it. `minimal run -` reads it
from stdin instead. Where your own instructions name the file's place, the launch
line or what to do when a run fails, theirs win over this skill.

stdout is the result, one JSON line; a JSON line there is the result
whatever the exit code. stderr carries `[session <id>]` and any reason.
Exit codes: 0 result · 7 the node reported failure (`report_failure`),
reason on stderr (do not retry unchanged) · 65 rejected: input not JSON, fails `input_schema` or does not render through `input_template`, or a hook
refused it · 6 no result (the turn ended without a `submit_result`: no
`output_schema`, `tool_choice` unset or `auto`, or the call never came) · 2 turn
ceiling or output cut off: with a result on stdout, the node submitted it on its last round
(use it; it may be partial), without one it ran out first · 8 a plugin
stopped it (a spend limit, a repeating loop), reason on stderr · 3 model
or provider error (an `error:` line on stderr), or, without one, the model
refused or its output was filtered · 64 usage: the input file missing,
empty or over 8 MiB, or a bad flag (reason on stderr) · 69 no server.

After 2 with no result, or 3 with an `error:` line, `minimal run --resume
"$id" "continue" --output-format result` (the id from `[session <id>]`) gives
the node another `steps` budget on the same task; a follow-up is not checked
against `input_schema`. Do not resume a refusal: it is refused again.

**Preset** (`agents/<name>.md`; see `examples/agents/node-extract.md`):

```yaml
hidden: true
tool_choice: final     # the turn ends through submit_result, report_failure
                       # or the steps ceiling (`required`: a call on every request)
steps: 20              # the turn ceiling: tool rounds per turn
plugins:               # only what it uses; output_schema brings
                       # submit_result and report_failure
  tools-fs: {enabled_tools: [read]}
  node:
    options:
      input_schema: {...}    # optional, draft-7
      output_schema: {...}   # enables submit_result
      description: "..."     # appended to submit_result's description
      # optional, needs input_schema: the checked input, as `input`,
      # rendered into the prompt (Jinja: {{ input.x }}, {% for %})
      input_template: "..."
```

- `output_schema`: closed and fully required at every level (providers then
  enforce it); success only -- failure is `report_failure`, not a field.
- No external `$ref`. Tools that ask are denied: `allow` what it needs.
- Anthropic: a request that forces a call goes without extended thinking:
  every request under `required`; under `final`, only the reminder after a
  prose reply and the one extra request past the `steps` ceiling.
- The body says what the input means, what to submit, when to fail.

Test a good input, one it must refuse (7) and a malformed one (65).
