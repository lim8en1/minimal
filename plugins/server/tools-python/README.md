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
  line per task (running/queued, and the last few finished background
  tasks), then the running task's tail.
  Allowed by default: polling runs nothing.
- **Tool**: `python_output` — one task's output without blocking: `task_id`,
  `offset` and `length`, all required. The offset is a byte offset in the
  task's stream (a running task's live output, or a finished background
  task's final stdout capture); a negative one counts back from its end (`-8192` is the
  last 8 KiB). An optional `grep` keeps the slice's matching lines (RE2,
  matched per line; each match carries its stream offset, and lost-bytes
  markers never match). Allowed by default.
- **Tool**: `python_input` — feed the stdin channel of the running code; a
  blocking `input()` parks the interpreter until this is called. The channel
  never reaches EOF, so `sys.stdin.read()` never returns.
- **Tool**: `python_interrupt` — sends SIGINT: the running request fails with
  `KeyboardInterrupt` and the interpreter keeps its state.
- **Tool**: `python_restart` — kills the interpreter (SIGTERM then SIGKILL to
  the group): all state is lost, and the next `python_exec` starts fresh. The
  call waits for the kill, which may take a few seconds when the code ignores
  SIGTERM.
- **Command**: `/python` — inspect or restart the session's interpreter.
- **Lifetime contract**: nothing SYNCHRONOUS ever kills the interpreter —
  it is shared session state. A sync wait reaching core's
  `tools.auto_detach_s` (or the operator pressing ctrl+alt+b) DEMOTES to async
  instead of killing anything, and `detach: true` demotes at once; kills
  are explicit (`python_restart`, `/python restart`, session terminate,
  server exit) or a request's kill deadline: the model's optional
  `timeout`, never past core's `tools.max_runtime_s`, which applies when it
  passes none. On expiry the request is interrupted, and one that ignores
  SIGINT for `grace_s` is hard-killed (state lost). With `tools.auto_detach_s`
  0 (or no way to deliver a result later) `python_exec` waits until the code
  ends, bounded by `tools.max_runtime_s` or a cancel.
- **Environment contract**: state is per-session; the environment is ONE shared
  `.venv` per project, created on demand. Agent presets declare package
  contracts in their `tools-python` entry's `options` (see below); the declared set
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
an error naming it, and the plugin does not load. `rlimit_cpu_s` and
`memory_max_percent` take 0 for disabled/unlimited. The wait and kill timers
are core's (`tools.auto_detach_s`, `tools.max_runtime_s`); the old
`sync_wait_ceiling_s` and `background_max_runtime_s` are unknown fields, and
`minimal-server --migrate-config` removes them.

`plugins.d/tools-python.json`:

```json
{
  "python": "python3",
  "startup_timeout_s": 10,
  "install_timeout_s": 300,
  "grace_s": 2,
  "max_output_bytes": 65536,
  "max_capture_bytes": 1048576,
  "rlimit_cpu_s": 0,
  "max_file_size_bytes": 1073741824,
  "memory_max_percent": 50,
  "stream_head_bytes": 262144,
  "stream_tail_bytes": 786432
}
```

| Key | Default | Meaning |
| --- | --- | --- |
| `python` | `python3` | Fallback interpreter (bare-python path and venv creation); resolved on PATH at use time. |
| `startup_timeout_s` | `10` | Spawn + handshake window for a new interpreter (a broken venv is caught here, not mid-use). |
| `install_timeout_s` | `300` | Bounded venv creation / package installation. |
| `grace_s` | `2` | How long `python_interrupt` (and an expired kill deadline) waits before reporting "no reaction" / escalating to the hard kill. |
| `max_output_bytes` | `65536` (64 KiB) | Bounds the persisted result text per request. Past it the start and the end are kept and the whole text is spilled to `.minimal/tool-output/<session>/<tool_use_id>.txt`, which the result names. |
| `max_capture_bytes` | `1048576` (1 MiB) | Per-field capture cap (stdout, stderr, process output, result, exception message); the protocol-line limit is derived from it. |
| `rlimit_cpu_s` | `0` (off) | RLIMIT_CPU backstop for the interpreter process. Off by default: the interpreter's clock is the session's clock, and a CPU-spinning live session is the model's/user's to interrupt. |
| `max_file_size_bytes` | `1073741824` (1 GiB) | RLIMIT_FSIZE backstop for files the executed code writes. |
| `memory_max_percent` | `50` | Interpreter memory ceiling, percent of RAM: the interpreter runs in a transient systemd scope with `MemoryMax`, so a runaway is OOM-killed alone. Applies to the next interpreter spawned. Linux with a user systemd manager only; `0` = off. |
| `stream_head_bytes` | `262144` (256 KiB) | Live-output ring, head window (first bytes); `python_output` reads this while a task runs. |
| `stream_tail_bytes` | `786432` (768 KiB) | Live-output ring, tail window (last bytes). Total live ring bound is head + tail; bytes outside both come back as explicit gap markers. |

## Preset-declared packages

Agent presets (agents/*.md) may declare a package contract in their
`tools-python` entry's `options`. It is parsed once, when the preset
resolves -- a malformed contract (a flag among `packages`, a path outside the
project, an unknown key) fails that preset there, naming it, before any
session runs -- then rides every invocation as `ToolContext::preset_state`
and is diffed against the shared venv:

```yaml
plugins:
  tools-python:
    options:
      packages: [impacket, pefile==2023.2.7]
      requirements: [requirements.txt]
```

Another key, or a value of the wrong shape, fails the preset's resolve,
naming the preset and the key.
A preset that only declares packages and offers none of the tools writes
`enabled_tools: []` beside them.

- `packages`: pip requirement specs, verbatim: a registry name with optional
  extras and version specifiers, or a URL, a path (a relative one from the
  project root) or `name @ url`, installed from where it points (what a preset installs is its author's choice; the
  presets this project ships name registry packages only). A spec starting
  with `-` is refused: the installer would read it as an option
  (`--index-url`, `-e`).
- `requirements`: requirements files, project_root-relative paths.

## Permissions

Running and stopping code asks; reading what a run printed does not. No tool takes
patterns, so each rule is a mode only. `python_exec` takes no path: the code it
runs is not confined to the project (as with `bash`), and `out_of_workdir` on
it is a load error.

| Key | Default |
|---|---|
| `default` | -- (each tool's own) |
| `python_exec` | `ask` |
| `python_interrupt` | `ask` |
| `python_restart` | `ask` |
| `python_input` | `ask` |
| `python_tasks` | `allow` |
| `python_output` | `allow` |

Set per
preset (`plugins: {tools-python: {permissions: {python_exec: allow}}}`).
Defaults: [permission.hpp](permission.hpp), which `plugins.d/tools-python.json` `"permissions"` can redefine (rarely needed); the slice shape:
[docs/CONFIGURATION.md](../../../docs/CONFIGURATION.md#permissions).

## Config check

`/config` checks this plugin's settings after each save and on `c` (docs/PLUGINS.md, `minimal_plugin_check_config`). `python` must be runnable: a path that exists and is executable, or a name on PATH.
