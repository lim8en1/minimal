---
name: minimal-headless
description: Run another minimal agent non-interactively (`minimal run`) from the shell; read its output and exit code; resume its session.
---

`minimal run` runs a prompt in a new top-level session on the shared local
server, until that session is idle. Not your subagent: it knows only its prompt and its project (the
current directory -- `cd` there first). Write the prompt as a complete task.

```sh
minimal run "task" [--agent PRESET] [--model PROVIDER/MODEL]
minimal run --prompt-file task.md --output-format jsonl > run.jsonl
minimal run --resume "$id" "next step"   # keeps its preset, model and root
```

On `--resume`, `--agent`/`--model` replace the session's preset or model for
good; `--workdir`, `--parent`, `--retention` and `--group new:...` are
refused, and `--group NAME` must be the session's group (one in none joins
it).

The prompt is one argument: quote it. One starting with `-` is read as a
flag, and one starting with `/` runs as a slash command: put prompt text that
starts with either after `--` (`minimal run -- "/x ..."`) or in a file.
`--prompt-file PATH` sends the file's content as written -- no shell quoting,
no command-line length limit, a leading `/` stays prompt text; `minimal run
-` does the same from stdin.
Either is capped at 8 MiB; a missing, empty or oversized prompt exits 64.
Pass `--prompt-file` once and never beside a prompt.

Without `--model` the run uses the configured default model; pass it to pin one.

**Permissions.** Nobody can answer a prompt, so every tool call that would ask
is denied. `--dangerously-bypass` approves them (denies still hold); use it
only if the user asked for that.

**Output.** text: stdout is the answer, `[session <id>]` on stderr (and
`[group <id> <name>]` when the run is in a group). jsonl: one object per line
with `type` and `session_id`: `session_created` first (with `group_id` and
`group_name`), `text_delta` (`text`), `error`, `turn_completed` per turn;
`session_idle` last when the agent started detached work.

**Linking and groups.** A run you start is linked to your session
automatically and listed under it; `--no-parent` makes it stand alone.
A run started from a session in a group joins that group, unless `--group`
names another or `--no-parent` is given. Several runs of one task belong
together: start the first with `--group new:NAME` (the name it got is on the
group line), pass `--group NAME` to the others, and `minimal group finish
NAME --status ok|partial|failed` when done. `minimal sessions list` and `minimal sessions
show ID` find a session again; `--retention CLASS` sets how long a new run is
stored (`keep`: until deleted; any other class must already exist), only
when the run is created.

**Model errors.** A failed request (a transient network error, 429, 5xx) is
retried with backoff (a `notice` per retry).
Exit 3 means the turn failed: the session keeps everything done so far, and
`--resume` continues it after a transient error. A refused TLS certificate or
a bad URL or header fails at once, "(not retried: ...)": resuming fails the
same way, so report the error to the user instead.

**Exit codes.** 0 done · 2 truncated (max tokens or turn ceiling) · 3 error or
refusal · 4 cancelled (interrupted, or a /command declined: a run confirms
nothing unless `--dangerously-bypass`) · 6 no structured result
(`--output-format result`) · 7 the agent reported failure (stderr) · 8 a plugin
stopped it (a spend limit, a repeating loop; reason on stderr) · 64 usage ·
65 prompt rejected · 69 no server/session ended · 70 internal. Check the code
before trusting the output.

**Long runs** may outlast your shell timeout: raise it, or start the command
as background work if your shell tool can. A
run waits for the detached work its agent starts, so its output is complete.
To see how a run is going meanwhile, print its newest messages, one line per
tool call: `minimal plugin call session-export export '{"session_id": "<id>",
"format": "text", "tools": "brief", "last": 30}'`.
