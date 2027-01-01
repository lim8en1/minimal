# tools-bash

The `bash` tool (synchronous and background), the `/restart-shell` command,
the per-session shell-state service, and a session-lifecycle
observer. Split from tools-fs because it has a distinct security profile and is
the one tool with a plausible alternate implementation (container / remote
executor) someone would actually swap: disable this plugin and ship one
registering `bash`.

## What it adds

- **Tool**: `bash` — commands run through `/bin/sh -c` (operator-swappable via
  `shell`); the description tells the model to write POSIX sh, not bash. Ask by default: the permission gate IS the boundary; there is no
  allowlist. Invocations disclose the binaries they name, by resolved path,
  and the operator may grant them for the run (every session of its unit).
  Command pattern rules
  match per **stage** (see Permissions below).
- **Background bash**: the same command string through the same gate, but the
  call returns immediately: `detach=true`, the one name for it. Tasks are killable
  (`kill -- -PID` from a later call) and killed when the session ends; a
  process-global SIGKILL sweep at server exit is the last-resort backstop.
- **No default kill deadline**: no timeout the model must guess. A command still
  running after core's `tools.auto_detach_s` (2 min) moves to the background
  as a task, exactly as ctrl+alt+b would: the model gets the output so far and the
  task id, and the rest of the output and the exit status arrive later. Only
  core's `tools.max_runtime_s` (48 h, counted from the command's start, the
  foreground part included) kills a command the model gave no `timeout`; an
  explicit `timeout` may only be shorter. Both are settings.json values,
  not this plugin's.
- **ctrl+alt+b**: the operator can move a running FOREGROUND command to the
  background before that. The model gets the output so far plus how the rest
  arrives; the live process continues as a task under the same deadline. At
  the task limit (ctrl+alt+b or the automatic move) the command keeps running in
  the foreground and its row says why; the automatic move is tried once.

### Long-running tasks

Pass `detach: true` (never `nohup ... &`): the call acks at once with a task
id and pid; when the task finishes, its result is injected at the next turn
boundary as a separate `<task-result>` message (not the call's tool result).
The model is told not to poll for it. Inside a detached task, redirect output
to a file to follow it mid-run. A detached task starts in the session's cwd
and env, but its own `cd`/`export` are not adopted (it reports after later
foreground calls may have changed them); nor are those of a command the
user moved to the background (ctrl+alt+b). A bare `nohup cmd &` in a FOREGROUND
call is the one trap: the grandchild inherits
the output pipe, which would hold the call. The drain fails fast when the
grandchild is quiet — once the shell exits, a pipe still open with no data
for `kIdleAfterReap` (tools-bash/policy.hpp) ends the run, kills the group,
and the result carries a note pointing at `detach` or full redirection
(`cmd > log 2>&1 < /dev/null &`, the deliberate escape hatch that releases
the pipe and outlives the session). A grandchild that keeps writing resets
that countdown, and the call moves to the background after the foreground
wait like any long command.
- **Where the shell is**: cwd and env persist across calls. While the cwd is
  anywhere but the project root (and on the call that returns to it), every
  result the tool returns ends with `[cwd: <path>; project_root: <path>]` --
  a rejected, hook-blocked, timed-out, cancelled, detached or ctrl+alt+b-moved
  call's too -- so a `cd` many calls back never leaves the model running
  commands somewhere it forgot about. A call core refuses before the tool
  runs (a permission denial, a `core.pre_tool_use` block, a cancel before
  execution) carries no line, and a detached task's `<task-result>` none
  either; the description says a missing line means "at the project root"
  except on a call denied or cancelled before it ran.
- **Commands**: `/restart-shell` (resets the session's cwd/env). Background
  tasks are listed by the [tasks](../tasks/) plugin's `/tasks`.
- **Hook point**: `tools-bash.before_command` — a veto-capable point fired
  before the shell spawns, filterable by `program`; a Block means this plugin
  refuses the invocation.
- **Service**: `BashSessionStateService`, the sanctioned channel other plugins
  use to reach the per-session cwd/env store.

## Configuration

The plugin's own file, `plugins.d/<name>.json` (one per plugin, beside `plugins.json`), flat keys. Every
field is optional; a value out of range (non-positive, or `memory_max_percent`
outside 0-100) is a config error.

`plugins.d/tools-bash.json`:

```json
{
  "max_background_tasks": 32,
  "max_output_bytes": 65536,
  "max_file_size_bytes": 1073741824,
  "memory_max_percent": 50,
  "shell": "/bin/sh",
  "inherit_env": "allowlist"
}
```

| Key | Default | Meaning |
| --- | --- | --- |
| `max_background_tasks` | `32` | Per-session cap on live background tasks; over the limit is an error result, not a queue. |
| `max_output_bytes` | `65536` (64 KiB) | Bounds the PERSISTED result — the model's view, sized for a context window (~16–32k tokens of dense output). Past it the start and the end are kept and the whole output streams to `.minimal/tool-output/<session>/<tool_use_id>.txt`, which the result names (a detached task's result too; a ctrl+alt+b-moved command's background part goes to `<tool_use_id>-background.txt`, and its result says the file starts at the move). A foreground command the user tried to move while the task limit was full keeps one file for its whole output. Live streaming is uncapped (lossy by design). |
| `max_file_size_bytes` | `1073741824` (1 GiB) | RLIMIT_FSIZE backstop for written files. |
| `memory_max_percent` | `50` | Per-command memory ceiling, percent of RAM, enforced through a systemd scope on Linux; `0` = none. |
| `shell` | `/bin/sh` | A different POSIX shell, or a wrapper that enters a container, needs no code change. |
| `inherit_env` | `allowlist` | How the session's shell environment is seeded. `allowlist` filters to `$HOME`, `$PATH`, `$TMPDIR`, ... (the server process env carries provider API keys; seeding all of it let `env` persist credentials into the transcript). `all` restores the full seed as an explicit operator choice. Any other value is a named startup error. |

The timeouts are not here: how long a command holds the turn and the most it
may run are core's `tools.auto_detach_s` and `tools.max_runtime_s`
(settings.json, docs/CONFIGURATION.md), one rule for every tool that runs
processes. The old `timeout_s`, `max_timeout_s` and
`background_max_timeout_s` are unknown fields; `minimal-server
--migrate-config` removes them.

## Permissions

`bash`'s rule takes command patterns, matched against the command line and
each of its stages (pipeline members, `;`/`&&`/`||` list members, `$(...)`
bodies, and statements that set shell variables such as `export X=y`): an
`allow` must cover every stage, and a `deny` on any stage wins. Among
matching patterns a deny wins, else the most specific one. A stage is the
command's words without its redirects (`> /dev/null rm -rf /` is `rm -rf /`);
an env prefix stays in it, because `GIT_EXTERNAL_DIFF=x git diff` runs `x`:
`git diff *` does not allow it, and ask/deny patterns also match the stage
without the prefix. `bash`'s own patterns never judge a path: which paths a
command touches cannot be known without running it (the plugin's
`out_of_workdir` applies to `bash_redirect` and `bash_read`).

Output redirects are the exception: a file a command writes with `>`, `>>`,
`&>` or `>|` is judged as a write by **`bash_redirect`**, a path rule that
refines `bash`'s. Its patterns match the target's canonical absolute path
(resolved against the shell's cwd, as for the write tool), and a target
outside the project folds in its `out_of_workdir`. A command passes only when
its stages pass `bash` AND every target passes `bash_redirect`. A target no
pattern matches gets `bash`'s mode inside the project -- its `default`, not
the answer a `bash` allow pattern gave the command, so under `default: ask`
an allowed `git diff > out.txt` still asks; outside the project it asks (`out_of_workdir`) even when `bash` is
allowed, as a `write` there does, unless `bash` is stricter. `/dev/null` and fd duplications (`2>&1`)
are not writes, and on a command the scanner reads in full they are cut from
the whole line patterns match too (`git diff 2> /dev/null` has no `/…`
argument). A target the shell computes (`> $OUT`, `> ~/x`, `> *.log`,
`> {a,b}`) cannot be resolved: it could be anywhere, so it is judged as a
write outside the project to an unknown path (it asks even under `bash:
allow`), and no allow acts on that command at all; the literal targets beside
it are still judged each on its own. A relative target is judged where the
command starts: a `cd` in the command is not followed. Nor does an allow act
on a command with a word the shell brace-expands (`{a,b}`), since the program
gets other words than the line spells. A redirect that is not allowed
outright always asks (or is denied): a grant on a program never
covers where its output goes. The output files of the readers below count as
writes too: `sort -o f`, `sort -T d`, `uniq in out`, `find -fprint f`, and find's
`-delete` as a write of its start paths; an unquoted expansion given to `sort`,
`uniq` or `find` (`sort $OPTS f`, `find . $ACTIONS`) may be one of those, so
it is a write the shell computes.

Reads are the other exception: a file a command names as a read is judged by
**`bash_read`** as the `read` tool judges a path -- an input redirect's
target (`head < f`), and the path operands of the programs the scanner knows
only read: `cat`, `grep`, `head`, `tail`, `wc`, `ls`, `find`, `sort`, `uniq`,
`cut` (reader_operands.hpp; `ls` and `find` with no path, and `grep -r` with
none, read the working directory; a reader's operand starting `~/` is under the session's
`$HOME`). In the project a read is allowed and a dotenv file denied. A path
named outside the project (`cat ../other/x`, `ls ~`, `tail /var/log/x`,
`find / -name x`) folds in `out_of_workdir`: **ask** by default, as the
`read` tool there; the bundled read-only presets deny it. Machine-wide
crawls are not normal work. Two kinds of place outside are not "outside":
the read roots plugins register -- the skills and memory directories, where
a loaded skill points the model at its files -- lift the `out_of_workdir`
default for reads (its patterns, and `bash_read`'s, still apply); and the
bundled presets allow the temp dir by pattern (below). A path the shell
computes (`cat "$F"`, `cat ../*`, `wc -l $(git ls-files)`; a wildcard in
the last component, `src/*.cpp`, is judged by its directory) cannot be
placed: it is refused where `out_of_workdir` denies, and otherwise runs --
asking about every computed path would stall everyday commands. A
recursive read (`grep -r x
src`) is judged as a read of `src`, and nothing under it is enumerated; every
recursive grep (`-R`, `-nr`, `--recursive`, `-d recurse`) is also spelled
`grep -r <operands>` for ask and deny patterns, so `"grep -r*"` names them
all, and the bundled `review` preset denies it -- the `grep` tool is the search that
judges each file it opens. `bash_read` takes only its own tool-level keys --
bash's plugin-level keys are command globs -- but the plugin-level
`out_of_workdir` applies to it. A **filter on a pipe** -- `grep`, `head`,
`tail`, `wc`, `sort`, `uniq` or `cut` after a pipeline's first stage, with no
env prefix, reading only its standard input and spelled with short options
only -- needs no allow of its own; ask and deny patterns still match it. A
long option (`--x`) makes it a stage like any other: the rare options that
read a file list, run a program or read a file of their own
(`--files0-from`, `--compress-program`, `--random-source`) are long ones.

| Key | Default |
|---|---|
| `default` / `bash` | `ask` |
| `allow` / `ask` / `deny` | none -- glob lists over command lines (`"git status"`, `"rm *"`) |
| `bash_redirect` | `bash`'s mode, deny `**/.env`, `**/.env.*` -- path globs (`"**/out/**"`) |
| `bash_read` | `allow`, deny `**/.env`, `**/.env.*` -- path globs; its own keys only |
| `out_of_workdir` | `ask` (for `bash_redirect`, `bash`'s mode where that is stricter) -- writes and reads outside the project |

Plugin-level `default`/`allow`/`ask`/`deny` are `bash`'s; `bash_redirect`
takes only its own keys (and `out_of_workdir` from either level). So under a
preset's `tools-bash: {permissions: {default: deny, allow: [...]}}` a redirect no
`bash_redirect` pattern allows is denied, and one it allows passes. To let a
pipeline save its output:

```yaml
plugins:
  tools-bash:
    permissions:
      default: deny
      allow: ["jq *", "sort *"]
      bash_redirect: {allow: ["**/out/**"]}   # jq -r '.[].name' in.json > out/names.txt
```

The bundled presets open the system temp dir -- a build log, a scratch
file -- with `out_of_workdir` allow patterns: the working presets at plugin
level (reads and redirects), the read-only ones on `bash_read` only (an
input redirect: they allow no reader that takes a path).
Patterns match canonical paths, so the list is `/tmp/**`,
`/private/tmp/**` and `/private/var/folders/*/*/T/**` (macOS resolves
`/tmp` and its per-user `$TMPDIR` under `/private`); a `$TMPDIR` elsewhere
is one more pattern.

An `ask` pattern is never satisfied by a grant: a grant on
`/usr/bin/git` does not carry `git push --force` past `ask: ["git push *"]`.
The read-only carve-out in the bundled `plan` preset is the worked example
(`default: deny` plus one `allow` per program: `pwd` and read-only `git`;
files are read with the `read`, `grep`, `grep_files` and `glob` tools, so no program that
takes a path is allowed).

`bash`'s spec also carries a **brief note** (`ShellBriefNote()` in
[permission.hpp](permission.hpp)): the paragraph the `permissions-brief`
plugin adds below its lines wherever `bash` is listed, since a pattern line
alone does not tell the model how a command is cut into stages. In an
allow-only session it says that every stage and substitution must match an
allow (a filter on a pipe excepted), that an env prefix belongs to its
command, that a write must pass the redirect rule and a reader's file the
read rule, and how a computed path and an unreadable command are judged;
elsewhere, when `bash` denies something, that a deny on any stage denies the
whole command. It names no config key or file.

Set per
preset (`plugins: {tools-bash: {permissions: {...}}}`, a rule for one tool
under its name: `permissions: {bash: {...}}`).
Defaults: [permission.hpp](permission.hpp), which `plugins.d/tools-bash.json` `"permissions"` can
redefine (rarely needed); stage matching and normalized spellings: [docs/CONFIGURATION.md](../../../docs/CONFIGURATION.md#permissions).

## Known limits

The bash rules judge what a command **names**, not what it may reach. They
are a guard against obvious mistakes, not a sandbox, and they are kept small
on purpose: every special case covered is one more to maintain, and a rule
that asks on everyday work only pushes users to bypass mode, which switches
everything off. The protected routes for files are the `read`, `grep`,
`grep_files` and `glob` tools, which judge each path they open. Not seen by
the bash rules:

- what a program reads or writes by itself: an interpreter, `cp`, `tee`,
  `make`, and the helpers a repository configures git to run
  (`core.fsmonitor`, an external diff, textconv and filter drivers, hooks),
  read-only `git` included;
- a reader behind a wrapper (`env cat f`, `xargs grep x`, `sudo cat f`) or
  run by find's `-exec` -- the read-only presets allow neither;
- a reader's rarer options: anything outside its small option table
  (`--files0-from`, sort's `--compress-program`, an abbreviated long option)
  is a flag, and its value may be read as an operand -- on a pipe, a long
  option makes the reader a stage that needs an allow;
- a `cd` in the command: relative paths are judged where it starts;
- what a computed word expands to (`$F`, `$(...)`, `~user/x`, `cat ../*`,
  `< ~/x`): a read from one runs unless `out_of_workdir` denies (the
  read-only presets), a write to one asks (`bash_redirect`); so `cat "$F"`
  with `F=/etc/passwd` or `F=.env`, and `cat .e*`, run unasked in a working
  preset -- only a path the command names is judged, the dotenv deny
  included;
- what lies under a directory a recursive read is given;
- a symlink: a path is judged where it resolves, so a link from a skill
  directory to elsewhere is outside the read root.

These are accepted limits: closing them would mean parsing every program's
options and following the shell's state, which this plugin does not aim to
do.

## Notes

- Per-session cwd/env maps and the background registry live INSIDE this plugin
  (core holds no bash state) and are released on session end.

## Config check

`/config` checks this plugin's settings after each save and on `c` (docs/PLUGINS.md, `minimal_plugin_check_config`). `shell` must be runnable: a path that exists and is executable, or a name on PATH.
