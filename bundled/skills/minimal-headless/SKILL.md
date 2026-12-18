---
name: minimal-headless
description: Run another minimal agent non-interactively (`minimal -p`) from the shell; read its output and exit code; resume its session.
---

`minimal -p` runs one turn of a new top-level session on the shared local
server. Not your subagent: it knows only its prompt and its project (the
current directory -- `cd` there first). Write the prompt as a complete task.

```sh
minimal -p "task" [--agent PRESET] [--model PROVIDER/MODEL]
minimal -p - < task.md --output-format jsonl > run.jsonl
minimal --resume "$id" -p "next step"   # keeps its preset, model and root
```

Without `--model` the run uses `settings.json` `default_model`; pass it to pin one.

**Permissions.** Nobody can answer a prompt, so every tool call that would ask
is denied. `--dangerously-bypass` approves them (denies still hold); use it
only if the user asked for that.

**Output.** text: stdout is the answer, `[session <id>]` on stderr. jsonl: one
object per line with `type` and `session_id`: `session_created` first,
`text_delta` (`text`), `error`, `turn_completed` last.

**Exit codes.** 0 done · 2 truncated (max tokens or turn ceiling) · 3 error or
refusal · 4 cancelled · 7 the agent reported failure (stderr) · 64 usage ·
65 prompt rejected · 69 no server/session ended · 70 internal. Check the code
before trusting the output.

**Long runs** may outlast your shell timeout: raise it, or run detached with
output redirected to a file.
