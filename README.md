<p align="center">
  <picture>
    <source media="(prefers-color-scheme: dark)" srcset="docs/assets/wordmark-dark.svg">
    <img src="docs/assets/wordmark-light.svg" alt="minimal" width="420">
  </picture>
</p>

An extensible, plugin-based agent harness: the program around a model that
runs the turn loop, sessions, tools and provider calls. It is general-purpose
-- what an agent can do, and what it looks like while doing it, is decided by
the plugins you load, not by the core.

The core is deliberately small. It owns the mechanisms: the turn loop,
sessions and their SQLite store, the permission gate, compaction triggering,
child sessions, and the gRPC protocol between server and client. Everything else
is a plugin built against the same ABI a third-party plugin uses -- the tools,
the model providers, the `/`-commands, subagents, memory, cost tracking, and on the
client side even the chat surface, the prompt editor and the widget kit.
Disable what you don't want, rename what you keep, replace any of it, add
your own.

The bundled set happens to make a capable coding agent (file, search, shell
and Python tools, coding-oriented agent presets), but that is one
configuration, not the product: swap the tools and presets and the same
harness runs a research agent, an ops assistant, or something else.

- **Plugin-first.** ~20 server extension points (tools, dynamic tool sources
  such as MCP, providers and model catalogs, commands, agent preset
  extensions, context contributors, compaction strategies, permission models
  and advisors, hook points, cross-plugin services) and ~15 client ones
  (views, renderers, status segments, the chat surface, prompt editor and
  widget kit). Each plugin owns its config file, its permission policy and
  its slice of the UI.
- **Tweakable all the way down.** Most of what is a hard-coded choice
  elsewhere is configuration here:
  - Compaction is a pluggable strategy, chosen globally or per agent preset.
    Its instructions are plain prompt files you edit (`prompts/compression.md`,
    `prompts/compression-structured.md`).
  - The system and subagent prompts are markdown files in the config dir, and
    so are the agent presets.
  - Tools can be renamed through aliases, or replaced outright: disable the
    bundled plugin and load your own of the same name.
  - Most capabilities can be switched off: a whole plugin in `plugins.json`,
    a single tool per agent preset (by leaving it out of its plugin's
    `enabled_tools`), or refused everywhere by a `deny` rule in that
    plugin's `plugins.d` file.
  - Every plugin owns its tools' permissions: their defaults sit in one
    file per plugin, and you override them per plugin
    (`plugins.d/<plugin>.json`) or per agent preset — no central category
    table.
- **Light.** A native C++ server and client. The running server uses tens of
  MiB of RAM (about 25 MiB typical). Built for long conversations: 512k–1M
  token histories without holding or re-rendering full history; compaction is
  triggered from context occupancy and streamed incrementally.
- **Local and single-user.** One server per machine, shared by every client;
  sessions persist in SQLite and survive client disconnects. Clients are a
  C++/FTXUI terminal UI and a headless mode (`minimal run`: a prompt, run until
  the session is idle, its turns' output printed) over the same gRPC
  interface.

Architecture and design decisions: [ARCHITECTURE.md](ARCHITECTURE.md) ·
Extensibility: [docs/EXTENSIBILITY.md](docs/EXTENSIBILITY.md) ·
Licensed under [Apache 2.0](LICENSE).

## Quick start

Requires a C++20 compiler on macOS or Linux (native Windows is not supported;
use WSL).

```sh
export VCPKG_ROOT=/path/to/vcpkg
make            # configure + build (cmake preset `default`)
make install    # binaries, libraries, plugins + config seeding
```

Then point `providers.json` at a backend and run:

```sh
minimal         # TUI client (auto-spawns the local server if needed)
```

Full build/install instructions (presets, sanitizers, install layout, config
seeding): **[BUILD.md](BUILD.md)**.

## Command line

`minimal` — TUI client and headless client in one binary, split by mode:

```sh
minimal [--resume SESSION_ID]          # the TUI
minimal run [flags] PROMPT             # one headless run, then exit
minimal run [flags] -                  # the prompt from stdin
minimal run [flags] --prompt-file PATH
minimal watch SESSION_ID               # follow a running session, read-only
minimal sessions | group | plugin | status-bar ...
```

`minimal --help` is the overview; `minimal run --help` and `minimal watch
--help` list each mode's flags.

**The TUI.** `--resume SESSION_ID` opens a stored session: it attaches when
the session is live and revives it from its transcript when not; it keeps its
project_root, and the preset and model it last ran (`/agent`, `/model`
choices persist; switch them once the session is open).

**Common flags** — the TUI's and `minimal run`'s, before the mode word or
after it:

| Flag | Description |
|---|---|
| `--server TARGET` | socket path or gRPC target (default `unix://<data dir>/server.sock`); also taken by `sessions`, `group` and `watch` |
| `--no-autospawn` | never start a server; fail if none is reachable; also taken by `sessions`, `group` and `watch` |
| `--allow-version-mismatch` | connect to a server of a different build instead of refusing; also taken by `watch` |
| `--workdir DIR` | run as if started in `DIR`: the new session's project root (`AGENTS.md` and its trust, `.minimal/`, commands), for a caller that cannot `cd` first; other relative paths (`--server`, `--prompt-file`, `--group NAME@DIR`) stay relative to where `minimal` started; not with `--resume` |
| `--agent PRESET` | agent preset (file stem of `agents/<name>.md`); with `minimal run --resume` it replaces the stored preset, durably -- the way back into a session whose preset was deleted (the TUI refuses it beside `--resume`) |
| `--model P/M` | model as `<provider>/<model>` (overrides preset and settings; as `--agent` beside `--resume`) |

**`minimal run`** runs the prompt until the session is idle (turns woken by
its detached work included) and prints its turns' output, each turn on a line
of its own -- never another client's turn in the session (a `minimal run
--resume` joining it meanwhile), which counts for neither its output nor its
exit code (its last own turn's). A run that fails with nothing in the session
it made (a prompt the input gate refused, an unknown command) removes it
again, saying so on stderr. A prompt starting with `/` runs a command; one
that asks to be confirmed gets its safe answer, as Escape gives in the TUI
(no one is there to confirm; `--dangerously-bypass` takes its first option),
and a command declined so exits 4, cancelled, as an interrupt does. A prompt after `--` is text verbatim, whatever it starts with (`minimal run -- '-v: what does it do?'`). One prompt per run:
quote it. Text streams live on a terminal; on a pipe each response is printed
once complete, so a response retried after a failed request is not printed
twice. Its flags -- each but `--resume` refused on the TUI's line (exit 64,
naming `minimal run`):

| Flag | Description |
|---|---|
| `--prompt-file PATH` | the file's content is the prompt, verbatim (as `minimal run -` reads stdin; not a command, no shell quoting); not with a prompt, and given once. `PATH` is relative to where `minimal` started, as `--server` is, not to `--workdir`. A missing, unreadable or empty file, or one over 8 MiB (the `minimal run -` limit too), exits 64 |
| `--resume SESSION_ID` | continue a stored session instead of creating one; it keeps its project_root, and the preset and model it last ran. On a session another client has open (a TUI watching it, another `minimal run` continuing it), the run attaches to the live session and queues its turn behind any running one (another client's Esc, which takes back that client's own queued messages, leaves it), then reports that turn alone -- its output, exit code and result -- and leaves the session to the other client (`[session <id>, attached]`; jsonl: `"attached": true` on `session_created`). There `--agent`/`--model` switch the session before the turn, and `--group` joins a session in no group; `--max-steps`, `--signals`, `--plugin-option`, `--dangerously-bypass` and a `/command` only apply to a session of the run's own, and are refused (exit 64) |
| `--output-format text\|jsonl\|result` | output format; `result` prints only the turn's structured result (a node preset's `submit_result`) and exits 6 without one, or 2 when it was submitted on the last round the preset's `steps` allow (it may be partial); a node that reports failure (`report_failure`) exits 7 in every format, with the reason on stderr (jsonl: `failure` on `turn_completed`); a result is printed even when a later turn of the run failed |
| `--max-steps N` | at most `N` rounds per turn, replacing the preset's `steps` (applies on `--resume` too, never stored). As with `steps`, the last round is asked for the answer (a cache-safe nudge; one more request with tools off, or only the turn-ending tools, when that round does not end the turn -- docs/CONFIGURATION.md, `steps:`), and a turn that reaches the ceiling exits 2 |
| `--plugin-option PLUGIN.KEY=VALUE` | a per-run option for a plugin that gates requests, e.g. `cost-tracker.max_usd=5` (repeatable; `VALUE` is JSON when it parses, else text; refused unless the plugin takes run options; applies on `--resume` too, never stored, inherited by subagents; outranks the same key from the run's group -- `minimal group create --plugin-option`) |
| `--retention CLASS` | the retention class the new session is kept under: `keep` or a class `settings.json` `sessions.retention_classes` defines; not with `--resume` |
| `--parent ID` / `--no-parent` | the session that launched this run (default: `MINIMAL_SESSION_ID`, which minimal sets for every process a session starts); `--no-parent` ignores the environment. A resume keeps its stored link: `--parent` is refused with `--resume`, while `--no-parent` is accepted there and changes nothing |
| `--group REF` | join a run group: `new:NAME[@DIR]` creates one, `NAME`, `NAME@DIR` or its id joins one (default: `MINIMAL_GROUP_ID`); with `--resume`, the session's own group |
| `--signals LIST` | comma-separated signals to receive |
| `--dangerously-bypass` | auto-approve permission prompts and confirm a `/command` (configured denies still apply) |

A flag value that starts with `-` uses the `--flag=value` form.

A headless run prints the session id it used — `[session <id>]` on stderr in
text mode, a `session_created` line first in `jsonl` — so scripts can chain
turns and open the result in the TUI. A `/command` that needs no session,
run without `--resume`, creates none: its run prints only the
`command_result` line. After it, `jsonl` prints one object per
server event, each with `type` and `session_id`: `text_delta`,
`tool_execution` (with the tool's `input` when it starts, `is_error`/`summary`
when it ends), `usage` per provider round, `session_metadata` (model, preset),
`turn_completed` with the turn's `stop_reason`, token `usage`,
`usage_estimated` and any structured `result`, and `session_launched` /
`session_launch_ended` for a run started under this one (both carry
`launched_session_id`, `launched_by`, `root` and the launch's `generation`,
which rises with each launch -- a continue is one -- and orders a launch's
copies from several streams; the first adds `depth` and `owned`, the second
`stop_reason` and `session_ended`); an owned
run's (a subagent's) own events follow under its `session_id`. An event kind newer than the
client prints as `{"type": "event"}`.

**Stopped by a plugin (exit 8).** A budget reached, a model looping: the
reason is prose on stderr (`error: the turn was stopped by plugin '…': …`),
and a stable code follows on its own line, `[stopped <plugin>.<code>]` (just
`[stopped <plugin>]` when the plugin gave no code). In `jsonl`, the `error`
line and the `turn_completed` line carry the same `"stop_code":
"<plugin>.<code>"` (`"<plugin>"` alone when it gave no code). Scripts match the code, never the prose: the codes are a
contract, listed in docs/CONFIGURATION.md "Plugin stop codes".

```sh
# jq reads the whole stream: a reader that stops early (head -1) makes the run exit 74
id=$(minimal run "refactor the parser" --output-format jsonl | jq -rs '.[0].session_id')
minimal --resume "$id"    # open the session (and its live subagents), watching until you type
minimal watch "$id"       # follow it read-only; Ctrl-C leaves it running
minimal run --resume "$id" "now the tests"   # continue it, even while another client has it open
```

`minimal watch SESSION_ID [--output-format text|jsonl]` (with `--server`,
`--no-autospawn`, `--allow-version-mismatch`) follows a running session as an **observer**: text prints
what the assistant says and each prompt after `> ` -- and on stderr its errors,
`[joined mid-turn: …]` when it joins a turn already running,
`[N turns ran before the watch joined: …]` when it follows a resume whose
turns finished before it caught up, and
`[subagent ID started]` (`[run ID started]` for one it does not own) for each
run under it, which `minimal watch ID` follows in turn -- jsonl every event. It
sends nothing and answers no prompt, never keeps a resume from releasing the
session (it follows the resumed session instead), and exits 0 when the
session ends or on Ctrl-C, which leaves the session running; a session that
is not running exits 69. What a run did before the watch is in its
transcript: `minimal plugin call session-export export '{"session_id": "…",
"format": "text", "tools": "brief", "last": 50}'` prints its newest 50
messages, one line per tool call (session-export's README, "From a shell").
The TUI opens a session another client is driving
the same way: the tab shows `watching` (and `◌` in the tab bar) until your
first message, command or prompt answer, which takes part on the spot.

A grouped run adds `[group <id> <name>]` (jsonl: `group_id`, `group_name` on
`session_created`). Stored sessions and run groups have their own commands,
each a call into the running server (`--server` and `--no-autospawn` go
ahead of `sessions`/`group` or after the command):

```sh
minimal sessions list [--all-dirs] [--json]     # top level; runs fold under their launcher
minimal sessions show "$id"                     # links, retention, last outcome, children
minimal sessions retention "$id" keep           # how long it is kept (a class name)
minimal sessions prune --dry-run                # what retention would purge now
minimal sessions delete "$id" --yes             # with its subagents and launched runs; exit 1 while one is open in a client or still working
g=$(minimal group create --tool review | cut -d' ' -f1)   # prints "<id> <name>"
minimal run "plan it" --group "$g"               # or --group new:NAME to create one
minimal group rename "$g" review-main
minimal group title review-main "Review of main"  # what lists show (the name stays)
minimal group add "$g" "$id"                    # join sessions after the fact
minimal group options review-main cost-tracker.group_max_usd=20  # every member's run inherits it
minimal group finish review-main --status ok --output report.md
```

Sessions expire by their retention class (`settings.json`
`sessions.retention_classes`): the server purges the transcript and keeps a
run record, on its own -- see docs/CONFIGURATION.md "Session retention".

`minimal plugin call <plugin> <method> [<json>]` calls a plugin through the
running server (spawning one if none runs) and prints its answer;
`minimal plugin subscribe ...` prints its pushes as sent (JSON one per line, or
the text a plugin offers). Every command-line mode -- `minimal run`, `watch`,
`sessions`, `group`, `plugin`, `status-bar`, `--help`, `--version` -- exits 74
when stdout refuses a write (closed,
full, a reader gone), whatever else it would have exited with: the caller did
not get the output. The cost of a
`minimal run`, live and final:

```sh
minimal plugin subscribe cost-tracker totals | jq -c --arg id "$id" 'select(.session_id == $id)'
minimal plugin call cost-tracker totals "{\"session_id\": \"$id\"}"
minimal plugin call cost-tracker refresh_rates    # fetch fresh prices now
```

`minimal-server` — the server: `--listen <path>`, `--check` (validate config
and plugins without writing anything, then exit: 0 when they would serve; the
session database is only read, so a live server is no obstacle) and `--version`. Normally spawned for you by the first client
that needs it; it exits on its own a moment after nothing holds it -- no
client attached, no session still working, no background task pending
(`server.idle_grace_ms`, default 1 s) -- and the next client starts a fresh
one. Stored sessions stay resumable across servers. `--migrate-config
[--dry-run]` converts a config dir written for an earlier release (see
docs/CONFIGURATION.md, [Upgrading to 1.2](docs/CONFIGURATION.md#upgrading-to-12)).

## Configuration

Everything lives in one config directory (`$MINIMAL_CONFIG_DIR` →
`$XDG_CONFIG_HOME/minimal` → `$HOME/.config/minimal`), seeded at install time
and never overwritten by seeding afterward (`--target update-config` refreshes
the files you never edited; an install that has to convert an old config
shape does that first, then migrates your files, backing each up; see
BUILD.md).

| File | Status | Purpose |
|---|---|---|
| `settings.json` | required | compaction, tools, project context, logging, session/server lifetimes, run mode and permission advisor |
| `providers.json` | required | LLM backends and models (addressed as `<provider>/<model>`) |
| `hooks.json` | optional | shell-command hooks at named points (veto via exit code 2) |
| `mcps.json` | optional | MCP servers (stdio/http) |
| `cost-rates.json` | optional | cost-tracker's fallback price table |
| `channels.json` | optional | external signal channels |
| `plugins.json` | optional | plugin enable/disable, aliases |
| `plugins.d/<name>.json` | optional | one plugin's own settings, and its `permissions` (the rules for its tools) |
| `agents/*.md` | ≥ 1 required | agent presets (frontmatter + markdown) |
| `prompts/*.md` | optional | system prompt fragments |
| `keybindings.json`, `ui.json`, `themes/` | optional (client) | keymap, status bar, theme |
| `client-plugins.json` | optional (client) | client plugin enable/disable, aliases |
| `client-plugins.d/<name>.json` | optional (client) | one client plugin's own settings |

**Upgrading from 1.1?** Read [Upgrading to 1.2](docs/CONFIGURATION.md#upgrading-to-12)
first: what `minimal-server --migrate-config` converts, and what to change by
hand (`minimal -p` is now `minimal run`).

Full reference — every field, type, default, and allowed value:
**[docs/CONFIGURATION.md](docs/CONFIGURATION.md)** · Copyable example agents,
prompts, skills, and commands: **[examples/](examples/)**.

## Plugins

What ships in the box, every piece of it removable or replaceable:

| | Server plugins |
|---|---|
| Tools | `tools-fs` (read/write/edit), `tools-search` (grep/grep_files/glob), `tools-bash`, `tools-python` (persistent interpreter), `tools-web` (fetch/search; search APIs through `search-searxng`, `search-brave`, `search-ateve`), `tool-ask` (structured questions to the user), `checklist`, `signals-message` (cross-session talk: `message_session`, `search_sessions`), `scheduler` (a prompt back to the session later: once, or on a cron schedule), `mcp` (MCP servers as dynamic tools), `sdk-tools` (tools served by a connected SDK program) |
| Models | `provider-openai`, `provider-anthropic`, `openai-openrouter`, `openai-litellm`, `openai-vllm`, `openai-llamacpp`, `openai-deepseek` (provider-openai's `dialect`s), `metadata-modelsdev` (windows, caps and effort ladders from models.dev), `metadata-huggingface` (local models' effort ladders from their chat templates), `tokens-estimate` (the default token counter: serialized bytes per token; `provider-anthropic` and `provider-openai`'s `llamacpp` dialect also count exactly, opt-in) |
| Agent behavior | `subagents` (`spawn_subagent`: tasks run by child sessions), `skills`, `memory`, `project-context` (AGENTS.md/CLAUDE.md), `permissions-brief` (a session's permission rules in its prompt: all of them under allow-only, what is denied otherwise), `compaction-structured`, `node` (pipeline nodes: JSON input/output contracts for a preset), `repetition-guard` (stops a model stuck repeating itself, in its text or its tool calls), `decision-advisor`\*, `auto-naming`\* |
| Commands | `commands-core` (the built-in `/`-commands), `commands-md` (markdown `/`-commands) |
| Other | `cost-tracker`, `tasks` (the operator's view of background tasks) |

| | Client plugins |
|---|---|
| The TUI itself | `chat-view`, `chat-renderers`, `prompt-editor`, `ui-kit`, `markdown-md4c`, `syntax-grammars`, `tab-bar`, `notice-line`, `session-status`, `consent-prompts` |
| Views and pickers | `tools-panel`, `session-view`, `selection-view`, `config-view`, `theme-view`, `help-view`, `session-export`, `logo` |
| Halves of server plugins | `ask-view`, `checklist-view`, `cost-view`, `mcp-view`, `memory-view`, `tasks-view` |

\* Ships disabled. `decision-advisor` sends tool input to a decision-model
endpoint to auto-answer permission prompts, so enabling it takes three
deliberate edits (see its [README](plugins/server/decision-advisor/README.md)).

Drop your own into `<config>/plugins/` (`<config>/client-plugins/` for the
client), enable/disable any plugin in `plugins.json` (`client-plugins.json`),
configure it in `plugins.d/<name>.json` (`client-plugins.d/<name>.json`), and
rename its tools and commands via `plugins.json`'s `"aliases"` map (a client
plugin's views and status segments via `client-plugins.json`'s) — see **[docs/PLUGINS.md](docs/PLUGINS.md)**; the full
extension surface is in **[docs/EXTENSIBILITY.md](docs/EXTENSIBILITY.md)**.

Markdown-defined `/`-commands: put `.md` files in the project's
`.minimal/commands/` or the config dir's `commands/` — walkthrough in
**[docs/COMMANDS_HOWTO.md](docs/COMMANDS_HOWTO.md)**, reference in
**[docs/CONFIGURATION.md](docs/CONFIGURATION.md)**.

## Development

```sh
make build-tests   # build including test binaries (make build skips them)
make test          # build tests + ctest (Catch2)
make asan          # AddressSanitizer build (dependencies instrumented too)
make tsan          # ThreadSanitizer build
make server-only   # no TUI client
```

## Security and contributing

Report vulnerabilities privately as described in [SECURITY.md](SECURITY.md).
Issues and pull requests are welcome; for anything larger than a small fix,
please open an issue first to discuss the approach. Commits need a DCO
sign-off (`git commit -s`) -- see [CONTRIBUTING.md](CONTRIBUTING.md).
