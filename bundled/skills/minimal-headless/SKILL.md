---
name: minimal-headless
description: Run another minimal agent non-interactively (`minimal -p`) from the shell; read its output and exit code; resume its session.
---

`minimal -p` runs a prompt in a new top-level session on the shared local
server, until that session is idle. Not your subagent: it knows only its prompt and its project (the
current directory -- `cd` there first). Write the prompt as a complete task.

```sh
minimal -p "task" [--agent PRESET] [--model PROVIDER/MODEL]
minimal --prompt-file task.md --output-format jsonl > run.jsonl
minimal --resume "$id" -p "next step"   # keeps its preset, model and root
```

`--prompt-file PATH` sends the file's content as written -- no shell quoting,
no command-line length limit, a leading `/` stays prompt text; `-p -` does the
same from stdin. Either is capped at 8 MiB; a missing, empty or oversized
prompt exits 64. Pass `--prompt-file` once and never beside `-p`.

Without `--model` the run uses `settings.json` `default_model`; pass it to pin one.

**Permissions.** Nobody can answer a prompt, so every tool call that would ask
is denied. `--dangerously-bypass` approves them (denies still hold); use it
only if the user asked for that.

**Output.** text: stdout is the answer, `[session <id>]` on stderr. jsonl: one
object per line with `type` and `session_id`: `session_created` first,
`text_delta` (`text`), `error`, `turn_completed` per turn; `session_idle` last
when the agent started detached work.

**Model errors.** A failed request (a transient network error, 429, 5xx) is
retried with backoff (`settings.json` `provider_retry`; a `notice` per retry).
A refused TLS certificate or a bad URL or header fails at once, "(not
retried: ...)": fix the config, don't resume. Exit 3 means the turn failed:
the session keeps everything done so far, and `--resume` continues it.

**Exit codes.** 0 done · 2 truncated (max tokens or turn ceiling) · 3 error or
refusal · 4 cancelled · 7 the agent reported failure (stderr) · 64 usage ·
65 prompt rejected · 69 no server/session ended · 70 internal. Check the code
before trusting the output.

**Long runs** may outlast your shell timeout: raise it, or run detached. A
run waits for the detached work its agent starts, so its output is complete.
