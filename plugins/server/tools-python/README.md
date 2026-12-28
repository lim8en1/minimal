# tools-python

The persistent Python interpreter: the `python_exec`, `python_tasks`,
`python_output`, `python_input`, `python_interrupt` and `python_restart`
tools, the `/python` command, and a session-lifecycle observer. One operation
per tool, every field it needs required.

## What it adds

- **Tool**: `python_exec` — code runs in a PERSISTENT per-session interpreter
  (state survives across calls). Ask by default; executed
  code runs with the full privileges of the local user, and disclosure names
  the interpreter binary that will run (and the one a restart would start),
  shows the code, and lists the declared packages the call may install. Same "model error, not malice" threat model
  as bash: against an adversarial model, only a container helps.
- **Tool**: `python_tasks` — check on running work without blocking: one
  line per task (running/queued/finished), then the running task's tail.
  Allowed by default: polling runs nothing.
- **Tool**: `python_output` — one task's output without blocking: `task_id`,
  `offset` and `length`, all required. The offset is a byte offset in the
  task's stream (a running task's live output, or a finished task's final
  stdout capture); a negative one counts back from its end (`-8192` is the
  last 8 KiB). An optional `grep` keeps the slice's matching lines (RE2,
  matched per line; each match carries its stream offset, and lost-bytes
  markers never match). Allowed by default.
- **Tool**: `python_input` — feed the stdin channel of the running code; a
  blocking `input()` parks the interpreter until this is called. The channel
  never reaches EOF, so `sys.stdin.read()` never returns.
- **Tool**: `python_interrupt` — sends SIGINT: the running request fails with
  `KeyboardInterrupt` and the interpreter keeps its state.
- **Tool**: `python_restart` — kills the interpreter (SIGTERM then SIGKILL to
  the group): all state is lost, and the next `python_exec` starts fresh.
- **Command**: `/python` — inspect or restart the session's interpreter.
- **Lifetime contract**: unlike background bash, nothing SYNCHRONOUS ever
  kills the interpreter — it is shared session state. A sync wait reaching
  `sync_wait_ceiling_s` (or the operator pressing ctrl+alt+b) DEMOTES to async
  instead of killing anything; kills are
  always explicit (`python_restart`, `/python restart`, session terminate,
  server exit). The one destructive timer is the request's own opt-in
  `max_runtime`: on expiry the request is interrupted, and one that ignores
  SIGINT for `grace_s` is hard-killed (state lost, by the caller's
  explicit deadline).
- **Environment contract**: state is per-session; the environment is ONE shared
  `.venv` per project, created on demand. Agent presets declare package
  contracts via `tool_config.python` frontmatter (see below); the declared set
  is diffed on every call against this interpreter's record AND every other
  live session's in the project — additive entries auto-install (immediately
  importable), spec conflicts are reported once instead of silently
  re-versioning the shared environment under code that already imported it.
  A package nobody declared is the model's to add: a `ModuleNotFoundError`
  result tells it to install into `.venv` (uv, else pip; creating the venv
  first if needed) -- in the result, not the description, which it would
  cost on every request. An interpreter already running `.venv/bin/python`
  imports it at once; one started on system python needs `python_restart`,
  after which the next `python_exec` starts on the venv.
- **Output**: `print`/`sys.stdout` is captured per request and streamed live;
  process-level output (fd 1/2 — `subprocess`, `os.system`, C extensions) is
  attributed to the running request and reported as its own section. A
  trailing expression's `repr` is the result (`None` is no result, as in the
  REPL); tracebacks show the executed source lines.

## Configuration

The plugin's own file, `plugins.d/<name>.json` (one per plugin, beside `plugins.json`). ALL times are
SECONDS. Every field is optional; an unknown field or an out-of-range value is
an error naming it, and the plugin does not load. `sync_wait_ceiling_s`,
`rlimit_cpu_s`, `background_max_runtime_s` and `memory_max_percent` take 0 for
disabled/unlimited.

`plugins.d/tools-python.json`:

```json
{
  "python": "python3",
  "sync_wait_ceiling_s": 300,
  "startup_timeout_s": 10,
  "install_timeout_s": 300,
  "grace_s": 2,
  "max_output_bytes": 65536,
  "max_capture_bytes": 1048576,
  "rlimit_cpu_s": 0,
  "max_file_size_bytes": 1073741824,
  "memory_max_percent": 50,
  "stream_head_bytes": 262144,
  "stream_tail_bytes": 786432,
  "background_max_runtime_s": 0
}
```

| Key | Default | Meaning |
| --- | --- | --- |
| `python` | `python3` | Fallback interpreter (bare-python path and venv creation); resolved on PATH at use time. |
| `sync_wait_ceiling_s` | `300` | Ceiling on a model-supplied sync `timeout`. 0 = unlimited. Reaching the ceiling demotes the wait to async — it never destroys state. |
| `startup_timeout_s` | `10` | Spawn + handshake window for a new interpreter (a broken venv is caught here, not mid-use). |
| `install_timeout_s` | `300` | Bounded venv creation / package installation. |
| `grace_s` | `2` | How long `python_interrupt` (and a `max_runtime` expiry) waits before reporting "no reaction" / escalating to the hard kill. |
| `max_output_bytes` | `65536` (64 KiB) | Bounds the persisted result text per request. Past it the start and the end are kept and the whole text is spilled to `.minimal/tool-output/<session>/<tool_use_id>.txt`, which the result names. |
| `max_capture_bytes` | `1048576` (1 MiB) | Per-field capture cap (stdout, stderr, process output, result, exception message); the protocol-line limit is derived from it. |
| `rlimit_cpu_s` | `0` (off) | RLIMIT_CPU backstop for the interpreter process. Off by default: the interpreter's clock is the session's clock, and a CPU-spinning live session is the model's/user's to interrupt. |
| `max_file_size_bytes` | `1073741824` (1 GiB) | RLIMIT_FSIZE backstop for files the executed code writes. |
| `memory_max_percent` | `50` | Interpreter memory ceiling, percent of RAM: the interpreter runs in a transient systemd scope with `MemoryMax`, so a runaway is OOM-killed alone. Applies to the next interpreter spawned. Linux with a user systemd manager only; `0` = off. |
| `stream_head_bytes` | `262144` (256 KiB) | Live-output ring, head window (first bytes); `python_output` reads this while a task runs. |
| `stream_tail_bytes` | `786432` (768 KiB) | Live-output ring, tail window (last bytes). Total live ring bound is head + tail; bytes outside both come back as explicit gap markers. |
| `background_max_runtime_s` | `0` (off) | The `max_runtime` deadline for a request that passes none; a per-call value overrides it (`0` = unlimited). |

## Preset-declared packages

Agent presets (agents/*.md) may declare a package contract in their
`tool_config.python` frontmatter; it rides every invocation as
`ToolContext::tool_config` and is diffed against the shared venv:

```json
{
  "packages": ["impacket", "pefile==2023.2.7"],
  "requirements": ["requirements.txt"]
}
```

- `packages`: package specs, verbatim. A spec starting with `-` is refused:
  the installer would read it as an option (`--index-url`, `-e`).
- `requirements`: requirements files, project_root-relative paths.

## Permissions

Running and stopping code asks; reading what a run printed does not. No tool takes
patterns, so each rule is a mode only:

| Key | Default |
|---|---|
| `default` | -- (each tool's own) |
| `python_exec` | `ask` |
| `python_interrupt` | `ask` |
| `python_restart` | `ask` |
| `python_input` | `ask` |
| `python_tasks` | `allow` |
| `python_output` | `allow` |

Set by the operator in `plugins.d/tools-python.json` `"permissions"`, or per
preset (`plugins: - tools-python: {...}`, or `tools: - python_exec: allow`).
Defaults: [permission.hpp](permission.hpp); layering and the slice shape:
[docs/CONFIGURATION.md](../../../docs/CONFIGURATION.md#permissions).

## Config check

`/config` checks this plugin's settings after each save and on `c` (docs/PLUGINS.md, "Config checks"). `python` must be runnable: a path that exists and is executable, or a name on PATH.
