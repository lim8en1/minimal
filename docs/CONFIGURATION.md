# Configuration reference

Everything minimal reads at startup lives in one config directory, resolved in
this order (both server and client):

1. `$MINIMAL_CONFIG_DIR` — explicit override
2. `$XDG_CONFIG_HOME/minimal`
3. `$HOME/.config/minimal` — default (not the macOS `~/Library` path)

Runtime state (SQLite session store, logs, plugin KV storage) lives in a
separate data dir: `$XDG_DATA_HOME/minimal`, else `$HOME/.local/share/minimal`. So do
stored keys (`secrets.json`, mode 0600 — see [Secrets](#secrets)). The TUI keeps its up-arrow prompt history there too (`prompt_history.json`: the newest 500 submitted lines, at most 1 MiB); delete the file to clear it. And the last agent/model you picked, per project (`last_selection.json`): every new tab starts on it, `--agent`/`--model` outrank it, and a remembered pick that no longer resolves (a preset deleted, a provider removed) is dropped with a one-line notice instead of failing the tab. Picking **default** in the `/model` picker (or `/model default`) returns to `settings.json` `default_model` and is remembered as such; **default** in the `/agent` picker (or `/agent default`) does the same for `default_agent_preset`. The headless client (`minimal run`) never reads it.

The config dir is seeded from `bundled/` at `cmake --install` time (see
BUILD.md); seeding never replaces an existing file. To pick up a newer
release's defaults, run `cmake --build build --target update-config`. It
replaces only the files you never edited and writes `<file>.bundled-new`
beside the ones you did. An install whose config dir needs migrating does
the same itself, then converts the old shapes left in your files, backing
each one up ([Upgrading from 1.2](#upgrading-from-12),
[Upgrading to 1.2](#upgrading-to-12)). Nothing is seeded at server runtime. Copyable example agents, prompts, skills, and commands live in
[examples/](../examples/).

## Upgrading from 1.2

What a 1.2 setup has to act on since the 1.2.0 release. `make install`
migrates the config dir as it does for 1.2 (steps below); by hand it is
`minimal-server --migrate-config --dry-run`, then `minimal-server
--migrate-config`.

| 1.2 | Now | Detail |
|---|---|---|
| a preset's `tools:`, `plugins:` list, `tool_config:`, `tool_sources:` | one `plugins:` map, an entry per plugin: `{enabled_tools, permissions, options}` | [One `plugins:` map per preset](#one-plugins-map-per-preset) |
| `tool_config: {subagents: {allowed: [...]}}` (and the map's first form, `subagents: {options: {allowed: [...]}}`) | `subagents: {permissions: [...]}`: the presets listed are allowed, every other denied -- and a listed one now starts without asking even where `plugins.d/subagents.json` asks or denies | [Spawn targets are permissions](#spawn-targets-are-permissions) |
| `settings.json` `compaction.estimate_zero_usage` | removed: a round the backend reports no usage for is counted by the token counter (`tokens.counter`); `--migrate-config` drops the key and, where it was `false`, says `tokens.counter: ""` is how to count nothing (it does not set it) | [Token counting](#tokens) |
| a blank `prompts/compression-structured.md` turned structured compaction off | set `compaction_strategy` to `summarize` (live from `/config`); a blank file now means a free-text summary | [`compaction.*`](#compaction) |
| the approvals list answered with `a` / `d` / `shift+a` / `shift+d` | digits, as the single permission prompt: `1` allow, `2` deny, `3` allow all, `4` deny all; rebound keys in `keybindings.json` still apply | [keybindings.json](#keybindingsjson) |
| the session store at v18 | the first 1.3 server migrates it to v20 (a paused session's state is kept); a 1.2 server refuses a database a newer one migrated, so copy the data dir's `sessions.db` first if you may go back | -- |
| a command body's `{name}`, `{1}`, `{output:s.f}`, `{x\|json}` | a template: `{{ name }}`, `{{ positional.0 }}`, `{{ output.s.f }}`, `{{ json.x }}`; a name not defined is an error, not literal text | [Command bodies are templates](#command-bodies-are-templates) |
| a command source's `sh: "<script>"`, and `{name}` in a `run:` entry | `run:` only, each entry a template: `run: ["/bin/sh", "-c", "<script reading \"$1\">", "--", "{{ name }}"]`; an entry that renders to `""` is left out, where an unfilled optional's entry was | [Sources are argv templates](#sources-are-argv-templates) |

### One `plugins:` map per preset

A preset names what it takes from each plugin in one place: its tools, its
permissions and its per-preset settings
([agents/](#agents-and-prompts)):

| 1.2 | Now |
|---|---|
| `tools: [read, {write: deny}]` | `tools-fs: {enabled_tools: [read, write], permissions: {write: deny}}` |
| `plugins: [tools-search, {tools-bash: {default: ask}}]` | `tools-search: {}`, `tools-bash: {permissions: {default: ask}}` |
| `tools: ["*"]` | an entry per plugin (`"*"` is gone) |
| `tool_config: {python: {packages: [...]}}` | `tools-python: {options: {packages: [...]}}` (likewise `node` and `memory`; `subagents`' `allowed` is its `permissions`: below) |
| `tool_sources: {mcp: [github]}`, `{sdk: [calc]}` | `mcp: {options: {servers: [github]}}`, `sdk-tools: {options: {toolsets: [calc]}}` |

The old keys, and a `plugins:` list, are load errors naming the new home and
the migration. `--migrate-config` rewrites the config dir's presets, edited
in their text so comments survive (what the text edit cannot carry, a flow
list for one, is written out as YAML, and a lost comment is noted): each `tools:` name goes
to its plugin's `enabled_tools`, its slice to that entry's `permissions`
under the tool's name; `tools: ["*"]` becomes an entry for every plugin that
registers tools, with a note to keep only the ones the agent needs; an entry
made for `tool_config` alone gets `enabled_tools: []`, as `tool_config`
exposed no tool. A tool no loaded or bundled plugin registers, and a tool source
other than `mcp` and `sdk`, are left out; a `tool_config` namespace no plugin
reads becomes an entry of that name; a tool two plugins register goes to the
first -- each with a note. A project's own presets are reported, never
rewritten.

For plugin authors: `Tool::config_namespace()`, `ToolContext::tool_config`
and `ContextRequest::tool_config` are gone. A plugin parses its own entry's
`options` once per preset, in the state binder it registers
(`PresetExtensionRegistry::SetStateBinder`), and reads the object it made --
`ToolContext::preset_state`, `PresetToolContext::preset_state`,
`ContextRequest::preset_state`, `TurnGateRequest::preset_state` -- handed to
it by owner; a `ToolSource` reads its members from its plugin's options
(`MembersFor`). Options given to a loaded plugin that has tools but no
binder and no tool source fail the preset's resolve: nothing would read
them. See [PLUGINS.md](PLUGINS.md#per-preset-configuration).

### Spawn targets are permissions

Which presets a preset may spawn is the `subagents` plugin's permission,
written as a list: `plugins: {subagents: {permissions: [explore,
research]}}` allows those targets and denies every other; `["*"]` allows
every preset (where `plugins.d/subagents.json` does not say otherwise), and
`[]` or `deny` none -- with every target denied, `spawn_subagent` is not
offered. The map form (`{default, targets}`) still works. `--migrate-config`
rewrites 1.2's `tool_config: {subagents: {allowed: [...]}}` and the first
form of the map, `subagents: {options: {allowed: [...]}}`, into the list
(merged into a `permissions` map the entry already had, where a rule for a
target the list left out is dropped -- it never applied), keeping comments;
a project's own presets are reported, not rewritten.

One behaviour change: a target your own preset lists now starts **without
asking** even where `plugins.d/subagents.json` asks for it or denies it --
a trusted preset's rule on a target replaces the operator's, as it does for
every plugin. Before, the allow-list only refused, and the operator's rule
still applied to a listed target. To keep a target asking, write it as a
rule in the preset (`permissions: {default: deny, targets: {general:
ask}}`). A project-local preset's list still only narrows: it denies what it
leaves out and grants nothing.

### Command bodies are templates

A `commands/*.md` body is a template now
([commands/](#commands-custom-slash-commands-commands-md-plugin)); the
placeholder syntax it had is plain text there. `--migrate-config` rewrites
the config dir's command files (the frontmatter byte for byte, each backed
up, each listed as written):

| Before | Now |
|---|---|
| `{args}` | `{{ args }}` |
| `{1}`, `{2}`, ... | `{{ positional.0 }}` while a required argument fills it, else `{{ default(positional.1, "") }}` (a position not typed rendered empty) |
| `{name}` (an argument or a source) | `{{ name }}` |
| `{output:src.field}` | `{{ output.src.field }}` (`at(output.src, "a key")` for a key that is no name) |
| `{x\|json}` | `{{ json.x }}`, `{{ json.positional.0 }}`, `{{ json.output.src.field }}` |

Only what the old body filled in is rewritten: a `{token}` naming nothing
was literal and stays so. A literal `{` that would now open a tag (`{{`,
`{%`, `{#`) becomes `{{ "{" }}`, so the rewritten file renders the prompt
the old one did, but for a JSON field holding `null`, which the old syntax
wrote as `null` and a template as nothing. A body with
no old placeholder outside template tags that compiles is taken as a
template already and left alone; one that does not compile is reported. A
declared name a template cannot read (`output`, `json`, `positional`, `a.b`,
`1`) is reported: rename it by hand. A project's `.minimal/commands/` files
are reported, never rewritten.

### Sources are argv templates

A command's source is `run:` alone, each argv entry a template in the
body's syntax ([commands/](#commands-custom-slash-commands-commands-md-plugin));
`sh:` refuses the file. `--migrate-config` rewrites the config dir's
command files, editing the frontmatter in its text (its comments stay;
where the edit cannot be made, a YAML block scalar for one, the frontmatter
is written out and a lost comment noted), each backed up and listed:

| Before | Now |
|---|---|
| `{name}`, `{args}`, `{1}`, `{output:src.field}` in a `run:` entry | `{{ name }}`, `{{ args }}`, `{{ positional.0 }}` (past the required arguments `{{ default(positional.1, "") }}`), `{{ output.src.field }}` -- as in the body, where an entry saw only the sources before its own |
| an entry naming an unfilled optional was left out | `"{% if o != \"\" %}--n={{ o }}{% endif %}"`: an entry that renders to `""` is left out (an entry of `{o}` alone becomes `"{{ o }}"`) |
| `sh: "<script>"` | `run: ["/bin/sh", "-c", "<script>", "--", "{{ a }}", ...]`, each `{a}` in the script a `"$N"` reference written for where it sits -- `"$1"` bare, `$1` inside `"..."`, a heredoc body and `$((...))`, `'"$1"'` inside `'...'` -- and the values after `--` (no `--` for a script that names none), those never empty first; an empty script is `:` |

Text the old syntax left literal stays so: a `{token}` naming nothing (a
later source, a field not declared), a comment, and a `{` that would now
open a tag (`{{ "{" }}`, as in a body; so `${#v}` in a script becomes
`${{ "{" }}#v}`, which renders as written). A file whose sources hold no
`sh:` and no old placeholder outside template tags is left alone (an entry
that does not compile is reported), so a second run changes nothing. In one
that does, an entry written as a template already -- it compiles, holds a
`{{ }}` or `{% %}` tag and no old placeholder -- keeps its tags. What the new
rules cannot keep is noted per file:

- an entry that may fill in nothing -- `""` itself, or nothing but
  placeholders that may be empty (a position past the required ones,
  `{args}`, a source's output or field) -- passed an empty argument; now it
  is left out;
- an entry kept as written as a template already passed its text before;
- a script naming an optional ran nothing when it was not given; now it
  runs with that value empty;
- with two or more values that may be empty, an empty one moves the values
  after it down a parameter;
- a placeholder in a quoted heredoc body (`<<'...'`) refused the script; it
  is now the text itself;
- a script reading or setting its own positional parameters (`$1`, `$@`,
  `$#`, `shift`, `set --`) reads them in the new order, and `$0` is `--`.

A project's `.minimal/commands/` files are reported, never rewritten.

## Upgrading to 1.2

Every change a 1.1 setup has to act on, in one place. Most are config moves
that `minimal-server --migrate-config` converts; the rest -- the command line,
scripts, edited copies of bundled files -- are listed with what to do by
hand. The sections below this list hold the detail.

**Steps, in this order:**

1. `make install`. Once the new binaries are in place, the install asks
   `minimal-server --migrate-config --dry-run` whether the config dir needs
   converting. When it does, the install first refreshes the bundled files
   you never edited (what `update-config` does: an edited one that 1.2
   changed gets `<file>.bundled-new` beside it), then runs the migration, as
   the config dir's owner, on what remains -- your own files. A config with
   nothing to convert is left as it is.

   For any other config dir (`MINIMAL_CONFIG_DIR`, another account's), run
   the same steps by hand, in the same order:

   ```sh
   cmake --build build --target update-config   # the bundled files you never edited
   minimal-server --migrate-config --dry-run      # what would change
   minimal-server --migrate-config                # rewrite; a rewritten file is backed up as <file>.pre-migrate
   ```

   The refresh comes first because the migration rewrites old shapes
   wherever it finds them, bundled presets included: a bundled file it
   rewrote no longer matches its recorded hash, so `update-config` could
   then only offer `<file>.bundled-new` beside it, and an unedited 1.1
   preset (`review-lead` in particular, below) would keep its old rules.

   A renamed file (`session-titler.json`, a `client-plugins.d` file) is
   moved, not copied, and opencode's command files are written into
   `commands/` beside the originals.

   A project's own files (`.minimal/agents/`, `.minimal/commands/`) are
   reported, never rewritten: run the migration from inside the project to
   list them, with what to write instead.
2. `minimal-server --check` loads the result without serving: it exits 0
   when the server would start, and names what still stops it.
3. The first 1.2 server migrates the session database (store v18). A 1.1
   server refuses a database a newer one migrated, so copy the data dir's
   `sessions.db` first if you may go back.

**What `--migrate-config` converts:**

| 1.1 | 1.2 | Detail |
|---|---|---|
| `settings.json` `memory` section; `memory.scrollback_page_size` | `compaction`; `sessions.scrollback_page_size` | [Settings sections](#settings-sections) |
| `settings.json` `context_contributors.disabled` | removed: disable the plugin (core's sections are not optional) | [Settings sections](#settings-sections) |
| `settings.json` `small_model` | `compaction.compaction_model` | [`compaction.*`](#compaction) |
| `server.idle_shutdown_seconds` | `server.idle_grace_ms`: a chosen value as the same span, the old default (`5`) as the new one (`1000`), `0` as `0` (never exit) | [`sessions.*` and `server.*`](#sessions-and-server) |
| `server.discovery_warmup_timeout_seconds` | removed; its `0` becomes `server.discovery_warmup: false` | [`sessions.*` and `server.*`](#sessions-and-server) |
| `settings.json` `max_concurrent_subagents`, `default_subagent_model` | `plugins.d/subagents.json` `max_concurrent`, `default_model`; a limit of `0` becomes the `subagents` plugin disabled | [Subagents moved into a plugin](#subagents-moved-into-a-plugin) |
| a preset's `allowed_subagents:` | `plugins: {subagents: {permissions: [...]}}` (1.2 wrote `tool_config: {subagents: {allowed: [...]}}`) | [Subagents moved into a plugin](#subagents-moved-into-a-plugin) |
| a rule on `spawn_subagent` by name | the `subagents` slice's spawn default | [Subagents moved into a plugin](#subagents-moved-into-a-plugin) |
| hooks.json `core.subagent_started` / `core.subagent_completed` | `subagents.started` / `subagents.completed` | [hooks.json](#hooksjson) |
| the `session-titler` plugin (`plugins.d/session-titler.json`, its `plugins.json` entry) | `auto-naming`, `enabled` kept | [Renamed plugins](#renamed-plugins) |
| `checklist`, `wait_tasks`, `python_output`, `python_interrupt`, `grep` in a preset's `tools:` list or a plugins.d `"permissions"` rule | the tools that took over their operations (a preset listing `grep`, `wait_tasks`, `python_output` or `python_interrupt` alone, or a rule on one, is only told of its new sibling) | [Split tools and the tool timeouts](#split-tools-and-the-tool-timeouts) |
| `tools-bash.json` `timeout_s`, `max_timeout_s`, `background_max_timeout_s`; `tools-python.json` `sync_wait_ceiling_s`, `background_max_runtime_s` | removed; core's `tools.auto_detach_s` and `tools.max_runtime_s` replace them | [Split tools and the tool timeouts](#split-tools-and-the-tool-timeouts) |
| `plugins.d/memory.json` `writes_prompt` | removed; the answer it gave `memory_save` / `memory_forget` is kept as their `"permissions"` | [The memory plugin's writes_prompt](#the-memory-plugins-writes_prompt) |
| providers.json `openrouter_app_id`, `model_info`, `max_tokens_field`; an `openrouter.ai` entry; OpenRouter-only `parameters` on another `openai` entry | a `dialect` (`openrouter`, `litellm`) and `options`; the parameters dropped -- except `cache_control: true`, which is refused for you to resolve (the file is left unchanged) | [Per provider](#per-provider) |
| `tools-web.json` search without `search.backend`; `search.auth` | `"search.backend": "searxng"`; `search.options.auth` | [Per-plugin tool settings](#per-plugin-tool-settings-pluginsdnamejson) |
| an opencode setup: opencode-shaped providers.json entries, `secret:opencode-compat:<name>`, a preset's top-level `temperature` / `top_p` / `reasoningEffort`, `$ARGUMENTS`-style commands, `.opencode/commands/` in the config dir | core's shapes (`parameters:`, `{args}`, `secret:<name>`); the `opencode-compat` plugin is gone | [Coming from opencode](#coming-from-opencode) |
| keybindings.json `group.next` / `group.previous`; `tab.filter_group` / `tab.filter_agents` | `member.next` / `member.previous` (a key you chose kept; one on its 1.1 default takes the 1.2 default, as does `turn.background`'s `alt+b` in the same file); the filters removed | [Tabs per unit of work](#tabs-per-unit-of-work-keybindingsjson) |
| `client-plugins.d/<module>.json` (`minimal_chat_view.json`) | `client-plugins.d/<plugin>.json` (`chat-view.json`), never over an existing file | [File inventory](#file-inventory) |

A config from before 1.1 (a `permissions.json`, presets with
`allowed_tools` / `permission_mode`) converts in the same run: see
[Upgrading from `permissions.json`](#upgrading-from-permissionsjson).

After 1.2, the same run replaces `decision-advisor.json`'s single
allow/deny/review rubric (`questions`, the `min_probability_*` floors,
`min_margin`, `deny_message`) with the hazard questions, when the rubric is
as shipped; a floor or deny text you changed is dropped with a note. An
edited rubric, or a `questions` in `plugins.d/decision-advisor.json`, is
reported and left as it is: move what it asks into `hazards` and
`asked_for` by hand ([its README](../plugins/server/decision-advisor/README.md#configuration)).

**What to change by hand:**

- **The command line: `minimal run` replaces `-p`.** Scripts and launch rules
  need the `run` word -- [The command line](#the-command-line-minimal-run).
  `--list-sessions` is gone too: `minimal sessions list [--all-dirs] [--json]`.
- **The `peek` plugin is removed** (core's `minimal watch` does its job):
  `minimal plugin subscribe peek watch '{"session_id": …}'` becomes
  `minimal watch ID [--output-format text|jsonl]`, which follows the session
  until it ends. For a run's tail after the fact, export part of it:
  `minimal plugin call session-export export '{"session_id": "…", "tools":
  "brief", "last": 50}'`. A `plugins.json` entry for peek is dropped at the
  next start, as for any bundled plugin a release no longer ships.
- **`review-lead` copies.** The bundled `review-lead` preset's bash rule
  allows `minimal run --agent review-node --prompt-file …`; 1.1's allowed
  `minimal --agent review-node *`, which no longer launches a run.
  The install replaces an unedited copy (step 1). An edited one, a
  project-local copy, or a preset of your own that launches runs needs the
  `run` word added to its allow rule by hand.
- **Project presets** (`.minimal/agents/`) are never rewritten: they are the
  project's files, shared with whoever checks it out. The migration, run
  inside the project, reports each one to edit. One naming a split tool
  (`checklist`, `grep`, ...) in `tools:` is listed with the exact tools to
  write; until you do, `checklist` names no tool, and a split that kept its
  name (`grep`) lacks the operations its new sibling took over
  ([Split tools](#split-tools-and-the-tool-timeouts)). One with
  `allowed_subagents:` fails to load: write `plugins: {subagents:
  {permissions: [...]}}`. hooks.json `filter: {"tool_name": ...}` naming a split
  tool is not rewritten either.
- **Prompts and skills of your own** that tell a model how to call a tool:
  `spawn_subagent` takes `agent_preset` (required) and `task` -- a node
  preset's JSON input goes in `task`, and `input` is refused as an unknown
  field; bash's background mode is `detach` (`run_in_background` is gone).
  Every bundled tool refuses an argument it does not declare.
- **`cost-rates.json` entries need `"platform"`.** cost-tracker prices a turn
  by the provider that served it, and a `cost-rates.json` entry prices only
  calls to its platform's own API. A 1.1 copy has no `platform` on any entry
  and prices no new turn: `update-config` replaces an unedited copy, an edited
  one gets `cost-rates.json.bundled-new` to merge
  ([Which prices cost tracking uses](#which-prices-cost-tracking-uses)).
- **`secret:<plugin>:NAME` references are refused** (no plugin serves secrets
  any more): store the key with `/secret set` and write `secret:NAME`
  ([Secrets](#secrets)). `--migrate-config` rewrites only the
  `secret:opencode-compat:` form.
- **Project commands** are read only from `.minimal/commands/`: a project's
  `.opencode/commands/` is no longer read, so move its files there
  ([commands/](#commands-custom-slash-commands-commands-md-plugin)).
- **Command files with a frontmatter key commands-md does not read** no
  longer load (it used to ignore them): Claude Code's `allowed-tools`,
  `argument-hint` or `disable-model-invocation`, opencode's `subtask: false`,
  a typo. `--migrate-config` lists each file and key with what to write
  instead, and rewrites none of them: delete the key, or declare arguments
  with `args:`/`optional:`
  ([commands/](#commands-custom-slash-commands-commands-md-plugin)).
- **Themes.** `moss` and `slate` were retuned for transparent **dark**
  terminals and no longer aim to read on a light backdrop; use `light` or a
  `-light` theme there ([themes](#themesnamejson)). `update-config`
  replaces unedited copies; an edited one keeps its old colors, with the new
  file beside it as `.bundled-new`.
- **Keybindings.** The default global keys moved off the prompt's
  word-editing keys: `turn.background` is `ctrl+alt+b` (was `alt+b`),
  `member.previous` / `member.next` are `alt+,` / `alt+.` (`group.*` was
  `alt+left` / `alt+right`), and `chat.scroll_up` / `chat.scroll_down` are
  `alt+shift+k` / `alt+shift+j` (`ctrl+alt+j` sends the bytes of an `alt+enter`). An
  unedited 1.1 `keybindings.json` is replaced by the install (step 1). In an
  edited one, the migration moves a line still on its 1.1 default to the 1.2
  default -- the renamed `member.*` lines, and `turn.background` in a file
  that still names a removed action, as a 1.1 file does -- and keeps
  a key you chose, saying so when it is word motion or another action's key
  too ([Tabs per unit of work](#tabs-per-unit-of-work-keybindingsjson)).
- **The default preset** in the bundled `settings.json` is `helper` (it was
  `build`); `update-config` replaces an unedited copy.

**For scripts and API clients:**

- jsonl: the `subagent_started` line is replaced by `session_launched` and
  `session_launch_ended` (`launched_session_id`, `launched_by`, `root`,
  `depth`, ...), sent to every live session above the run in its unit.
- Hook payloads: `core.user_prompt_submit`, `core.session_created` and
  `core.session_ended` carry `launched_by_session_id` and `depth` instead of
  `parent_session_id` ([hooks.json](#hooksjson)). `subagents.started` keeps
  a `parent_session_id` of its own: the session that owns the task.
- gRPC: `SessionSummary.parent_session_id` and
  `ListSessionsRequest.include_subagents` are removed (a child is a launched
  run: `root_session_id` and `depth`; children list like any run, and
  `roots_only` folds them); the `subagent_started` event is replaced by
  `session_launched`; `ThinkingBlock` loses `signature` / `data` and gains
  `redacted`; `CommandInfo.read_only` is `runs_beside_turn`.
- A headless run never fetches model lists: a `--model` the saved list does
  not hold is sent as written, and a backend that rejects it fails the run as
  a model error (exit 3). A model with no saved entry and no
  `context_window_tokens` runs without a window, so it never auto-compacts.
- `minimal-server --dry-run` without `--migrate-config` is a usage error.

**For plugin authors** (plugins are rebuilt with each release anyway):
`Command::ReadOnly()` is `RunsBesideTurn()`; core's spawn tool is the
`subagents` plugin, over `core.child_sessions`; the AuthProvider seam, the
secret-source seam (`secret:<plugin>:NAME`) and `Tool::rule_key_for` are
removed; `plugin_abi.h` carries only the ABI (`plugin_context.hpp`,
`plugin_endpoint.hpp` and each registry's own header hold the rest); SDK
headers forward-declare the wire types (`minimal/v1/fwd.hpp`), so a plugin
that reads or builds one includes the generated header.

**Behaviour you may notice** (no action needed): `bash` and `python_exec`
have no default kill deadline -- a call still running after
`tools.auto_detach_s` (2 min) carries on as a background task; a subagent
runs under its own preset's rules, and spawning is a permission per target
preset; the bundled read-only presets refuse reads outside the project (the temp,
skill and memory directories excepted); a
permission granted for a run covers every session in it; the TUI opens one
tab per unit of work.

### The command line: `minimal run`

The command line is split by mode: bare `minimal` is the TUI, `minimal run` a
headless run, `minimal watch` an observer. The `-p`/`--print` flag is gone,
with no alias: it is an unknown flag (exit 64). The command line is not
config, so `minimal-server --migrate-config` changes nothing here; update
scripts and launch rules by hand:

| Before | Now |
|---|---|
| `minimal -p "task"` | `minimal run "task"` |
| `minimal -p -` | `minimal run -` |
| `minimal --print=TEXT` (text as given: `-x`, `/x`, `-`) | `minimal run -- TEXT` |
| `minimal --prompt-file F` (implied headless) | `minimal run --prompt-file F` |
| `minimal --resume ID -p "next"` | `minimal run --resume ID "next"` |
| `minimal --resume ID` (the TUI) | unchanged |

The run-only flags -- `--prompt-file`, `--output-format`, `--max-steps`,
`--plugin-option`, `--retention`, `--group`, `--parent`, `--no-parent`,
`--signals`, `--dangerously-bypass` -- are refused on the TUI's line, naming
`minimal run`, where some used to be ignored. `--server`,
`--no-autospawn`, `--allow-version-mismatch`, `--workdir`, `--agent` and
`--model` go before `run` or after it. Exit codes, jsonl output and stop
codes are unchanged.

A bash allow rule that names the old shape no longer matches a launch:
see the `review-lead` copies above.

### Subagents moved into a plugin

`--migrate-config` moves what subagent spawning took from core into the
`subagents` plugin (each file backed up as `<file>.pre-migrate`):
settings.json's `max_concurrent_subagents` and `default_subagent_model`
become `plugins.d/subagents.json`'s `max_concurrent` and `default_model` (a
limit of `0` becomes `"enabled": false` for `subagents.so` in
`plugins.json`); a preset's `allowed_subagents: [...]` becomes the
`subagents` entry's `permissions: [...]`; a rule written for
`spawn_subagent` by name (permissions.json's `per_tool_overrides`, a
preset's `overrides`) becomes the `subagents` slice's spawn default -- a
category rule that happened to cover it is not carried over; hooks.json's
`core.subagent_started` / `core.subagent_completed` become
`subagents.started` / `subagents.completed`. A project's own presets are
reported, never rewritten. The `/subagent-model` choice a session held is
not carried over: it lives in the plugin's storage now, so set it again.

### The memory plugin's `writes_prompt`

The memory plugin's `writes_prompt` setting is gone: `memory_save` and
`memory_forget` are allowed by default, and a `plugins.d/memory.json` that
still sets the key is refused with an error naming it (the plugin stays off
on every start until the key is gone). Delete the key, and set
`"permissions": {"memory_save": "ask", "memory_forget": "ask"}` in the same
file to keep them gated. The migration drops the key and keeps the old
answer for both tools in `plugins.d/memory.json`:

- with `writes_prompt: false`, the answer `permissions.json`'s `read_only`
  gave them (allowed, unless it said otherwise);
- otherwise (`true`, or the key absent: it defaulted to `true`), the answer
  `file_write` gave them — ask, unless `permissions.json` said otherwise — on
  any config the migration recognises as old: one with a `permissions.json`,
  one whose `memory.json` still sets the key, or one an earlier run migrated
  (it left `*.pre-migrate` backups). A `memory.json` that already rules on
  either tool keeps its rule. Set them to `"allow"` to drop the prompt.

### Renamed plugins

1.2 renamed the bundled `session-titler` plugin `auto-naming` (it now titles
run groups too). The old name is not accepted. `--migrate-config` -- which
`cmake --install` runs when a config dir still has either of these -- renames
`plugins.d/session-titler.json` to `plugins.d/auto-naming.json` (refused,
both left as they are, when the new file exists too) and the
`session-titler.so`/`.dylib` entry in `plugins.json` to `auto-naming`,
keeping `enabled` (where a server already listed `auto-naming`, the old
entry's `enabled` moves onto it). Started before migrating, the server drops
the old entry as a plugin no longer shipped and lists `auto-naming` disabled,
as a new plugin; turn it back on in `/config` or `plugins.json`, and run the
migration for the settings file.

### Settings sections

1.2 renamed the `settings.json` section `memory` to `compaction` -- it holds
the compaction settings, and the agent's memory is a plugin's -- and moved
its `scrollback_page_size`, which pages stored transcripts and the session
list, to `sessions`. It also removed `context_contributors.disabled`: a
plugin's context sections are turned off by disabling the plugin, and core's
are not optional. The server refuses a `settings.json` with either, naming
the migration. `--migrate-config` -- which `cmake --install` runs when
`settings.json` still has either -- renames the section in its place, with
its comments and key order (into a `compaction` or `sessions` section the
file already has, when it has one; a key both hold must hold the same value
there, else the file is refused and left as it is, a comment excepted: the
new section's stays). It drops `disabled` and reports what it held: the
plugins it named, `core` (not optional), anything that was no plugin name.
It does not disable a plugin: to keep a plugin's sections out, disable that
plugin, which turns off the rest of it too. A `context_contributors` section
left with nothing but comments is dropped, comments included.

### Split tools and the tool timeouts

1.2 gave every bundled tool one operation: `checklist` became
`checklist_set`, `checklist_update` and `checklist_view`; `wait_tasks`
gained `wait_task`, `python_output` `python_tasks`, `python_interrupt`
`python_restart`, and `grep` `grep_files`. A 1.2 preset's `tools:` entry
naming `checklist` named no tool (a startup warning), and a `"permissions"`
rule on it is refused. `--migrate-config` lists the new names in place of
`checklist` in a preset's `tools:` list, edited in its text so its comments
survive (one carrying permissions there is reported, for you to move). A
split that kept its name (`grep`, `wait_tasks`, `python_output`,
`python_interrupt`) is left as listed: a preset naming it alone may be one
that wants only that half, so the migration only reports the sibling you may
add (`grep_files` beside `grep`), on every run until the list names it, and
never adds it. A plugins.d `"permissions"` rule follows the same split: one
on `checklist` is moved to each of its new tools, one on a kept name stays on
that name alone, and the migration reports the sibling (`grep_files`) on
every run until the file gives it a rule of its own -- it is never copied, so
a sibling rule you delete stays deleted.

The tool timeouts moved to core: `tools-bash.json`'s `timeout_s`,
`max_timeout_s` and `background_max_timeout_s` and `tools-python.json`'s
`sync_wait_ceiling_s` and `background_max_runtime_s` are unknown fields
(the plugin fails to load, and a bundled plugin that fails to load stops
the server's start). `--migrate-config` removes them; the settings
that replaced them are `tools.auto_detach_s` and `tools.max_runtime_s`.
`cmake --install` runs it when a plugins.d file still holds one of those
timeouts or a rule on `checklist`.

### Tabs per unit of work (keybindings.json)

1.2's TUI opens one tab per unit of work (a session and its runs, or a run
group) instead of one per session, so the flat tab list's actions went:
`group.next` / `group.previous` and `tab.filter_group` /
`tab.filter_agents` do nothing (startup names each). `--migrate-config`
renames the first two to `member.next` / `member.previous` (a file that
already binds the new name keeps that one), and removes the filters,
freeing their keys. A key you chose is kept; one still on its 1.1 default
(`alt+left` / `alt+right`, the prompt's word motion) becomes the 1.2 default
(`alt+,` / `alt+.`), and so does `turn.background`'s `alt+b` in the same
file (`ctrl+alt+b`). A key this step sets that the file gives another action
too, or that is word motion, is reported for you to rebind.

## File inventory

| Path | Process | Status | If missing / malformed |
|---|---|---|---|
| `settings.json` | server | **required** | missing or malformed → **fatal** |
| `providers.json` | server | **required** | malformed → **fatal**; `{}` is valid but "no usable model" is fatal |
| `hooks.json` | server | optional | missing → no hooks; empty file treated as absent; malformed → **fatal** |
| `mcps.json` | server (`mcp` plugin) | optional | read by the `mcp` plugin; missing → no MCP; an invalid entry (unknown field included) → warning naming it, that server is skipped, the others load |
| `channels.json` | server (`mcp` plugin) | optional | same degrade-to-warning behavior as `mcps.json` |
| `plugins.json` | server | optional | malformed, or any entry invalid → **fatal**, no plugin loads and the file is not rewritten (see docs/PLUGINS.md). Top-level `retire_missing_bundled` (bool, written as `true` unless set): `false` keeps the entries of bundled plugins this build does not ship — for several builds sharing one config dir; any other value is invalid |
| `plugins.d/<name>.json` | server | optional | one per plugin: that plugin's own settings (its README documents them), plus an optional `permissions` member — changed defaults for the plugin's tools' permissions, rarely needed ([Permissions](#permissions)); read only for enabled plugins; missing → defaults; not a JSON object, an unknown field or a bad value → that plugin does not load (named field), which for a bundled plugin is **fatal** at startup (a plugin that degrades on its own stays off instead: `memory` on a setting its own parser refuses, such as `writes_prompt`) -- in a plugin that takes no settings (checklist, tool-ask, ...), any key but `permissions` and `//` comments is an unknown field; a malformed `permissions` member → an error naming the key, and no preset resolves until it is fixed |
| `agents/<name>.md` | server | **at least one required** | none resolvable → **fatal** |
| `prompts/<name>.md` | server | optional | missing `prompts/compression.md` → warning |
| `skills/<name>/SKILL.md` | server (`skills` plugin) | optional | a skill that fails to load is listed with its reason and refused by the `skill` tool; the others load. Bundled: `prompt-writing-and-qa`; `minimal-headless` and `minimal-headless-node` (running other minimal agents with `minimal run`; granted to `build`, `helper`, `general` and `review-lead`) |
| `cost-rates.json` | server | optional | cost-tracker's fallback price table; each entry names the `platform` whose own API it prices (cost-tracker README, "Pricing"); an entry without one -- a copy seeded before entries had one -- prices no new turn: add it, or take the new file with `update-config` |
| `decision-advisor.json` | server (`decision-advisor` plugin) | required when the plugin is enabled | every advisor default: backend profiles, retry, bands, the hazard questions and which ask cause asks which, `never_auto_allow_outside_writes` (opt-in: no write outside the project is auto-allowed); missing, unknown key or bad value → the plugin does not load (named field) |
| `plugins/` (dir) | server | optional | user plugins scanned here (docs/PLUGINS.md) |
| `client-plugins.json` | client | optional | malformed or an invalid entry → warning; the file is not rewritten, and a plugin whose entry is invalid stays as the entry said (`enabled`, when that much reads) or off -- never back on by default. `retire_missing_bundled` as in `plugins.json` |
| `client-plugins.d/<name>.json` | client | optional | one per client plugin, the same rules as `plugins.d/` (a bad file → that plugin does not load, with a warning), except that a client plugin declares no schema, so the file of one that takes no settings is not checked |
| `client-plugins/` (dir) | client | optional | user client plugins scanned here |
| `keybindings.json` | client | optional | missing → built-in defaults; malformed → load fails (named path) |
| `ui.json` | client | optional | malformed → warning + all defaults; a bad or unknown field → warning, that field keeps its default |
| `themes/<name>.json` | client | optional | unknown theme name → terminal defaults + warning |

Startup errors are gathered by a sanity check: **fatal** problems abort the
server; **warnings** are logged and startup continues.

**Every config file is strict.** An unknown field, a wrong-typed value, a
fractional number where an integer belongs, or an out-of-range value is an
error naming the file and the full path to the field:

```
settings.json: compaction.auto_compact: must be true or false, got "yes"
providers.json: providers.local.models.qwen4.max_tokens: must be an integer, got 4096.5
plugins.d/tools-bash.json: timeout_ms: unknown field (known: inherit_env, ...)
```

Nothing falls back to a default silently. This covers the server files,
every plugin's own `plugins.d/<name>.json`, `secrets.json`, agent
preset frontmatter, and (as warnings) the client files. Keys starting with
`//` are comments, in every JSON file. A preset's frontmatter is YAML, whose
comments start with `#`: a `//` key there is an error
([agents/](#agents-and-prompts)).

---

## settings.json

The seeded file (`bundled/settings.json`); every other key is at its default:

```json
{
  "default_agent_preset": "helper",

  "background_wake": true,
  "pause_auto_resume_on_submit": true,

  "compaction": {
    "auto_compact": true,
    "context_compaction_trigger": { "percent": 80 },
    "compaction_replace_percent": 80,
    "compaction_strategy": "structured"
  },

  "sessions": {
    "scrollback_page_size": 100
  },

  "tools": {
    "auto_detach_s": 120,
    "max_runtime_s": 172800
  },

  "tools_view": {
    "stdout_buffer_lines": 100
  },

  "logging": {
    "level": "info",
    "max_size_mb": 10,
    "max_files": 5
  }
}
```

### Top level

| Field | Type | Default | Notes |
|---|---|---|---|
| `default_agent_preset` | string | `""` | file stem of an `agents/<name>.md` preset a new session starts with when none is chosen. Unset or unresolvable (a warning): the only preset there is, else the TUI asks on the first message (picker; remembered per project) and headless needs `--agent`. **Live** from `/config` (below) |
| `default_model` | string | `""` | `"<provider>/<model>"` (see providers.json) — the model a session runs on when none is chosen. Unset or unresolvable (a warning): the only configured model (static or discovered; its effort variants count once), else the TUI asks on the first message (picker; remembered per project) and headless needs `--model`. A model under a `discover: true` entry warns as unverifiable. **Live** from `/config` (below) |
| `fallback_models` | string list | `[]` | `"<provider>/<model>"` entries, at most 8: the models a turn moves to, in order, when its model is unavailable -- see [Model fallback](#model-fallback). An agent preset's own `fallback_models:` replaces the list for that agent. An entry that does not resolve, or names `default_model`, warns at startup. **Live** from `/config` (below) |
| `background_wake` | bool | `true` | when a background result (detached bash, async python, a non-blocking subagent) lands on an idle session, run a turn for it at once; `false` holds it for the next user turn. If that turn fails on a transient provider error (retries exhausted), the session wakes again for the results it left unanswered, at most twice in a row. A result the model took with `wait_tasks` or `wait_task` is not delivered again and wakes nothing |
| `pause_auto_resume_on_submit` | bool | `true` | a user turn submitted while the session is paused clears the pause instead of waiting for an explicit resume. A pause outlives its session: one closed while paused (the server exits or stops, the reaper or a client closes it) reopens paused. When its last turn had stopped at the pause, `/resume` continues it -- after the reopen under the session's own preset and model, not a per-turn `--agent` or `--model` the paused turn ran under; a tool call the close cut short is not run again, and the next message picks up from there. What arrives while paused (a scheduled prompt, a signal, a background result) is written into the transcript, not answered yet, and the resume answers it (a background result only with `background_wake` on, as it would wake an idle session); so a paused session does not keep the server up -- except, with this set to `false`, for a message it holds until the resume |
| `session_db_path` | string | `""` | empty → resolved under the data dir |

**Changing the defaults while the server runs.** Open `/config`, pick
`settings.json` (a *Core* row), and set `default_agent_preset` or
`default_model` (a model chooser) -- or from a shell, `minimal plugin set
settings.json default_model <provider>/<model>`. The running server takes
them at once and writes them to `settings.json`, even while another change
to the file waits for a restart. Every session started from then on -- a new
tab, a headless `minimal run`, `/model default` -- uses the new default;
sessions already running keep theirs. `fallback_models` is live the same way,
and reaches running sessions too: a session reads the list when a turn falls
back, so a long-lived one (a scheduled session) takes the edit at its next
fallback. A pick you made in the TUI is
remembered (`last_selection.json`: per project, and as the last pick for a
project with none of its own) and still comes first for a new tab: picking
**default** in the `/model` picker (or `/model default`) returns to
following `default_model`, and **default** in the `/agent` picker (or
`/agent default`) to following `default_agent_preset`. Either is remembered
as "the default", so a new tab then starts on the default as it is at that
moment. On a running session, `/agent default` switches to the current
default preset (`default` there always means the default; a preset named
`default` is picked from the picker). An edit made to `settings.json` by
hand waits for a restart.

`max_concurrent_subagents` and `default_subagent_model` moved to the
`subagents` plugin's own file ([`plugins.d/subagents.json`](#per-plugin-tool-settings-pluginsdnamejson)):
a settings.json still naming them fails to load, naming the new key and
`minimal-server --migrate-config`, which moves them.

### `compaction.*`

When and how a session's history is compacted. Was `memory` (see
[Settings sections](#settings-sections)).

| Field | Type | Default | Notes |
|---|---|---|---|
| `auto_compact` | bool | `true` | |
| `context_compaction_trigger` | object | absent = **never** (auto-compaction then never fires; the bundled file sets `percent: 80`) | **exactly one** of `percent` (1–100), `tokens` (> 0), `buffer_tokens` (> 0) |
| `compaction_keep_recent_tokens` | int | `0` | absolute keep-verbatim budget (counted tokens, newest first); when > 0 it overrides `compaction_replace_percent`. Keep it well below the trigger. With no token counter (see [`tokens.*`](#tokens)) the budget keeps the last turn |
| `compaction_replace_percent` | int | `80` | 1–100. Share of the working history (by counted tokens, oldest first) that a compaction **replaces** with the summary; the rest stays verbatim after it. The summarizer always reads the **whole** history — its request is the session's own system prompt, tools and messages plus one appended instruction, so a provider with prefix caching serves it from cache. `100` replaces everything but the newest message. On the Anthropic provider, thinking blocks in the kept part are dropped from the working set (newer Claude models reject replaying thinking after the preceding context changed); on chat-completions backends the kept part's reasoning stays and is sent back to the model that wrote it (provider-openai's `options.reasoning_replay`), as DeepSeek's tool use requires: the plain protocol does not tie reasoning to the context it was written against |
| `compaction_strategy` | string | `"summarize"` (seeded: `"structured"`) | name of a registered strategy (core built-in `summarize`, or plugin-registered — `structured` is the `compaction-structured` plugin). **Live from `/config`**: new sessions (tabs, resumes, subagents) use it at once, a running session after its `/reload` (the strategy's tools are part of every request, so switching mid-session would re-send the context uncached); `/config` refuses changing it to a name no loaded plugin registered, listing the ones that are (the file stays saved; a restart warns and falls back). Unknown name at startup → warning, falls back to `summarize`. An agent preset's `compaction_strategy:` frontmatter overrides this per agent. `structured` asks the model to call the `record_summary` tool, which is therefore declared on every request of a session compacting with it (the built-in is names and types only, ~190 tokens, strict; its schema and rendering are the prompt file's, below; `summarize` sessions do not carry it; the field guidance is sent with the compaction instruction; a stray call outside compaction is a no-op); a model that answers in text instead degrades to the free-text summary. A custom `compression_prompt:` (preset frontmatter or `/compact <name>`) runs as free text, though a `record_summary` call in reply is still taken as the summary, validated and rendered as usual |
| `compaction_model` | string | `""` | `"<provider>/<model>"` for the compaction summarizer only; unset/unresolvable (a warning) → each session compacts on its own model. The summarizer reads the whole working history, so this model's window must fit the compaction trigger; a different model also gets no prompt-cache reuse. Was the top-level `small_model`, now a load error naming this key (`minimal-server --migrate-config` moves it) |

Compaction instructions are prompt files in the config dir, sent verbatim as
the last message of the summarizer request: `prompts/compression.md` (free
text; also the fallback) and `prompts/compression-structured.md` (the
`structured` strategy's). Both are seeded from `bundled/prompts/` and never
overwritten.

`compression-structured.md`'s body is the instruction; its frontmatter, all
optional, is `record_summary` itself: `description` (the tool description),
`schema` (its input schema, JSON Schema draft-7 written as YAML) and `render`
(a Jinja-style template over the call's input that produces the summary
text). A key left out is the built-in one, so a file without frontmatter runs
as before; the seeded file spells the built-in out as an editable example,
and a `schema` of your own needs a `render` of its own. The schema is sent
`strict` when strict tool mode can take it (every object closed and fully
required), otherwise non-strict (logged). Each call is validated against it;
a call that does not match, or that the template cannot render, becomes a
free-text summary of the call's input (logged), so a compaction never fails
because of either. The [compaction-structured
README](../plugins/server/compaction-structured/README.md#the-prompt-file) has
the reference and a full example.

The file is re-read at each session start and `/reload`, frontmatter and body
together. A changed schema or description changes the declared tool, which
`/reload` reports as `record_summary schema changed` (or `description
changed`; the next request is a prompt-cache miss once). A file that no longer loads (a schema that does not compile, a
template with a syntax error) keeps the last good reading and logs why; one
that never loaded, like a missing or blank one, makes the strategy summarize
as free text, with `record_summary` still declared. `minimal-server --check`
reports a default file that does not load. A preset can pick another file:
`plugins: {compaction-structured: {options: {prompt: <name>}}}`
([agent presets](#agents-and-prompts)). To turn the structured strategy off, set
`compaction_strategy` to `summarize`.

Auto-compaction guards (manual `/compact` skips the first two):

- The trigger must be above the context no compaction can remove (system
  prompt, project context, tool definitions). At or below it, auto-compaction
  does not run and the session shows one notice.
- If the trigger fires again at the very next check after an auto compaction,
  the fold cannot get the context under the trigger: auto-compaction stops
  with a notice (instead of summarizing every tool round) and re-arms once
  the context is back under the trigger.
- A compaction that shrank the history (context minus the fixed part) by
  less than 10% carries a warning.

Notices and warnings render as compaction rows in the TUI, are kept in
scrollback, and appear on the headless `compaction` JSONL line.

A compaction row's before and after sizes are the token counter's figures
for the whole context (see [`tokens.*`](#tokens)), and say so: `~118k -> ~40k
tokens (estimated; last reported 110k)`. The last figure is what the backend
counted for the last request before the fold — the status bar's basis, so
the two line up; it is left out when the backend reported nothing. With no
token counter the row gives no sizes. session-export words the figures the
same way, and the JSONL line carries them as `tokens_before`, `tokens_after`
(`0` when nothing counted) and `reported_tokens_before`. After a compaction
the bar shows the counted size, marked `~`, until the next response reports
real usage (with no counter it shows no size until then); a skipped
compaction folded nothing and leaves the bar alone.

### `tokens.*`

How the server sizes a request before the backend reports on it: the
compaction trigger, what a compaction keeps, the output cap clamped to the
room the window has left, the room a tool result gets, a round gate's
estimate (cost-tracker budgets), `/reload`'s figure, and the status bar
after a fold. Counting is a plugin's: a **token counter** is registered by
name, and core treats every counter alike.

| Field | Type | Default | Notes |
|---|---|---|---|
| `counter` | string | `"estimate"` | the counter a model that names none of its own uses (providers.json `token_counter`, [Per provider](#per-provider)). `"estimate"` is the `tokens-estimate` plugin's serialized-bytes guess (`plugins.d/tokens-estimate.json` `bytes_per_token`, default `4`). `""` counts nothing. A provider plugin's exact count is opt-in per entry or model: `"anthropic"` (provider-anthropic, the Messages API's `count_tokens`), `"openai"` (provider-openai, counted by the entry's dialect: `llamacpp` has llama-server count it) |

The figure is calibrated against the backend: after a response reports its
usage, the next request is that report plus a count of what was added since,
so a counter's error only touches the new part. A fold, an elision, a rewind,
a model switch or a provider refusing the request as too long counts the
request whole again.

A model's counter is asked first, then this default. A counter that cannot
count a request, fails, or takes longer than 2 s hands it on to the next;
one that fails three times in a row is left alone for a minute, and its
first failure is logged once per session. A name no loaded plugin registers
is a startup warning (`minimal-server --check`) and is skipped.

When nothing counts, the server knows a context's size only from the
backend's usage report for the last request: auto-compaction waits for a
report (the session logs it once), the output cap is sent as configured,
a tool result gets no window-based room, a round gate gets no estimate, and
a round the backend reports no usage for is recorded as zero. The backend's
own overflow handling is the backstop.

A round the backend reports no usage for (some OpenAI-compatible proxies) is
counted: the figure sizes the status bar and arms the compaction trigger,
and the round is flagged `usage_estimated` on the wire. A counted figure is
never priced by cost tracking and never enters cumulative totals.

### `tools.*`

Core's own limits on tool calls. Nothing else belongs here (an unknown key is
an error): tool plugins take their knobs from their own file,
`plugins.d/<name>.json`.

| Field | Type | Default | Notes |
|---|---|---|---|
| `max_parallel_tool_calls` | int | `4` | 1..64; `1` = inline execution, no pool threads |
| `max_input_bytes` | int | `10485760` | ≥ 0; `0` disables the limit |
| `max_result_bytes` | int | `262144` (256 KiB) | ≥ 0; one tool result's text, the backstop for MCP and any tool that caps nothing; `0` disables this byte limit (the window term below still applies: set both to `0` for no cap) |
| `max_result_window_percent` | int | `10` | 0..100; one result's share of the model's context window, converted to bytes at 2 bytes/token (10% of 200k tokens ≈ 40 KB, of 1M ≈ 200 KB); the cap is the smaller of this and `max_result_bytes`; `0` disables the window term |
| `max_display_bytes` | int | `131072` | ≥ 0; a tool result's client-only display payload over this is dropped (the client shows the text); `0` disables the limit |
| `auto_detach_s` | int | `120` (2 min) | ≥ 0; how long a call that can move its work to the background (`bash`, `python_exec`) holds the turn before it does, as ctrl+alt+b would: the result says the work is still running as a task, and its output and status arrive later. Nothing is killed. `0` = never |
| `max_runtime_s` | int | `172800` (48 h) | ≥ 0; the most one call's work may run, foreground and background together -- the only automatic kill (`bash` kills the process group, `python_exec` interrupts the request, then kills the interpreter if it does not stop). A model's own `timeout` may only be shorter. `0` = no cap |

**No kill deadline the model has to guess.** A model cannot know how long a
build or a test run takes, and a guess that was too short threw the work
away (and its retries multiplied the loss). So `bash` and `python_exec` have
no default timeout: a call still running after `auto_detach_s` becomes a
background task, `wait_task` waits for it in one call, and only
`max_runtime_s` -- the operator's safety net, not a budget -- stops it. A
model may still pass a `timeout` when it knows one is right (a server that
must answer within seconds), and `detach` starts the work in the background
at once. The bundled `settings.json` writes both values out.

**Cut output is spilled, not lost.** A result over its cap (the tool's own, or
the core ceiling above) keeps its start and its end, and the whole output is
saved to `<project>/.minimal/tool-output/<session>/<tool_use_id>.txt`; the
result's note names the file, so the model reads or greps the part it needs
instead of re-running the command. That directory carries its own
`.gitignore` (`*`), and each session keeps only its newest 50 spills, plus
any still being written (a running background task's). A spill file stops at
64 MiB (the note then says it holds only the start), and none is written
through a symlink at `.minimal`, `tool-output`, the session directory or the
file itself.

**Tool output never takes the room compaction needs.** With the model's
context window known, a tool round's results together may only use what is
left of the window after the current context and a 10% compaction headroom;
past that they are cut (and spilled) to share it. A compaction whose own
request would not fit elides the largest tool results first, so a session can
always compact instead of being stuck past its window.

### Per-plugin tool settings (`plugins.d/<name>.json`)

Any of these files may also carry a `"permissions"` member: changed
defaults for that plugin's tools' permissions, described under
[Permissions](#permissions) rather than here, because core reads it, not the
plugin.

**`tools-fs`** — object with one sub-object per tool
(`{"read": {...}, "edit": {...}}`; every field optional):

| Key | Type | Default |
|---|---|---|
| `read.default_limit_lines` | int | `2000` |
| `read.max_line_length` | int | `2000` |
| `read.max_lines` | int | `2000` — the hard ceiling on any read window; `limit: 0` clamps to this too |
| `read.max_bytes` | int | `65536` (64 KiB) — byte budget for one read window: it ends before the line that would cross it, but always returns at least one line (the footer gives the offset to continue) |
| `edit.max_editable_file_bytes` | int | `5242880` (5 MiB) — largest file `write`/`edit` will write; `edit` also refuses an existing file over it |

**`tools-bash`** — flat object (every field optional):

| Key | Type | Default |
|---|---|---|
| `max_background_tasks` | int | `32` — per-session cap on live background tasks |
| `max_output_bytes` | int | `65536` (64 KiB) — bounds the persisted result (start and end kept; the whole output is spilled) |
| `max_file_size_bytes` | int | `1073741824` (1 GiB) — RLIMIT_FSIZE backstop |
| `memory_max_percent` | int | `50` — per-command memory ceiling, percent of RAM: each command runs in a transient `systemd-run --user --scope` with `MemoryMax`, so a runaway is OOM-killed alone instead of oomd killing the server's whole cgroup (terminal/tmux scope). Linux with a user systemd manager only; elsewhere ignored. `0` = off |
| `shell` | string | `"/bin/sh"` |
| `inherit_env` | string | `"allowlist"` — or `"all"` |

**`tools-python`** — flat object (every field optional; every duration key ends in `_s`, seconds):

| Key | Type | Default |
|---|---|---|
| `python` | string | `"python3"` — fallback interpreter (bare path + venv creation) |
| `startup_timeout_s` | int | `10` — spawn + ready-handshake window (a broken venv is caught here) |
| `install_timeout_s` | int | `300` — venv creation / package installation |
| `grace_s` | int | `2` — how long `python_interrupt` waits for evidence the SIGINT landed, and how long an expired kill deadline waits after its interrupt before the hard kill |
| `rlimit_cpu_s` | int | `0` (= disabled) — RLIMIT_CPU backstop for the interpreter process |
| `max_output_bytes` | int | `65536` (64 KiB) — persisted result cap per request (start and end kept; the whole text is spilled) |
| `max_capture_bytes` | int | `1048576` (1 MiB) — driver-side per-stream stdout/stderr capture cap |
| `stream_head_bytes` / `stream_tail_bytes` | int | `262144` / `786432` — head/tail windows kept of a long stream |
| `max_file_size_bytes` | int | `1073741824` (1 GiB) — RLIMIT_FSIZE backstop |
| `memory_max_percent` | int | `50` — interpreter memory ceiling, percent of RAM (transient systemd scope, as for `tools-bash`); applies to the next interpreter spawned. Linux only; `0` = off |

**`tools-search`** — `{"grep": {...}, "glob": {...}}`, every field a positive integer:
`grep.default_head_limit` (250), `grep.max_results` (1000), `grep.max_file_bytes`
(1 MiB), `grep.timeout_ms` (10000), `grep.max_context_lines` (10),
`grep.max_line_length` (2000), `glob.default_limit` (200), `glob.max_results`
(2000), `glob.timeout_ms` (10000).

**`tools-web`** — `{"fetch": {...}, "search": {...}}`; every field optional
(the full table: [plugins/server/tools-web/README.md](../plugins/server/tools-web/README.md)).
`web_search` exists only with a search API, and a backend plugin to speak it:

| Key | Type | Default |
|---|---|---|
| `search.api_url` | string | *(empty = no `web_search` tool)* — the API's URL; its host is the only one a search contacts, and the one the permission model rules on |
| `search.backend` | string | *(required with `api_url`)* — the backend that speaks the API, by its backend name: `searxng`, `brave`, `ateve` (each a `search-<name>` plugin); looked up per search, a name no loaded plugin provides fails the search and the config check, naming the loaded ones |
| `search.options` | object | `{}` — the backend's own settings (its README), validated by the backend |
| `search.api_key` | string | *(unset)* — a key reference ([Secrets](#secrets)), handed to the backend, which decides how it is sent |
| `search.default_max_results` / `search.max_results` / `search.timeout_ms` | int | `5` / `20` / `10000` — all live |

A config from before backends were plugins (`api_url` without `backend`,
`search.auth`) is refused; `minimal-server --migrate-config` (see [Upgrading to
1.2](#upgrading-to-12) for the run) adds
`"backend": "searxng"` after `api_url` and moves `auth` to
`search.options.auth`, backing the file up as `tools-web.json.pre-migrate`.

**`sdk-tools`** — flat object (every field optional): `call_timeout_ms`
(600000 — how long one SDK tool call waits for its client), `bind_wait_ms`
(2000 — how long a call from a session no client bound waits for a bind, when
several clients serve its toolset). Its `"permissions"` member takes
`default`, `toolsets` and `tools` (default allow); see
[plugins/server/sdk-tools/README.md](../plugins/server/sdk-tools/README.md).

**`subagents`** — flat object (every field optional, every field live:
the next spawn reads it):

| Key | Type | Default |
|---|---|---|
| `max_concurrent` | int | `4` — tasks one session's children may be running for it at once (a continued child takes a place like a new one); ≥ 1. A spawn past it is refused (an error the model adapts to, never a queue); past `8` the config check warns |
| `max_depth` | int | `1` — how deep children nest; `1` = a subagent spawns nothing. Each level runs its own preset's rules, and the cost multiplies. A child's depth is stored with it, so the limit holds when it is continued or resumed |
| `max_per_run` | int | `8` — children running at once under one top-level session, nested ones included; enforced only once `max_depth` > 1, where `max_concurrent` multiplies per level |
| `default_model` | string | `""` — `"<provider>/<model>"` for a child whose preset declares no `model:` and whose spawn names none; empty or unresolvable (the config check warns) = the parent's model |

These were settings.json's `max_concurrent_subagents` and
`default_subagent_model`; `minimal-server --migrate-config` moves them, and a
`max_concurrent_subagents` of `0` (spawning off) becomes the plugin disabled
in `plugins.json` -- disabling the plugin is the off switch. Its
`"permissions"` member is the spawn permission per target preset
(`{"default": mode, "targets": {"<preset>": mode}}`; see
[Plugins with their own slice shape](#plugins-with-their-own-slice-shape)). See
[plugins/server/subagents/README.md](../plugins/server/subagents/README.md).

**`tokens-estimate`** — flat object, read at startup: `bytes_per_token`
(int, `4`, 1–16), the bytes of serialized request -- text, tool inputs and
definitions -- counted as one token by the `estimate` [token
counter](#tokens). Lower counts more tokens for the same text (code and
non-Latin scripts run nearer 2–3). See
[plugins/server/tokens-estimate/README.md](../plugins/server/tokens-estimate/README.md).

The per-preset DECLARED package contract is NOT plugin config — it lives in
`agents/<name>.md` frontmatter, as the `tools-python` entry's `options`
(`packages`: list of pip requirement specs, none starting with `-`; `requirements`: list
of project-relative requirements paths), delivered to the tools per invocation. See
[agents/](#agents-and-prompts) and the `tools-python` description below.

### `tools_view.*`

| Field | Type | Default |
|---|---|---|
| `stdout_buffer_lines` | int | `100` |

### `project_local.*`

Whether a repository's own `.minimal/agents/`, `.minimal/skills/` and `.minimal/commands/` directories
(the project-local discovery below), its instructions file (`AGENTS.md` /
`CLAUDE.md`, the project-context plugin) and its saved memory entries are loaded. They are content the repository's
author chose, so by default they are **ignored until you trust the directory**.

| Field | Type | Default | Notes |
|---|---|---|---|
| `mode` | string | `"trusted"` | `"trusted"`: load only for directories you have trusted with `/trust-directory`. `"all"`: load for every project (the behaviour before this setting existed; use it for CI or a machine where every checkout is yours). `"none"`: never load project-local content |

The unit of trust is the project's **git worktree root**, so one grant covers a
repository and every directory a session starts in beneath it; a directory with
no git root is its own root. When the TUI starts in a project with no answer
recorded, it asks **Trust <root>?** — `yes` trusts it, `no` records a no (not
asked again), `quit` exits without deciding, and Escape leaves it undecided
(asked next start). It asks only under mode `"trusted"`, never headless; a
resumed session is asked about its own project. `/trust-directory` shows the
directory and what it would enable and asks for confirmation;
`/untrust-directory` revokes and records a no (under mode `"all"`, where
everything loads whatever is recorded, it refuses). Both answers live in
`<config dir>/trusted_projects.json` (`trusted` and `declined` lists; operator
state — not hand-edited settings); an unreadable file trusts nothing and decides
nothing. A grant takes effect for what is
resolved afterwards (`/agent`, a new session, the next listing) — the running
session's current preset is not swapped. A new session in an untrusted project
that ships such content gets a one-line notice naming `/trust-directory`,
unless you already answered no. It is information, not an error: a headless
run prints it as `notice:` on stderr (a `notice` line in jsonl) and its exit
code is unaffected.
Headless runs (`minimal run`) never ask: in an untrusted checkout they run
without its `AGENTS.md`, so CI that relies on it sets `"mode": "all"`.
Presets in the config dir and bundled presets are always
trusted; a *trusted* project's presets are still only allowed to narrow, never
widen, your permissions.

### `context_contributors.*`

Plugin-contributed sections of the system context (the project-context
plugin's AGENTS.md, the `memory` plugin's saved entries, `permissions-brief`'s
allow-only rules, ...), rendered once per
session and ordered by each contributor's declared priority: `0` first,
core's signal-channel instructions at `50`, plugins by default at `100`; ties
keep plugin load order. A contributor that declares its own size cap
(project-context's `max_bytes`) is exempt from `max_bytes_per_section`. A
contributor is told its cap: `memory` fits whole entries into it and counts
the rest, instead of being cut mid-entry.

There is no per-section off switch: a plugin's sections go when the plugin
is disabled (`plugins.json`, or `/config`), and core's are not optional.

| Field | Type | Default | Notes |
|---|---|---|---|
| `max_bytes_per_section` | int | `16384` | per-section body cap, cut at a UTF-8 boundary with a marker; `0` = unlimited; negative → **fatal** |

A preset narrows this set for its own sessions with `context_contributors:`
(see agents/ below).

### `logging.*`

| Field | Type | Default | Allowed values |
|---|---|---|---|
| `level` | string | `"info"` | `trace` \| `debug` \| `info` \| `warn` \| `error` \| `critical` \| `off` |
| `path` | string | `""` | empty → `minimal.log` in the data dir; relative → under the data dir |
| `max_size_mb` | int | `10` | ≥ 1 |
| `max_files` | int | `5` | 1–100 |

### `sessions.*` and `server.*`

All values must be ≥ 0 (negative → **fatal**); `0` means "never" where noted.

| Field | Type | Default | Notes |
|---|---|---|---|
| `sessions.detached_idle_ttl_seconds` | int | `1800` | idle reaper collects a fully quiescent detached session after this; `0` = never. A subagent's session whose task has finished goes sooner: `initial_attach_guard_seconds` after the last client lets it go (a paused one too: its pause is kept, and its reopen is paused) |
| `sessions.unattended_prompt_timeout_seconds` | int | `0` | bound on permission/confirmation/plugin-prompt waits, counted only while no client that can answer is attached to the session (an observer cannot; an attached client that can is waited for indefinitely); `0` = wait forever |
| `sessions.initial_attach_guard_seconds` | int | `10` | ≥ 1 (it has no "never"); guard for sessions that never attach a client, and the grace a finished subagent's session gets once no client shows it |
| `sessions.scrollback_page_size` | int | `0` | messages per page when a client pages back through a stored transcript, and sessions (and run groups) per page of the session list; `0` = the built-in `100` (the seeded file sets `100`). Was `memory.scrollback_page_size` |
| `sessions.retention_classes` | object | `{"default": "30d", "runs": "7d", "scratch": "0"}` | named retention classes: a class name (`[a-z0-9][a-z0-9._-]*`) → how long a stored session in it is kept after its last activity: `"0"` (purged when the session ends) or a whole number with `m`, `h`, `d` or `w` (`"90m"`, `"12h"`, `"30d"`, `"2w"`), at most a century (`36500d`; `keep` is forever). Merged over the shipped three (override or add). `keep` is built in (forever) and redefining it is **fatal**, as is a malformed duration. See [Session retention](#session-retention) |
| `sessions.retention_defaults` | object | `{"interactive": "keep", "headless": "default", "launched": "runs"}` | the class a new session gets when neither `--retention`, its preset nor its group named one: `interactive` (the TUI), `headless` (`minimal run`), `launched` (a run another session's process started). A name no class defines is **fatal** |
| `server.idle_grace_ms` | int | `1000` | the server exits this long after nothing holds it any more: no attached client (every running `minimal` holds it, a TUI on its welcome view included), no live session still doing work (a detached-but-busy one holds it until it finishes) and no pending background task -- a pending schedule of the `scheduler` plugin is one, until it fires ([scheduler](#scheduler-scheduled-prompts)). A client arriving within the grace reuses the server, so back-to-back `minimal run`s pay one cold start; `0` = never exit (daemon). Replaces `server.idle_shutdown_seconds`: `minimal-server --migrate-config` carries a chosen value over as the same span and `0` as `0`, drops the old default (`5`) for the new one, and leaves an `idle_grace_ms` already set alone |
| `server.discovery_warmup` | bool | `true` | let an interactive client's start (the TUI) refresh the model lists of `discover: true` providers in the background: the lists that are missing, have no good fetch, or are older than 5 minutes are fetched -- each endpoint once, all in parallel -- and the next `/model` picker shows them; the server itself fetches nothing at startup, and a headless run never asks. `false` = lists change only on the picker's ctrl+r. Either way a fresh server serves the last good lists, persisted in the data dir (`model-discovery.json`). Replaces `server.discovery_warmup_timeout_seconds`: `--migrate-config` drops it, and its `0` becomes `false` unless `discovery_warmup` is already set |

### Run group names and titles

A run group has a **name** -- a slug (`[a-z0-9][a-z0-9._-]*`, at most 64)
that commands take (`--group review-main`, `minimal group show review-main`)
and `minimal group create` prints as `<id> <name>` -- and an optional
**display title**, which the session picker, `minimal group show` and
`minimal sessions list` show in its place (the CLI as `Title (name)`; no
title: the name). Only `minimal group rename` changes the name. The title is
the user's when set with `minimal group create --title TEXT` or `minimal
group title GROUP TEXT` (`""` clears it); a generated one (the `auto-naming`
plugin, from the group's first session) never replaces a title you set or
cleared. A title is one line of at most 128 characters, trimmed; anything
else exits 64 before a server is contacted. `create --key` that finds its
group leaves that group's title as it is, and says so on stderr when it is
not the one asked for; `--json` output carries `title`.

Lists lead each group with when it started (`13:42` today, else
`2026-12-27`). Groups the session picker shows under the same label -- the
title, or the name of an untitled group (each rerun of a tool titled by its
request; two projects' `review`) -- carry their id's last four characters,
`#7k2q`; `minimal sessions list` prints the id and the name already. A
group's status is `running` until `minimal group finish` sets `ok`,
`partial` or `failed` (or the server closes an abandoned one as `done`);
lists show a `running` group with no member live as **`unfinished`** -- its
tool stopped before finishing it. That word is display only: `--json`
carries the stored `status`.

### Run group plugin options

A group can carry **plugin options** that every member's run inherits, the
way `minimal run --plugin-option PLUGIN.KEY=VALUE` gives them to one run:

```sh
minimal group create --name research --plugin-option cost-tracker.group_max_usd=20
minimal group options research cost-tracker.group_max_usd=50   # set or change keys
minimal group options research --unset cost-tracker.group_max_usd
minimal group options research          # print them, one PLUGIN.KEY=VALUE per line
```

A change prints the group's options as they stand after it, in the same
form; `--json` prints them as one object instead (plugin name -> its
options), read or changed alike.

- **Same terms as a run's.** `VALUE` is JSON when it parses, else text; an
  option for a plugin that takes no run options (one without a round gate)
  is refused (exit 64), and nothing is stored. `--plugin-option` repeats; so
  do `options`'s `PLUGIN.KEY=VALUE` arguments and `--unset`.
- **Inherited key by key.** A member's run starts from its group's options,
  then its own `--plugin-option` on top: a run's value for the same
  `PLUGIN.KEY` wins, and its other keys add to the group's. Subagents inherit
  their run's, as always.
- **When they apply.** A run takes its group's options when it starts or
  resumes (joining a group with `--group` on a resume included); a run
  already going keeps the ones it started with, and a deleted group's
  options reach no one. A group whose options name a plugin no longer loaded
  refuses its members' starts until the option is removed -- a limit is
  never silently dropped; `--unset` works without the plugin.
- **Stored, not interpreted.** The server keeps them on the group (the
  session database's `groups.plugin_options`, schema v16) and passes them on;
  what a key means is the plugin's business. `create --key` that finds its
  group leaves that group's options as they are. `minimal group show` lists
  them (`option PLUGIN.KEY=VALUE`; `--json`: `plugin_options`).

The run options bundled plugins take:

| Option | Meaning |
|---|---|
| `cost-tracker.max_usd` | budget for one run, its subagents included; `0` = none (overrides plugins.d's `max_session_usd`) |
| `cost-tracker.group_max_usd` | budget for the run's whole group -- every member's run, their subagents included; `0` = none; a run in no group that names one is refused. Members running at once can overshoot by the requests they have in flight (the check comes before each request, the bill after it) |

Either stops the run at its next request once reached: the turn ends
`STOP_REASON_GUARDED` and `minimal run` exits 8. See the cost-tracker
README's "Budget".

### Plugin stop codes

When a plugin stops a run -- a round gate refuses the next request, a
stream or round guard cuts the turn off -- the turn ends
`STOP_REASON_GUARDED` and `minimal run` exits 8. Besides the prose reason,
the stop carries a **stable code** the plugin owns
(`ErrorEvent.plugin`/`code`, `TurnCompletedEvent.stop_plugin`/`stop_code`).
`minimal run` prints it qualified, `<plugin>.<code>`:

- text and `result` modes: a line of its own on stderr, after the prose --
  `[stopped cost-tracker.group_budget]`;
- `jsonl`: `"stop_code": "cost-tracker.group_budget"` on the `error` line and
  on the `turn_completed` line.

A plugin that gives no code prints as `<plugin>` alone. This is the run's
own turn; a subagent's stop reaches its parent as a failed tool result (jsonl
also carries the child's lines, under its own `session_id`). A code is
`[a-z0-9_]+`, at most 48 characters; core drops a malformed one (with a
warning) and the stop stands. The bundled codes:

| Code | Meaning |
|---|---|
| `cost-tracker.run_budget` | the run's spend reached its `max_usd` (or `max_session_usd`) |
| `cost-tracker.run_budget_unchecked` | the run's budget could not be checked (an unpriced model or turn, an unreadable history, no cost history kept, a malformed run option -- unless `group_max_usd` is the only budget it names) |
| `cost-tracker.group_budget` | the run group's spend reached `group_max_usd` |
| `cost-tracker.group_budget_unchecked` | the group's budget could not be checked (the run is in no group, its members cannot be listed, the server cannot tell groups apart or keeps no cost history, a model or turn with no price, an unreadable history, a malformed run option that names `group_max_usd` and not `max_usd`) |
| `repetition-guard.repeated_response` | a response was cut off repeating the same block of text or thinking |
| `repetition-guard.repeated_round` | the turn was stopped after the same tool calls returned the same results round after round |

### Session retention

Stored sessions do not accumulate forever. Each session row carries a
retention **class**, fixed when it is created and changed only on purpose
(`/retention`, `ctrl+k` in the session picker, `minimal sessions retention`,
`minimal group retention`). The class names a duration in
`sessions.retention_classes`; the duration is looked up when the server
sweeps, so editing a class re-tunes every session in it.

Which class a new session gets, first match wins:

1. `--retention CLASS` (headless);
2. the preset's `retention: CLASS` frontmatter -- **global presets only**: a
   project-local preset's `retention:` is ignored with a notice (a repository
   does not decide how long your transcripts live);
3. its run group's class (`minimal group create --retention`, or the
   `--retention` of the run that created the group with `--group new:...`);
4. `sessions.retention_defaults`, by how it started: `launched` when its
   process was started by another session (`MINIMAL_SESSION_ID` or
   `--parent`), else `headless` or `interactive`.

An unknown class from a flag or a preset refuses the session start. A class
the settings no longer define (removed after the fact) keeps the session; the
picker shows `?`. A child session (a subagent) takes its root's class when it
starts (source `inherited`) and then keeps its own: it expires on its own
clock, and `/retention` in its tab changes its class alone. A fork is `keep`.
Resuming never changes the class. Every session stored before retention
existed is `keep`.

**Expiry.** The server sweeps at start, whenever a session closes, and every
15 minutes. A session expires once nothing in it is live and its class's
duration has passed since its last activity (`0`: as soon as it ends). An
expired session is **purged**: its transcript, compactions and tool-output
spills go, and the row stays as a **run record** -- name, preset, model,
links and the last turn's outcome (`minimal sessions show`). A run record
cannot be resumed or forked. Cost history (cost-tracker) is not touched.
A run group expires as a unit, and **never while running**: its members are
kept until `minimal group finish` (or, for a group abandoned with nothing live
and no activity for a day, until the server closes it as `done`), then all go
together once every member's class has run out -- a `keep` member keeps the
whole group. A sweep that expires many sessions at once is logged; preview a
class edit with `minimal sessions prune --dry-run`.

`minimal sessions prune` runs the sweep now: `--dry-run` lists what would go,
`--older-than DUR` overrides the classes, `--class C` (repeatable) picks
classes (`keep` only when named, and then only with `--yes`), `--preset P`
narrows by preset, `--all-dirs` covers every project, `--records` deletes run
records instead. It works through the backlog a batch at a time (each batch
is one `PruneSessions` call, a sweep batch's worth at most, and its output
prints as it lands), so a large one never holds the store in one call.

### `provider_retry.*`

How a model request that fails retryably is retried before the turn fails.
Retryable: a transient network failure (the connection refused or not
reached, a TLS handshake cut short, a timeout, a send or receive error
mid-transfer), a stream cut off before its end, HTTP 408, 429 and 5xx except
501 (Anthropic's `overloaded_error` included), and an error a backend reports
inside a stream or a 200 response (OpenRouter's mid-stream errors) unless it
names an auth, quota or request problem. Never retried: 401/403 and other
4xx, which fail the turn at once; an exhausted quota (OpenAI's
`insufficient_quota`, sent as a 429); and a network failure that recurs on
every attempt -- a TLS certificate refused (verification, hostname, CA
bundle, client certificate, pinned key) or a failure on this side (a
malformed URL, a CR/LF in a configured header, a response past its size cap)
-- which fails on the first attempt, its message ending "(not retried: it
fails the same way on every attempt)". A request too large for the model's
window is compacted and resent once, without spending a retry.

| Field | Type | Default | Notes |
|---|---|---|---|
| `max_retries` | int | `8` | 0–100; retries after the first attempt; `0` = fail on the first error |
| `base_delay_ms` | int | `1000` | ≥ 0; the wait before the first retry, doubled per retry; `0` = retry at once |
| `max_delay_ms` | int | `60000` | ≥ `base_delay_ms`; the longest computed wait |

Each wait is drawn from the upper half of its step (jitter), and a provider's
`Retry-After` (up to 10 minutes) outranks it. The defaults ride out roughly
one to three minutes of outage. Each retry is announced as a notice (the TUI's
notice line; `notice: …` on a headless run's stderr; a `notice` line with a
`retry` object in jsonl) and can be cancelled during its wait.

### Model fallback

When a turn's model cannot serve it, the turn can move to another model
instead of failing: `settings.json` `fallback_models` lists them in order, and
an agent preset's own `fallback_models:` frontmatter replaces that list for
the agent (`fallback_models: []` turns fallback off for it). The list covers
whatever the turn runs on -- `default_model`, a `/model` pick, a `--model`.

| The turn's model failed with | Falls back |
|---|---|
| a transient network failure, HTTP 408, 429, 5xx (except 501), Anthropic's `overloaded_error`, a backend's in-stream error | yes, once `provider_retry` is spent |
| a model the backend does not serve (HTTP 404, `model_not_found`, `not_found_error`) or an exhausted quota (`insufficient_quota`, `billing_hard_limit_reached`) | yes, at once: no retry brings it back |
| 400/413/422, a context overflow, 501, a TLS certificate refused, a failure on this side | no: another model would refuse the request too |
| 401/403, an auth error | no: the key or configuration is what to fix |
| a response that did not parse, a cancel, a plugin stop | no |

- **One turn only.** The fallback serves the rest of the turn, every later
  round of it too; the next turn tries the turn's own model again. The
  status bar and `/model` keep showing the session's model; the replies the
  fallback wrote name it in the transcript.
- **In order, each with the full retry policy.** A fallback that fails in
  any way moves on to the next. One is skipped, with a warning in the
  server log, when it does not resolve, is the failing model itself (an
  effort variant of it too: same backend, same outage), already served this
  turn, cannot hold the conversation in its `context_window_tokens` (the
  conversation is not compacted for it: the summarizer would need the same
  room), or a round gate (a cost-tracker budget, at the fallback's price)
  refuses it. When every one fails, the turn fails with its own model's
  error, naming the fallbacks tried.
- **What carries across.** The agent's prompt, tools and permissions, and
  its `parameters:`; the fallback's own providers.json parameters, window
  and output cap. Reasoning (thinking) from another model is never replayed
  to it. An Anthropic fallback with thinking on that takes over in the middle
  of a tool loop is refused by the API (the loop's thinking is not its own)
  and the turn moves on to the next. The fallback's first request pays for
  the whole context uncached. A fallback with a smaller window may
  auto-compact during its turn, as a `--model` turn would; the summary stays.
- **Subagents.** A child resolves its own list: its preset's, else the
  settings list. One started during a fallback turn starts on the fallback
  model and keeps it.
- **What you see.** A notice before the fallback's first request, in the
  TUI's notice line, as `notice: model A unavailable (server error, HTTP
  529): Overloaded -- this turn continues on B (fallback 1/2); the next turn
  tries A again` on a headless run's stderr, and as a `notice` line with a
  `fallback` object (`from_model`, `to_model`, `index`, `count`,
  `category`, `error`, `http_status`) in jsonl. A turn a fallback served
  still succeeds (exit 0); its `turn_completed` line carries
  `fallback_model`, so a script or a scheduled run can spot a degraded run.
  Each model's share of the turn is priced at its own rate (cost-tracker).
  The model never sees any of it.

Worst case, with the default retry policy each model takes about three
minutes before the next is tried; cancel ends the wait.

### `permissions.*` (run mode and advisor)

How sessions treat the permission rules, not the rules themselves — those
belong to the plugins that own the tools ([Permissions](#permissions)).

| Field | Type | Default | Notes |
|---|---|---|---|
| `default_run_mode` | string | `"normal"` | the run mode a new TUI session starts in: `"normal"` asks, `"bypass"` approves every prompt (never a deny), `"allow-only"` denies every prompt. `minimal run` ignores it: a headless run is allow-only, or bypass with `--dangerously-bypass`. shift+tab changes it for one session; a subagent starts in its parent's run mode |
| `advisor` | string | — | plugin name of a permission advisor that answers prompts before you do (whatever it is unsure of still reaches you); unknown name → warning. `/config` offers the running plugins that registered one |
| `advisor_inherit` | bool | `false` | also let the advisor answer inside subagent sessions. An advisor decides one invocation at a time and never mints grants |
| `advisor_timeout_ms` | int | `30000` | ≥ 0; how long the advisor gets per prompt before you are asked instead; `0` disables the budget |

**Editing it in the TUI.** `/config` lists `settings.json` under **core**,
above the plugins (`/config settings.json` opens it directly), so the
advisor a plugin provides is chosen next to where the plugin is enabled. A
save is validated by the same parser the server starts with, and applies at
the next server start (the form says **restart pending** until then).
Saving rewrites the file: keys come back sorted, `//` comment keys first.

---

## providers.json

```json
{
  "providers": {
    "local": {
      "backend": "openai",
      "url": "http://localhost:8000/v1",
      "max_tokens": 4096,
      "parameters": { "temperature": 0.3 },
      "models": {
        "qwen4": { "context_window_tokens": 131072 }
      }
    }
  }
}
```

Top level is exactly `{"providers": { "<name>": {...} }}` — the key is the
provider name (no `/` allowed, in provider or model names, and no whitespace at
either end of a provider, model or variant name). Provider and model
names are addressed everywhere as `"<provider>/<model>"`. `{}` is valid (but
then no model is usable). The schema is strict: an unknown field at any level
(top, provider, model, `timeouts`, variant body) is a named startup error. `bundled/providers.example.json`
is a commented starting point.

### Per provider

| Field | Required | Type | Default | Notes |
|---|---|---|---|---|
| `backend` | **yes** | string | — | a provider *kind*: `"openai"`, `"anthropic"` (bundled) or anything a plugin registered. A kind no loaded plugin registers (its plugin disabled or not installed) → a warning naming the entry, which is then unavailable: its other keys are that plugin's, so they are not checked, and none of its models resolve. An entry for a loaded backend is checked in full |
| `url` | **yes** | string | — | `openai` backend: includes `/v1`. `anthropic` backend: **without** `/v1` — the provider appends `/v1/messages` itself |
| `api_key` | no | string | — | a key reference — see [Secrets](#secrets): `"secret:NAME"`, `"env:NAME"`, or a literal key (keep the file private if you use one). A reference that does not resolve yet is a startup warning and that provider's requests fail naming it; other providers are unaffected. Absent: no auth header, which a local server needs |
| `discover` | no | bool | `false` | `true`: models are listed from the backend (`GET <url>/models`) instead of a `models` object; never written back to `providers.json`. The last good list is kept in `<data dir>/model-discovery.json` (owner-only; model rows only, no url, key or header; dropped when the entry's `backend`, `url` or `dialect` changes) and served by every later server at once. A session -- headless or the TUI -- never waits on a fetch: a model the kept list does not name is sent to the backend as written (a known `@effort` word too), and a backend that does not serve it fails the turn as a model error. The TUI's start refreshes lists that are missing, have no good fetch, or are older than 5 minutes in the background (`server.discovery_warmup`), and the `/model` picker's ctrl+r refreshes them all; a failed fetch keeps the previous list. Failures fall back to any static entries |
| `models` | yes (unless `discover`) | object | — | keyed by model name |
| `parameters` | no | object | `{}` | arbitrary sampling/generation knobs passed through to the backend (e.g. `temperature`, `top_p`, `cache_ttl` for anthropic: `"5m"` or `"1h"`). Model-level `parameters` **replaces** (does not merge) the provider's. A few keys steer the backend instead of passing through: `session_id` (below) and, for the `openai` backend with `"dialect": "openrouter"`, `cache_control: true` (opt-in Anthropic-style content-part caching) with `cache_ttl: "5m"`/`"1h"` (any other `cache_ttl` fails the request naming it, when `cache_control` is on). To a backend whose dialect does not consume them they are ordinary body fields, and a startup warning names the entry and the keys. On the `anthropic` backend thinking wins: a request whose `thinking` is on (as an `@effort` variant sets it) leaves out a `temperature` other than 1, a `top_p` outside 0.95–1 and any `top_k`, which the API refuses with thinking, and the log warns once per endpoint and model, naming the keys left out |
| `session_id` (inside `parameters`) | no | bool/string | `true` | the harness session id, for provider sticky routing — OpenRouter routes the session to the endpoint whose prompt cache is warm and groups the requests in its Logs "Sessions" view. Sent by default on each request (turns, subagents, compaction) by the `anthropic` backend (`x-session-id` header; the real API rejects unknown body fields but ignores custom headers) and by the `openai` backend with `"dialect": "openrouter"` (a top-level body field); the plain `openai` protocol sends none. `false` opts out. A **string** value passes through the body verbatim as a static routing key |
| `headers` | no | object or list | `{}` | extra HTTP headers sent on every request to this provider — chat *and* `GET <url>/models` discovery (e.g. `{"X-OpenRouter-Title": "my-app"}`, or `[["X-OpenRouter-Title", "my-app"]]`). Values must be scalars (numbers/bools are sent as text); a name duplicating one the backend already sets (Content-Type, Authorization) is yours to avoid |
| `dialect` | no | string | — (the plain protocol) | the platform behind the backend, for a backend that speaks one protocol to many. Each is a plugin; the `openai` backend's bundled ones are `openrouter`, `litellm`, `vllm`, `llamacpp` and `deepseek` (the `openai-*` plugins: what each reads and sends is in its README). A name no loaded plugin provides is a startup warning listing the loaded ones, and an error when the entry is used; leave it out for the plain protocol. **A local server's entry wants one for discovery**: without `"dialect": "vllm"` or `"llamacpp"`, `discover: true` lists the models with no context window, so compaction never fires unless metadata enrichment knows the model or the entry or model declares `context_window_tokens`; such an entry (no dialect, no provider-level `context_window_tokens`) is a startup warning suggesting a `dialect`. Their errors (context overflow, a numeric `error.code`, a FastAPI `detail`) are read on every entry, dialect or none |
| `options` | no | object | `{}` | the backend's own settings; core carries them unread. The `openai` backend validates them at startup (no other bundled backend reads any; `anthropic` refuses a non-empty `options` or `dialect` at startup, as a typo or an entry meant for another backend) — an option neither the backend nor the selected `dialect` owns is an error (naming the dialect that owns it, if one is loaded). While the selected dialect's plugin is not loaded, only the backend's own options are checked: the rest are accepted, and the dialect's warning says so. `openai` backend: `max_tokens_field` (`"max_tokens"` default, or `"max_completion_tokens"`, which newer OpenAI models require: the JSON body key the output cap is sent under); `reasoning_replay` (bool, default `true`: earlier reasoning goes back to the model that wrote it, which interleaved-thinking models need and DeepSeek's API requires in tool use; `false` stops it); with `"dialect": "openrouter"`, `app_id` (bool, default `false`: `true` sends OpenRouter's app-attribution headers on every request, chat and discovery — see the [openai-openrouter README](../plugins/server/openai-openrouter/README.md)). See the [provider-openai README](../plugins/server/provider-openai/README.md) |
| `max_tokens` | no | int | — | required for the `anthropic` backend (here or per-model) or every request fails |
| `timeouts` | no | object | see right | transport timeouts in milliseconds, each a positive integer: `connect_ms` (5000), `request_ms` (120000, non-streaming calls), `stream_idle_ms` (60000, silence between bytes once the response started), `first_byte_ms` (600000, wait for the first response byte after the request was sent — raise for local backends prefilling very large prompts) |
| `context_window_tokens` | no | int | — | per provider = default for all its models |
| `token_counter` | no | string | settings.json `tokens.counter` | the [token counter](#tokens) this entry's models are counted with, the default after it; a discovered model takes its entry's. `""` counts nothing for them, whatever the default. A name no loaded plugin registers, or a counter that cannot count for this backend, is a startup warning |
| `variants` | no | array or object | — | effort variants applied to every model under the entry that declares none of its own — see [Reasoning-effort variants](#reasoning-effort-variants) below. For a `discover: true` entry this is the autodiscovery recipe (with none, discovery autodetects: every model whose catalog advertises an effort ladder gets that ladder verbatim) |
| `whitelist` / `blacklist` | no | string list | — | picker filters on base model ids (see Filtering below) |
| `metadata` | no | bool | `true` | fill what the entry's models leave unset — context window, output cap, effort ladder — from a metadata catalog plugin; see [Metadata enrichment](#metadata-enrichment). `false` declines it for the entry |
| `metadata_match` | no | string | `"full"` | how the catalog matches a model id: `"full"` (the same id) or `"substring"` (either id contains the other, for a dated or vendor-prefixed id; an exact id still wins). Several different matches answer nothing |
| `metadata_provider` | no | string | — | the catalog's table to read, in the catalog's own naming (for `metadata-modelsdev`, a models.dev provider id such as `"openrouter"` or `"anthropic"`). Unset, the catalog chooses from the entry's `url` |

Earlier versions read three platform keys on a provider entry; they are now
an unknown-field error. `minimal-server --migrate-config` (see [Upgrading to
1.2](#upgrading-to-12) for the run) rewrites
them in `providers.json`, backing the file up as `providers.json.pre-migrate`:

| Old key | Becomes |
|---|---|
| `"openrouter_app_id": X` | `"dialect": "openrouter"`, `"options": {"app_id": X}` |
| `"model_info": true` | `"dialect": "litellm"` (`false` was the default and is dropped) |
| `"max_tokens_field": X` | `"options": {"max_tokens_field": X}` |

On an entry of a backend other than `openai` the keys did nothing, and they are
dropped with a note. An entry the rewrite cannot carry over exactly, such as
one asking for two dialects or a `max_tokens_field` other than the two
spellings, is reported and the file is left unchanged.

The run does not add `"dialect": "vllm"` or `"llamacpp"`: a URL does not say
which server answers it, and the run does not ask it. An entry for a local
server that discovers its models used to get each model's window from the
listing; it now gets it from its dialect, or else only from a metadata
catalog that knows the model ([Metadata enrichment](#metadata-enrichment)). So an `openai` entry with
`"discover": true`, no `dialect`, no provider-level `context_window_tokens` and
a `url` on this machine (`localhost` or a name under it, `127.x.x.x`, `[::1]`,
`0.0.0.0`) is a
note, whether or not the file is rewritten; the entry is left as it is. Add
the dialect that matches the server:

```json
"local": { "backend": "openai", "url": "http://localhost:8000/v1",
           "dialect": "llamacpp", "discover": true }
```

The `openai` backend also used to do a few OpenRouter things for every entry;
they are the `openrouter` dialect's now, and the same run keeps them where
they were needed:

| Was | Becomes |
|---|---|
| an entry whose `url` is on `openrouter.ai`, without a `dialect` | `"dialect": "openrouter"`, placed after `url` |
| on any other `openai` entry, a boolean `parameters.session_id`, or an inert `cache_control: false` / `cache_ttl` (entry or model level) | dropped with a note: they would now be sent as body fields. A string `session_id` was always a body field and stays |
| on any other `openai` entry, `parameters.cache_control: true` | reported, file unchanged: only the `openrouter` dialect sends cache markers, so set it or remove the key |

### Which prices cost tracking uses

cost-tracker prices a turn by the provider entry that served it, not by the
model id alone: a local server may serve a model under the same id a cloud
catalog prices. First hit wins:

1. a `rates` entry in `plugins.d/cost-tracker.json`: `"<provider>/<model>"`
   (this file's provider name and the model id the backend is sent), then the
   bare `"<model>"`;
2. the price the provider's own listing reports for the model (`discover:
   true`): OpenRouter's `/models` `pricing`, or the `model_info` a
   `"dialect": "litellm"` entry reads from its gateway's `/model/info` -- any
   backend whose listing carries a price in one of those shapes, a
   self-hosted one included;
3. a catalog that describes the provider's platform, which the `url`'s host
   names (`openrouter.ai`, `api.openai.com`, `api.anthropic.com`, ...): the
   fetched OpenRouter catalog for an entry on `openrouter.ai`, LiteLLM's
   catalog and `cost-rates.json` for the platform each entry names, a
   `litellm-proxy` source for the entries on its own host and port;
4. otherwise the turn is unpriced (`unknown`, `cost?`), never `$0`.

So a local or self-hosted server whose listing shows no price stays unpriced
until you give it a rate, whatever catalog its model id appears in. The full
rule and the host list are in the [cost-tracker
README](../plugins/server/cost-tracker/README.md#pricing).

### Metadata enrichment

A model's context window, output cap and `@effort` ladder each come from the
first of these that says something:

1. **the model's own config** (its `context_window_tokens`, `max_tokens`,
   `variants`);
2. **the entry's config** — its provider-level `context_window_tokens`,
   `max_tokens` and `variants`, applying to every model under it, listed
   ones included: anything you wrote beats anything fetched;
3. **the backend's listing**, on a `discover: true` entry — read by the
   backend's plugin (a dialect, for the `openai` backend). For the ladder, a
   listing that says the model has none (a reasoning toggle) counts as an
   answer;
4. **a metadata catalog** — a plugin that knows models it was not told
   about. Two are bundled, asked in this order, each filling only what the
   ones before left open: `metadata-modelsdev`
   ([models.dev](https://models.dev)), then `metadata-huggingface` (a
   self-hosted model's ladder, from its upstream repository's chat template
   on [Hugging Face](https://huggingface.co)). The ladder is one field: a
   model takes one catalog's rungs, never a mix.

A catalog only fills fields of a model the config already addresses (a static
model, or one the listing named); it never adds a model. It is asked once per
static model and once per listing fetch, and a catalog with no answer (it
does not know the model, the id is ambiguous) changes nothing. A catalog
with no data yet (offline, a failed download) is asked again: a static model
at its next resolve, a listed one when a catalog's download lands (see below)
or by fetching the listing again at the next resolve of the provider's models
(no more often than the discovery retry interval) -- a model resolved during
an outage is not left without its metadata until a restart. Meanwhile a
known `@effort` word of a static model is taken on trust, as at a session
start (below), rather than refused as unknown. The first lookup waits for the catalog's data (for
`metadata-modelsdev`, its first download, once per machine). Starting a
session never asks the catalog: it runs on what an earlier lookup filled in,
else on the model as configured (a known `@effort` word of a model whose
ladder nothing has recorded yet is taken on trust, as for a discovered
model). After each
listing fetch the server log says, per provider, which fields the catalog
filled and for how many models (nothing is logged when it filled nothing).
`"metadata": false` on an entry turns this off for it; a catalog plugin
disabled is not asked (both disabled: nothing is).

**When a fetch lands.** Listings, the catalogs' downloads and the price
lists all complete in the background; the status bar shows `fetching model
metadata` meanwhile. When one lands, the server asks the catalogs again
about the static models they answered before, on entries without
`discover` (a changed answer replaces the old one, a model the catalog
dropped loses what it filled), and fills what a `discover` entry's listing
still lacks because a catalog had no data when this server fetched it --
without listing it again (what was filled before is renewed at the listing's
next refresh; a listing read from the discovery cache waits for this server's
own fetch of it); an open `/model` picker lists again (its
filter and selection kept), and every running session whose model's
window, output cap, effort parameters or listed prices changed takes them
at its next turn boundary -- at once when idle; a turn already running
finishes on the limits it started with -- and its `tokens` segment shows
the new window. A session never changes model this way, and a limit the
new answer no longer gives (a model dropped from a listing or a catalog)
keeps the value the session ran with. The TUI's start, which refreshes stale listings
(`server.discovery_warmup`), also fills the metadata of the static models
of entries without `discover` once the listings are in, so their windows show without a `/model`; a headless
run still never fetches.

**`metadata-modelsdev`** reads `https://models.dev/api.json`: nothing at
startup, the whole catalog at the first lookup (~7.5 MB, fetched compressed,
~0.9 MB), its translated index kept in `<data dir>/plugins/metadata-modelsdev/catalog.json`
(~1.3 MB) and refreshed in the background once
it is older than `refresh_hours` (the stored copy answers meanwhile). The
refresh is conditional on the stored copy's `ETag` / `Last-Modified`: an
unchanged catalog costs a `304` and no download, and restarts the copy's age. Offline or on a failed download, the stored
copy stays in force; with none, lookups have no data yet (one warning in the
server log; the models are asked about again, as above) and the download is
tried again ten minutes later. Which models.dev
table answers: the entry's `metadata_provider`; else the one whose API URL is
the entry's `url` (`https://openrouter.ai/api/v1` reads models.dev's
`openrouter` table: that platform's own limits); else every table, where
copies of one model listed by several platforms count once, with the
original's numbers, and different models under one id answer nothing unless
their numbers agree (a warning names them, once). An effort ladder is the model's
`reasoning_options` effort values; a reasoning toggle or token budget is no
ladder. `plugins.d/metadata-modelsdev.json`, read at startup:

| Key | Type | Default |
|---|---|---|
| `refresh_hours` | int | `24` — age at which the stored catalog is downloaded again (at least 1) |
| `fetch_timeout_ms` | int | `30000` — bound on one download (the first lookup with nothing stored waits for it) |

**`metadata-huggingface`** answers only for a model whose listing names its
weights — today a `llamacpp` dialect entry's: a router's `--model` file
(`Qwen3.5-4B-IQ4_XS.gguf`) or `--hf-repo`, or a single-model server's id when
it is the model file — never by a model id, which on a local server is an
alias. It takes the quantization labels off the name (`Qwen3.5-4B`), finds
the Hugging Face repository of exactly that name (the most downloaded one
that is not a quantization or adapter of another; none of that name: no
answer), and reads its chat template: one that switches thinking off on
`enable_thinking` gives the model `@none`; one that tells `reasoning_effort`
values apart (compares them, or tests them against a list or dict it set
once — Muse-Glimmer's — or compares a name it set to the effort —
NemoChonk's) gives those rungs. A template that only passes the effort
through (gpt-oss's) names no values and gives none — nothing is guessed. An
upstream with no chat template (Mistral's format) is read through its most
downloaded GGUF copy of the same name that declares itself a quantization
of it alone: the template Hugging Face extracted, from the API — no model
file is ever downloaded. It gives no window or cap. Nothing happens at
startup; a model is looked up at the first listing fetch that needs its
ladder (two to four small API requests), its answer kept in
`<data dir>/plugins/metadata-huggingface/answers.json` and checked again,
conditionally on its `ETag`, once older than `refresh_hours`. Offline or
rate-limited, a stored answer stays in force; with none, the model has no
data yet (asked again, as above), and nothing is asked for ten minutes.
Public repositories only; no token. `plugins.d/metadata-huggingface.json`,
read at startup:

| Key | Type | Default |
|---|---|---|
| `refresh_hours` | int | `168` — age at which a stored answer is checked again (at least 1) |
| `fetch_timeout_ms` | int | `10000` — bound on one request |

### Per model (`models.<name>`)

| Field | Required | Notes |
|---|---|---|
| `context_window_tokens` | no | the one field whose staleness disables compaction — set it. Model value wins over the provider default |
| `max_tokens` | no | inherits from provider when absent |
| `parameters` | no | **replaces** the provider's `parameters` when present |
| `variants` | no | effort variants of THIS model (replaces the provider-level recipe) — see below |
| `token_counter` | no | replaces the provider's `token_counter`; `""` counts nothing for this model. Its `@effort` variants take it |

The model *key* is sent on the wire verbatim as the request's `model` field —
it must be the backend's real model id, unlike the provider name which is
yours to choose.

### Reasoning-effort variants

One model, several thinking efforts. A `variants` block — on a model, or on the
provider for all its models — synthesizes sibling models addressed as
`<provider>/<model>@<name>`: same connection, **same wire model id** (the
`@suffix` is addressing only, never sent), different reasoning parameters. They
appear in `/model`, `--model`, and `/think` like any model.

Two spellings, one key (JSON's array/object distinction separates them, the
same list-or-map convention the skills plugin's slice uses):

```json
"claude-opus-4-5": {
  "context_window_tokens": 200000,
  "max_tokens": 32000,
  "variants": ["low", "medium", "xhigh"]
}
```

```json
"z-ai/glm-5.3-flash": {
  "context_window_tokens": 1310720,
  "variants": {
    "deep": { "parameters": { "reasoning": { "effort": "high", "max_tokens": 32768 } } },
    "lean": { "parameters": { "reasoning_effort": "low" }, "max_tokens": 16384 }
  }
}
```

- **List form** — known effort names: `low`, `medium`, `high`, `xhigh`, `max`,
  `minimal`, `none`. Wire parameters are derived per backend: `anthropic`
  entries follow the model's capability report (discovery's, or a static
  entry's `"thinking": "adaptive" | "budget" | "none"`; unreported counts as
  adaptive): an adaptive model gets `thinking: {type: "adaptive"}` plus
  `output_config: {effort: "<name>"}` (an effort the model does not take
  steps down to the nearest lower one), a budget-only model (Haiku 4.5 and
  older) `thinking: {type: "enabled", budget_tokens: N}` from a fixed
  per-name scale (low 4096, medium 8192, high 16384, xhigh 32768, max 65536;
  clamped to leave 1k of `max_tokens` for output — the API rejects
  `budget_tokens >= max_tokens`); `none` omits thinking; `minimal` is refused
  (plugins/server/provider-anthropic/README.md);
  everything else gets `reasoning_effort: "<name>"` (`xhigh`/`max` send
  `high`, the top of OpenAI's ladder; `none` sends `minimal`, the lowest rung
  every backend accepts).
  An unknown name is a parse error naming the valid ones.
- **Map form** — per-variant bodies: `parameters` (passed
  through verbatim, model-parameter rules apply), plus optional
  variant-scoped `max_tokens` and `context_window_tokens`. Any other key in a
  variant body is a parse error.
- **Discovery** — a provider-level `variants` block is the recipe for every
  model a `discover: true` entry lists that advertises an effort ladder
  (read by the backend's plugin, e.g. the `openrouter` dialect's
  `reasoning.supported_efforts`). With no recipe,
  discovery autodetects: each such model gets its OWN advertised ladder
  verbatim (`z-ai/glm-5.3-flash` → `@max`, `@high`, `@low` with no config); a
  model advertising no ladder gets none. An entry-level or model-level recipe
  overrides the ladder — an explicit empty one (`"variants": []`) opts out of
  autodetection — and a static model on a discover entry that declares
  no variants of its own picks the ladder up too (its parameters ride along).
  Each backend plugin reads its own shape: `provider-anthropic` the model's
  capability report, and `provider-openai` asks the entry's dialect — the
  `openrouter` one reads `reasoning.supported_efforts` (a `reasoning` object
  without it is a toggle: no ladder), the `litellm` one a LiteLLM proxy's
  `/model/info` row (`supports_reasoning: true` grants
  `low`/`medium`/`high`, `supports_<name>_reasoning_effort` flags add or
  withdraw single rungs, `supports_reasoning: false` means no ladder), the
  `llamacpp` one the server's own reasoning settings (`--reasoning off`,
  `--reasoning-effort <level>`, or either through `--chat-template-kwargs`
  on a router's command line: no ladder). A rung
  the dialect advertises is sent verbatim (`reasoning_effort: "xhigh"`)
  instead of the generic fold; the `llamacpp` dialect sends every rung
  verbatim, and `@none` as `chat_template_kwargs: {"enable_thinking": false}`
  (with `reasoning_effort: "none"`), replacing the entry's own
  `parameters.chat_template_kwargs` on that variant. A model its backend says nothing about takes
  a metadata catalog's ladder ([Metadata enrichment](#metadata-enrichment)).
- **Filtering** — `whitelist`/`blacklist` match the BASE model id: hiding a
  model hides its variants.
- **`/think`** — switches the current session: bare `/think` lists the active
  model's variants (`*` marks the current one), `/think <variant>` switches
  (persisted like `/model`, so it survives `/agent` and resume), `/think off`
  returns to the base model.

---

## Secrets

Every config field that carries a key — providers.json `api_key`, and the
plugin settings that send one (`tools-web`'s
`search.api_key`, `decision-advisor`'s `api_key`) — takes the same reference:

| Reference | Resolves to | When it is read |
|---|---|---|
| `"secret:NAME"` | `NAME` in the data dir's `secrets.json` | at every use: `/secret set` reaches the next request, no restart |
| `"secret:a:b"` (a name with `:`) | refused at startup, naming `secret:NAME`: no stored name holds `:` | — |
| `"env:NAME"` | the environment variable | once, at startup; unset → startup warning, each use fails |
| `"word:..."` (any other letters-only scheme) | refused at startup — a typo'd scheme like `secrets:` is never sent as the key; store a literal of that shape with `/secret set` | — |
| anything else | the literal key | — |

A stored secret is reached only by naming it: nothing is picked up
implicitly, so an entry with no `api_key` sends no key. A `secret:` reference
that is not stored yet, or an `env:` variable that is unset, is a startup
**warning**, and each use fails naming the fix.

`secrets.json` is written by `/secret` (or by hand; it is re-read on use).
Every entry must be an object with a string `value` and an optional `hosts`
list; anything else (a bare string, `hosts` given as a string) is an error,
never skipped — a skipped `hosts` would let a host-bound key go anywhere:

```json
{ "anthropic":  { "value": "sk-...", "hosts": ["api.anthropic.com"] },
  "embeddings": { "value": "..." } }
```

`hosts` (optional) binds where the secret may be sent: each entry is a host or
`host:port`, matched against the destination URL (no port = any port). A
destination that matches none is refused, so an entry redirected elsewhere
cannot carry the key there. Without `hosts`, the explicit reference is the
consent.

```
/secret set <name> <value> [--host <host[:port]>]...   replace the entry
/secret import [--type <format>] <path>              store a key file a service handed out
/secret list                                         names and hosts, never values
/secret delete <name>
```

### Importing a key file

`/secret import <path>` reads a credential file a service hands out (Brave
Search API's dashboard download, for example) and stores the key it holds,
with the host binding the file implies. The formats come from plugins
(`search-brave` reads Brave's; `search-searxng` reads a `SEARXNG_URL`/
`SEARXNG_USER`/`SEARXNG_PASSWORD` or `SEARXNG_TOKEN` env file), and each
file's format is detected:

```
/secret import ~/Downloads/brave-api-key.json
imported /home/me/Downloads/brave-api-key.json as brave: stored secret 'brave' -- reference it as secret:brave
bound to hosts: api.search.brave.com
To search with it, select the brave backend in tools-web:
  minimal plugin set tools-web search.backend brave
  ...
```

- **The path.** `~/` is your home directory. A relative path is under the
  session's project directory; on a tab with no session, give an absolute or
  `~/` path. Files over 64 KiB are refused.
- **JSON or dotenv.** A file that opens with `{` or `[` is read as JSON.
  Anything else is read as dotenv, `KEY=VALUE` lines, into an object of
  strings that the formats read the same way:
  - `KEY` is `[A-Za-z_][A-Za-z0-9_]*`, optionally after `export `. Blank
    lines and `#` comments are skipped. Lines end with LF or CRLF; a lone
    CR refuses the file.
  - A value in single quotes is literal. In double quotes, `\"`, `\\` and
    `\n` are unescaped, and other backslashes are kept. Only whitespace or a
    `#` comment may follow the closing quote.
  - An unquoted value ends at a ` #` comment, and surrounding whitespace is
    trimmed (`a#b` keeps its `#`).
  - When a key repeats, the last one wins.

  Any other line refuses the whole file. The error names the line number and
  the key, never a value:

  ```
  /home/me/searxng.env is neither JSON nor dotenv (line 3 (SEARXNG_PASSWORD): the double quote is not closed)
  ```
- **Detection.** Every loaded format is asked whether the file is its own.
  Exactly one must say yes. When none does, or several do, nothing is
  stored, and the message lists the candidates (or every known format):

  ```
  Could not automatically detect the format of the file.
  The following formats were found compatible: brave, other.
  Please use /secret import --type <selected-format> key.json to import this configuration
  ```
- **`--type <format>`** skips detection and reads the file as that format;
  it goes before the path or after it (`/secret import key.json --type
  brave`). An unknown format lists the known ones, and a file the format
  cannot read is refused with its reason. `--type brave` still refuses a
  file whose `base_url` is not on `api.search.brave.com`, and `--type
  searxng` an `http://` URL on a public host.
- **Storing** follows `/secret set`: an existing secret of the same name is
  replaced, binding included (the message says so). The key is never shown,
  and neither is the file's content in an error.
- After storing, the format prints the steps that finish its setup: for
  Brave, the `minimal plugin set` lines that select the backend, and a reminder
  to delete the downloaded file. A Brave key whose `expires_at` has passed is
  refused. For SearXNG, the same lines with the matching
  `search.options` auth, and a reminder that the instance must list `json` in
  its `search.formats`.

---

## Permissions

There is no central permission file. **Every tool's rule belongs to the plugin
that registers it**, because only that plugin knows what its tools touch: a
path for the fs tools, a command line for `bash`, a host for the web tools, a
server for MCP tools. Core owns the machinery — resolving the rules, the
folds that can only narrow, the prompt — and none of the rules.

Mode vocabulary:

- **Permission mode** (what a rule assigns): `"allow"` | `"ask"` | `"deny"`
- **Run mode** (how a session treats the rules): `"normal"` | `"bypass"` |
  `"allow-only"` — `settings.json` [`permissions.*`](#permissions-run-mode-and-advisor)

### Defaults and presets

Each plugin's tools are decided in three places, the more specific winning:

1. **The plugin's defaults** — declared in one file, the plugin's
   `permission.hpp`; summarized in the table below and in each plugin's
   README. They alone are enough: every bundled preset works with no
   permission written anywhere else. Core registers no tool of its own.
2. **Changed defaults** — rarely needed: the `"permissions"` member of
   `plugins.d/<plugin>.json` redefines the plugin's defaults, stricter or
   looser, for every agent:

   ```json
   {
     "max_output_bytes": 65536,
     "permissions": { "default": "ask", "allow": ["git status", "git diff *"] }
   }
   ```

   Core lifts this member out before the plugin's own parser sees the file,
   so it is valid in any plugin's file, is checked against that plugin's
   rules instead, and shows up as a `permissions` field on the plugin's
   `/config` form (applied at the next server start).
3. **The preset** — what you normally write, and what wins: the
   `permissions` of the plugin's `plugins:` entry in `agents/<name>.md`
   ([agents/](#agents-and-prompts)), in the same shape; a rule for one tool
   sits in it under the tool's name:

   ```yaml
   plugins:
     tools-bash:
       permissions: {bash: allow}
     tools-fs:
       permissions: {write: deny, edit: deny}
   ```

**A key a preset sets replaces the default for that key** — lists are
never merged, so what a preset writes for `deny` is the whole deny list.
Keys resolve independently: a preset that sets only `allow` keeps the
default `deny`. A key `plugins.d` sets replaces the plugin's default for it
the same way. Within one place a tool-level key beats the plugin-level one.
So for each key the order is: preset tool key, preset plugin key,
`plugins.d` tool key, `plugins.d` plugin key, `permission.hpp`.

On top of that answer, core folds in what can **only narrow**, then the run
mode and the answerers, in this order:

- a **project-local preset** (`<project>/.minimal/agents/`, even in a trusted
  directory) can only narrow what the defaults give (`permission.hpp` as any
  `plugins.d` file changed them): its answer is folded most-restrictively
  with what the defaults alone answer, so it may tighten them, never loosen
  them;
- a path outside the project folds in the tool's `out_of_workdir` rule --
  the one step that can also stand aside: for a tool that only reads (`read`, `grep`, `grep_files`, `glob`,
  bash's `bash_read`), under a **read root**: a directory a plugin's own
  content lives in, which the model is pointed at (the skills plugin's skill
  directories, the memory plugin's entry directories; a project's only once
  it is trusted). There `out_of_workdir`'s default mode does not apply; its
  patterns, and the tool's own, still do, so a `deny` you write wins.
  Disabling the plugin removes its roots;
- a tool's own per-call narrowing (the `skill` tool asks for `ask` skills);
- the **run mode** wraps the result: `bypass` turns ask into allow (never
  touching a deny), `allow-only` turns ask into deny. With the bundled
  `permissions-brief` plugin, every session also gets a **Permissions**
  section in its system context, rendered once from these same rules, so the
  model does not find the edges by being denied: under `allow-only` (every
  `minimal run` without `--dangerously-bypass`) what each offered tool may
  do, in any other run mode only what is denied outright (an ask reaches the
  user there), and no section when nothing is;
- then a `core.pre_tool_use` hook may veto, a grant held for the run may
  answer an ask, then the advisor, and last the human. A grant is what a
  prompt's "allow … · this run" ticks: held in memory for the run -- the
  session, its subagents and theirs -- until its last session ends: one
  approval covers the same ask in every session of the run, never one in
  another run (each member of a run group is a run of its own), and never
  a deny or an `ask` pattern. A question another session of the run is
  already waiting on, which the new grant covers, is answered with it and
  leaves the prompt (the approvals list too). A prompt offers only grants
  that could answer it: one no grant covers (an `ask` pattern's, a file a
  command reads or writes outside what is allowed, such as bash's `ls /`)
  offers none, just allow once and deny.

A registered tool no plugin declares rules for asks on every call (a startup
warning names it).

### The standard slice

Most plugins declare their defaults as a permission *spec*
(`minimal/tools/permission_spec.hpp`, whose header comment is the
authoritative description) and take this slice shape, the same in
`plugins.d` and in a preset:

| Key | Value | Notes |
|---|---|---|
| (the whole slice as a string) | mode | `"ask"` is shorthand for `{"default": "ask"}` |
| `default` | mode | the mode when no pattern rule wins |
| `allow`, `ask`, `deny` | glob or list of globs | pattern rules; only for tools whose calls have a subject — a path (`read`, `write`, `edit`, `grep`, `grep_files`, `glob`) or a command line (`bash`) |
| `out_of_workdir` | mode, or `{default, allow, ask, deny}` | the rule for paths outside the project root; its globs match the canonical **absolute** path. Path tools only. One key: the place that sets it sets all of it |
| `<tool>` | mode, or an object with the keys above | one tool of this plugin (`{"write": "deny"}`); beats the plugin-level keys set in the same place |

An unknown key, a pattern list on a tool that takes none, or `out_of_workdir`
on a plugin with no path tool is an error naming the key — a typo never
silently stops protecting anything.

**Which pattern wins.** Among the rules that match a subject a `deny` wins
outright; otherwise the most **specific** rule wins (most literal characters;
a tie goes to the stricter), so `"default": "deny"` + `"allow": ["git
status"]` carves out exactly that command, and `"ask": ["git *"]` + `"allow":
["git status"]` allows `git status` and asks for the rest. No match leaves
`default`. Path tools match the canonical absolute path, so write `**/.env`,
not `.env`. An `ask` pattern is never satisfied by a grant: a held
grant on `/usr/bin/git` does not carry `git push --force` past `"ask": ["git
push *"]`.

Glob syntax: `*` and `?` stay within one path component, `**` crosses them,
`\` escapes, and a pattern matches the whole subject. For bash command lines
`/` is an ordinary character (so `git *` covers `git status src/x.cpp`); for
paths it is a component boundary, and `dir/**` covers `dir` itself as well as
everything under it (`/tmp/**` allows `ls /tmp`). On a path, a `deny` pattern also matches
regardless of ASCII case (`**/.env` denies `.ENV`: a case-insensitive
filesystem, the macOS and Windows default, opens the same file), and so does
an `ask` pattern unless the rule's `default` is `deny`; an `allow` matches
only as written.

**Bash stages.** The scanner (tree-sitter-bash) decomposes the command line
into one subject per `command` node — pipeline stages, `;`/`&&`/`||` list
members, subshell and `$(...)` bodies — plus one per statement that sets the
shell's variables (`export X=y`, `X=y`, `unset X`). A stage is the command's
words without its redirects, wherever they sit: `> /dev/null rm -rf /` stages
as `rm -rf /`, `sh <<< "$s"` as `sh`. An **env prefix stays in the stage**:
`GIT_EXTERNAL_DIFF=x git diff` makes git run `x`, so it does not match `git
diff *` — allowing a prefixed command takes a pattern that spells the
assignment (`"GIT_PAGER=cat git log *"`), and otherwise it gets the rule's
default. Rules apply per mode:

- **allow**: a conjunction — *every* stage must be won by an allow rule, or
  no allow applies at all. `"git status" + "wc *"` covers `git status | wc
  -l`; `git status | tee out` prompts (the `tee` stage is uncovered). An
  allow rule cannot match through a whole-line prefix: `git diff; make
  install` never rides `git diff *`. A **filter on a pipe** needs no allow:
  `grep`, `head`, `tail`, `wc`, `sort`, `uniq` or `cut` after a pipeline's
  first stage, with no env prefix, reading only its standard input (no file
  operand, no option that reads a file, writes one or runs a program), as
  in `git log | grep fix | head -n 5`.
- **ask / deny**: match the whole line **or any stage** — `"rm *"` in `deny`
  denies `ls | rm -rf /` even though `ls` matches nothing.

Inert redirects (`2>/dev/null`, `2> /dev/null`, `2>&1`, `2>&-`, `<
/dev/null`) do not affect matching: on a command the scanner reads in full
they are cut from the whole line too, so `git diff HEAD 2> /dev/null` does
not read as a `/…` argument. A real
output redirect (`>`, `>>`, `&>`, `2>` to a path) is a **write**, judged by
the `bash_redirect` rule against its target's canonical absolute path (and
`out_of_workdir` outside the project): `jq . in.json > out/x.json` passes when
`"jq *"` allows the stage AND `bash_redirect: {allow: ["**/out/**"]}` allows
the target. A target in the project no `bash_redirect` pattern matches gets
`bash`'s mode — its `default`, not the answer an allow pattern gave the
command: under `review` (`default: ask`) `git diff > out.txt` asks though
`git diff` is allowed. One outside the project asks (its `out_of_workdir`, as for `write`) even under
`bash: allow`, or is denied where `bash` is. `bash_redirect`
takes only its own keys, never the plugin-level command globs, but the
plugin-level `out_of_workdir` applies to it. A redirect that is not
allowed outright is never covered by a grant. A target the shell
computes (`> $OUT`, `> ~/x`, `> *.log`, `> {a,b}`) could be anywhere: it is
judged as a write outside the project to an unknown path — so it asks even
under `bash: allow` (its `out_of_workdir`) — and no allow rule acts on the
command. The literal targets beside it are still judged each on its own, so
`echo a > .env && echo b > $OUT` is denied for `.env`. A relative target is
judged where the command starts (the session's cwd): a `cd` in the command
is not followed (`cd /tmp && echo x > f` is judged as `f` there). The output files
of the readers below are writes too: `sort -o f`, `sort -T d`, `uniq in out`, `find
-fprint f`, and find's `-delete` as a write of its start paths.

A file a command **names as a read** is judged by the `bash_read` rule as
the `read` tool judges a path: an input redirect's target (`head < f`), and
the path operands of the programs the scanner knows only read — `cat`,
`grep`, `head`, `tail`, `wc`, `ls`, `find`, `sort`, `uniq`, `cut` (`grep -r
x src` reads `src`; `ls` and `find` with no path read the working directory;
options, patterns and counts are not paths; a reader's operand starting `~/` is under the session's
`$HOME`). In the project it is allowed and the dotenv files are denied. A
path named outside the project (`cat ../other/x`, `ls ~`, `find / -name x`)
folds in `out_of_workdir`: **ask** by default, as for the `read` tool, and
**deny** in the bundled read-only presets, the temp dir and the read roots
aside -- crawling the machine is not normal work. A path the shell computes (`cat "$F"`, `cat ../*`, `cat .e*`,
`wc -l $(git ls-files)`; a wildcard in the last component, `src/*.cpp`, is
judged by its directory) cannot be placed: it is refused where
`out_of_workdir` denies, and otherwise runs, since asking about every
computed path would stall everyday commands. A
**recursive read** is judged as a read of the directory it names, and
nothing under it is enumerated (`grep -r x .env` is denied; `grep -rn x .`
in a project holding a `.env` is not): the `grep` tool is the protected
route for a search, judging each file it opens. For ask/deny rules every
recursive grep — `-R`, `-nr`, `--recursive`, `-d recurse`, a flag after the
pattern — is also spelled `grep -r <operands>`, so one `"grep -r*"` names
them all. `bash_read` takes only its own keys, never bash's plugin-level
command globs, but the plugin-level `out_of_workdir` applies to it as to
`bash_redirect`.

**Known limits.** The bash rules judge what a command names, not what it may
reach — a guard against mistakes, kept small on purpose, not a sandbox (see
the tools-bash README, "Known limits"). Not seen: what a program reads or
writes by itself (`python x.py /etc/hosts`, `cp`, `tee`); a reader behind a
wrapper (`env cat f`, `xargs grep x`) or run by find's `-exec`; a reader's
rarer options (`--files0-from`, sort's `--compress-program`, an abbreviated
long option -- on a pipe, a long option makes the reader a stage that
needs an allow; the bundled read-only presets allow no reader); the directory a `cd` moves to; what a computed word expands
to (`cat "$F"` runs in a working preset wherever `$F` points, a dotenv
file included, and so does `cat .e*` or `head < ~/x`: only a path the
command names is judged, and a write option, find action or uniq output a
computed word may carry, `sort $OPTS f`, `find . $ACTIONS` or `uniq f $OUT`,
is not seen); what lies
under a directory a recursive read is given; a symlink, judged where it resolves (a link out of a skill
directory leaves the read root). The protected routes for files are the `read`, `grep`, `grep_files`
and `glob` tools.

A word the shell brace-expands (`{a,b}`) or an **incomplete** parse
(`$X args`, `eval "$CMD"`, also after a wrapper: `command eval …`; `trap
'…' EXIT`; `alias x='…'`; `env -S '…'`) also makes allow rules inert for the whole command,
while ask/deny rules still match the line and every stage. `time`/`coproc` in
the command slot are demoted (their real program is the stage, `time`'s
`-p` goes with it -- `time -p rm x` stages `rm x` -- and a
`NAME=value` after them is its env prefix: `time FOO=1 sudo x`); a quoted
spelling (`'time' make`) is not a keyword and stays in the stage. **ask/deny rules also see normalized
spellings** of every stage — the stage without its env prefix, words
unquoted (`$'…'` and `$"…"` too, a backslash-newline joined), the program by its basename, and wrapper programs (`sudo`, `env`,
`command`, `builtin`, `exec`, `nice`, `nohup`, `time`, `timeout`, `stdbuf`,
`ionice`, `xargs`) peeled off with their flags (`command -v x` only looks `x`
up, so it is not peeled; `env -S '…'` is peeled into the command line it
splits), git's global options dropped before its
subcommand, and a shell given no script — no `-c`, no script file (`sh -x`,
`bash -eu`, `sh -s arg`) — as the bare shell — so a `"rm *"` deny also
catches `FOO=1 rm x`, `/bin/rm x`, `'rm' x`, `\rm x`, `sudo rm x` and
`ls | xargs rm -f`, `"git push*"` catches `git -C dir push` and
`git --exec-path=x push`, and `"sh"` catches `curl … | sh -x`. Allow
rules never see these spellings (they could only widen through them). Still
a guardrail against mistakes, not a boundary: `sh -c 'rm x'` and `$(echo rm)
x` stay out of reach of any string rule, and rules judge the
command text, not the shell's environment — a variable a program reads (from
the seeded env, or exported by an earlier call the session's rules allowed)
is not in the text.

**Walks honor path rules per file.** A path rule is matched against the path a
call names, and for `grep`/`grep_files`/`glob` that is the directory the walk starts from.
So the rules for those tools are also applied to **every file the walk
reaches**. A file is withheld when its rules are stricter than the call's own:
a `deny` match, or an `ask` match (a walk cannot prompt for each file). The
output says how many were withheld. To reach one, name the file itself as the
call's `path`; that call prompts, or is denied, like any other. The dotenv
defaults work the same way, so `grep` over `.` never reads `.env`. A tool with
no pattern rules pays nothing for this.

### Defaults, per plugin

The authoritative values are each plugin's `permission.hpp`; its README
lists the keys.

| Plugin | Tool | Default | Patterns match | Notes |
|---|---|---|---|---|
| `tools-fs` | `read` | allow | path | `out_of_workdir`: ask. Denies `**/.env`, `**/.env.*` |
| | `write`, `edit` | ask | path | same |
| `tools-search` | `grep`, `grep_files` | allow | path | `out_of_workdir`: ask. Denies `**/.env`, `**/.env.*` |
| | `glob` | allow | path | `out_of_workdir`: ask. No dotenv deny: glob lists names, never content |
| `tools-bash` | `bash` | ask | command line and stages | no `out_of_workdir`: what a command touches cannot be known |
| | `bash_redirect` | bash's mode | path | a rule, not a tool: judges each file a command writes with `>`, `>>`, `>|`, `&>` (on any fd) ([Bash stages](#the-standard-slice)). Patterns match the target's canonical absolute path; outside the project, `out_of_workdir` (ask, or bash's mode where stricter) folds in, even when bash is allowed; a target the shell computes (`> ~/x`, `> $OUT`) is judged as outside. Denies `**/.env`, `**/.env.*` as for `write` |
| | `bash_read` | allow | path | a rule, not a tool: judges each file a command names as a read — an input redirect's target, the path operands of `cat`, `grep`, `head`, `tail`, `wc`, `ls`, `find`, `sort`, `uniq`, `cut` ([Bash stages](#the-standard-slice)) — the paths the command names, not every file it may reach (`grep -r`'s directory, not what is under it). Patterns match the canonical absolute path; denies `**/.env`, `**/.env.*`; outside the project `out_of_workdir` (ask) folds in; a path the shell computes is refused only where that denies. Reads only: lifted in a read root. Takes only its own keys, and the plugin-level `out_of_workdir` |
| `tools-python` | `python_exec`, `python_interrupt`, `python_restart`, `python_input` | ask | — | |
| | `python_tasks`, `python_output` | allow | — | reading what a run printed changes nothing |
| `memory` | `memory_read` | allow | — | |
| | `memory_save`, `memory_forget` | allow | — | the agent's own memory: each entry is a file `/memory` shows and deletes |
| `checklist` | `checklist_set`, `checklist_update`, `checklist_view` | allow | — | |
| `tool-ask` | `ask_user` | allow | — | the question already is a prompt |
| `node` | `submit_result`, `report_failure` | allow | — | a node preset (one whose `node` options declare `output_schema`) gets both without listing them in `enabled_tools`; a `deny` still refuses the calls |
| `tasks` | `wait_tasks`, `wait_task` | allow | — | waiting changes nothing outside the turn |
| `signals-message` | `message_session` | allow | — | the message only lands in the recipient's conversation, framed with its sender |
| | `search_sessions` | allow | — | listing sessions changes nothing |
| `scheduler` | `schedule_prompt_after`, `schedule_prompt_at`, `schedule_recurring_prompt` | allow | — | the prompt comes back to the same session, whose turn is gated then as now; what it adds is a later turn, capped per session and per server |
| | `list_schedules`, `cancel_schedule` | allow | — | a session's own schedules |
| `subagents` | `spawn_subagent` | ask, naming the target | per target preset | its own slice, below; a preset's list allows the targets it names and denies every other |
| `tools-web` | `web_fetch`, `web_search` | ask | per host | its own slice, below |
| `mcp` | `mcp__<server>__<tool>` | ask | per server / tool | its own slice, below |
| `sdk-tools` | `sdk__<toolset>__<tool>` | allow | per toolset / tool | its own slice, below |
| `skills` | `skill` | `{"@learned": "allow"}` | per skill | its own slice, below; a skill no rule names is denied |

The dotenv denies are the default **`deny` list**: a preset (or `plugins.d`)
that sets `deny` replaces them, so repeat `"**/.env", "**/.env.*"` in your list to keep them
(the bundled `plan`, `review` and `review-lead` presets do, for `write` and
`edit`).

The bundled presets set their own slices over these defaults, so that each
one's normal work runs without a prompt (`tests/bundled_presets_acceptance_test.cpp`
holds each preset to it, under the shipped `settings.json` with no advisor):

| Preset | `write`, `edit` | `bash` |
|---|---|---|
| `helper` (the default), `build`, `general` | allow in the project; outside it, writes and reads (`read`, `grep`, `grep_files`, `glob`) ask, the temp dir aside; dotenv denied | allow, except a short deny list: `git push`, `git reset --hard`, `git clean -f` (also after git's global options), `sudo`/`su`/`doas`, `rm -r` of `/` (`/ --no-preserve-root`, `//`, `/*` too) or of the home dir itself (`~`, `~/`, `~/*`, `$HOME`; a project under it is not), a shell reading its script from stdin (`curl … \| sh`, `sh -x`, `sh -s`, `sh <<< …`), `mkfs`, `dd of=/dev/…`, `chmod -R 777 /…`, `shutdown`, `reboot`. A redirect outside the project, or to a path the shell computes (`> ~/x`, `> $OUT`), asks, as does a reader given a path outside it (`cat ../x`, `ls ~`, `find / …`); the temp dir aside. See below for what it does not cover |
| `review` | `.minimal/code-reviews/**` only | the read-only programs (below) run; anything else asks, except the read-only deny list (below) and any file outside the project, which are denied |
| `plan` | `.minimal/plans/**` only | the read-only programs; anything else is denied |
| `explore`, `review-node` | not offered | the read-only programs; anything else is denied |
| `review-lead` | `.minimal/code-reviews/**` only | the read-only programs, plus `minimal run --agent review-node --prompt-file .minimal/code-reviews/briefs/…` (the brief it wrote there; never with `..`, `--dangerously-bypass`, `--resume`, `--server`, `--workdir`, `--plugin-option` or a second `--agent`; a prompt or a second `--prompt-file` beside it matches the pattern, and the client refuses it, exit 64) and `sleep …`; the read-only deny list applies; anything else is denied |
| `research` | not offered | not offered: its tools are `web_fetch` and `web_search` (any host; `web_search` exists only with a search backend configured), `checklist_set`/`_update`/`_view`, and `read`/`grep`/`grep_files` of `.minimal/tool-output/**` only, where a long fetch is saved |

Outside the project the bundled presets agree across tools. Under `helper`,
`build` and `general` a read there asks -- through `read`, `grep`,
`grep_files`, `glob` and the paths bash's readers are given -- and so does a
write. In every read-only preset (`explore`, `plan`, `review`,
`review-lead`, `review-node`; `research` reads nothing of the disk but its
saved pages) it is denied (`out_of_workdir` with `default: deny`). Two
places outside are open to reads in all of them: the **system temp dir**,
which the presets allow by pattern (`/tmp/**`, `/private/tmp/**` and
`/private/var/folders/*/*/T/**`, where macOS resolves `/tmp` and the
per-user `$TMPDIR`), the working presets for writes too; and the **read
roots** of the skills and memory plugins (above). A `$TMPDIR` elsewhere is
one pattern more, in the preset's `out_of_workdir` (`tools-fs`,
`tools-search`, `tools-bash` at plugin level for redirects -- and for reads
unless `bash_read` sets its own, which then wins whole, as in the read-only
presets: add it there too), keeping the preset's own `default` -- `ask` in
the working presets, `deny` in the read-only ones:

```yaml
# a working preset (helper, build, general)
out_of_workdir: {default: ask, allow: ["/tmp/**", "/private/tmp/**", "/private/var/folders/*/*/T/**", "/scratch/tmp/**"]}
# a read-only preset (explore, plan, review, review-lead, review-node)
out_of_workdir: {default: deny, allow: ["/tmp/**", "/private/tmp/**", "/private/var/folders/*/*/T/**", "/scratch/tmp/**"]}
```

`helper` and `build` may spawn two children (`subagents: {permissions:
[explore, research]}}`): `explore`, and `research`, a read-only web
researcher that answers one question with sources and carries its web access
in its own preset — `helper` and `build` have no web tools; a child runs
under its own preset's tools, not its parent's. Without `web_fetch` (the
tools-web plugin disabled) `research` says it has no web access and stops
rather than answer from memory.

Under `helper`, `build` and `general` the preset trusts the model inside the
project: the deny list is a guard on the command line against obvious
mistakes, not a sandbox. It does not cover what a program writes by itself:
`tee`, `cp`, `mv`, `dd of=…`, an interpreter (`python -c …`), `rm -rf .git`,
`rm -rf *` or `git checkout .` run unasked, in the project or outside it — only
a shell redirect is judged as a write. Nor is it a network fence: `curl`,
`scp`, `ssh` run. A deny also matches the whole command line, so `rm -r x &&
ls /` is refused with `rm -r /`. Only an OS sandbox around the shell would
catch all of this, and minimal deliberately has none (ARCHITECTURE.md,
"Command patterns are not a sandbox").

The read-only presets read files with the `read`, `grep`, `grep_files` and
`glob` tools, so their bash runs no program that takes a path (`cat`, `ls`,
`find`, `grep x src`). The **read-only programs** are `pwd`, and `git`
`status`, `log`, `diff`, `show`, `blame`, `ls-files` and `rev-parse`, which
read the repository. Every stage of a pipeline must be one of them or a
filter on the pipe (`git log | grep fix | head -n 20`: `grep`, `head`,
`tail`, `wc`, `sort`, `uniq` or `cut` reading only the pipe, with short
options). `review` asks for anything else, and denies a **recursive read**
(`"grep -r*"`, `"find* -exec*"`, `"find* -ok*"`) outright: `bash_read`
judges only the directory it names, so the dotenv files under it would be
read. The **read-only deny
list** refuses git's options before its subcommand (`-C`, `-c`, `--git-dir`,
`--work-tree`, `--exec-path`, …: `git -*`) and its flags that write a file,
run another program or read a file it is given (`--output`, `--ext-diff`,
`--textconv`, `--no-index`, `-O`, `--pathspec-from-file`, blame's
`--contents`, `--ignore-revs-file` and `-S`, ls-files' `--exclude-from` and
`-X`). `git diff` with two paths, one of them outside the repository, implies
`--no-index`, so a `git diff` naming an absolute, `~`, `..`, `$…` or
backquoted path is denied too.

A stage with an env prefix (`VAR=x git diff`) or an `export` matches no
allow, nor does a command with a word the shell brace-expands (`git diff
{/etc/passwd,a}` is two paths to git).
These are command-line rules, not a sandbox. Not caught: git shows what the
repository holds (`git show HEAD:.env` of a committed dotenv file), in a
project that is not a git repository `git diff a b` comparing two files in
it, and a symlink the repository holds under `.minimal/code-reviews/briefs/`,
which review-lead's `--prompt-file` follows.

Nor do they reach the helpers a repository configures for itself, which git
runs with no option on the command line: `core.fsmonitor` (run by `git
status` and `git diff`), `diff.external`, a textconv driver
(`diff.<driver>.textconv`, chosen per path by `.gitattributes`), a filter
driver (`filter.<driver>.clean`, `smudge` or `process`) when git reads or
writes a worktree file, and hooks. They come from the repository's git
config and hooks directory and run as the user, so reviewing an untrusted
repository with a read-only preset runs programs that repository chose. This
is git's design: review an untrusted repository in an isolated environment
(a container or VM, or a throwaway user).

### Plugins with their own slice shape

Five plugins rule on something other than a path or a command and register
their own permission *model*, which owns its slice whole:

- **`tools-web`** — per host:
  `{"default": mode, "hosts": {"<glob>": mode}}`. Host globs match the whole
  host case-insensitively (`*` crosses dots); the most specific glob wins (a
  tie goes to the stricter), so `"*.example.com": "ask"` can carve out
  `"api.example.com": "allow"`. A preset's rule replaces the default for
  the same glob; distinct globs coexist. An unmatched host takes `default`
  (the preset's, else the one `plugins.d` sets), else **ask**. `web_fetch` is judged by
  its URL's host, `web_search` by the configured backend's host; a redirect
  to another host is handed back to the model as a new fetch, gated on its
  own. Details: the plugin's README.
- **`mcp`** — defaults (`plugins.d/mcp.json`): `{"default": mode,
  "transport": {"local": mode, "remote": mode}, "tools":
  {"mcp__<server>__<tool>": mode}, "signals": {"<channel>/<signal>" |
  "<channel>" | "*": mode}}`; preset: `{"servers": {"<server>": mode},
  "tools": {...}, "signals": {...}}`. A tool's mode is the preset's rule on
  its full name, else the preset's `servers` entry for its server; else the
  default's rule on its full name, else its server's transport (`local` =
  stdio, `remote` = http), else `default`, else **ask** -- the preset beats
  the defaults, as everywhere. `signals` gates `channels.json`
  notifications per receiving session (most specific key wins; no rule =
  delivered — subscribing was the consent). An MCP tool's permissions go in
  the `mcp` entry's `permissions`.
- **`skills`** — `{"<skill>" | "*" | "@learned": "allow" | "ask" | "deny" |
  "preload"}`, or a list (every entry `allow`). A skill's mode is its own
  entry, else `@learned` for a learned skill, else `*`, else deny; a preset's
  entry replaces the default for that name (a project-local preset's can
  only narrow what the default gives). Default `{"@learned":
  "allow"}`: the model may load what it taught itself, nothing else until a
  slice names it. See [Skill access](#agents-and-prompts).
- **`subagents`** — whether `spawn_subagent` may start a preset, per target
  preset key: `{"default": mode, "targets": {"<preset>": mode}}`, a mode
  alone (the default), or a list of the targets allowed, every other denied
  (`["explore", "research"]`; `"*"` in it allows every preset the operator's
  rules do not rule on, below them). The target is the call's `agent_preset`
  (always named) -- for a continue, the preset the child switches to. Unset,
  each start **asks**, naming the target. A preset's entry replaces the
  operator's rule for the same target (or the default) -- so a target your
  own preset lists starts without asking even where `plugins.d` asks or
  denies -- except that a project-local preset's only narrows: a
  repository's file may name children, never grant them. An approval names
  the target and offers no grant: each start is one decision. A preset
  writes it in its `subagents` entry's `permissions` (`plugins: {subagents:
  {permissions: [explore, research]}}`).
- **`sdk-tools`** — per toolset and tool a connected SDK program serves:
  defaults (`plugins.d`) `{"default": mode, "toolsets": {"<toolset>": mode},
  "tools": {"sdk__<toolset>__<tool>": mode}}`, preset `{"toolsets": {...},
  "tools": {...}}`. Each side answers with its most specific rule (tool, then
  toolset, then -- for the defaults -- `default`); a preset that rules on
  neither leaves the defaults' answer, and with no `default` set that is
  **allow**: the tools are the client's own code, which a preset opted into.
  A trusted preset's answer wins. The startup check warns about a rule naming
  a toolset no client has served on this server yet. Details: [plugins/server/sdk-tools/README.md](../plugins/server/sdk-tools/README.md).

A project-local preset only narrows the `tools-web`, `mcp`, `subagents`,
`sdk-tools` and `skills` rules: a skill entry it writes is clamped to what the defaults give
that name, and its `preload` counts as `allow` (it cannot put a skill in its
own prompt that the defaults only let the model load).

### Seeing what applies

Every permission prompt names the rule that decided it -- for a spec rule
and an MCP tool rule also where it is written (`preset: write=deny`,
``pattern `git push *`=ask``, `outside the project: …`, `project preset may
only narrow: …`, `run mode allow-only …`); a prompt also
names the plugin that owns the tool. A
denial goes to the server log in the same words. The model reads the same
rule without where it is written -- ``a rule denies `write` ``, ``pattern
`git push *`=deny``, `outside the project: …` -- so it knows whether
another approach is worth trying, but never sees a config file, preset or
setting name.
`/permissions` shows the session's run mode, every rule with where it came
from, each plugin model's own summary, and the grants held for the run
(the session, its subagents and theirs share them; another member of its
run group holds its own):

```
run mode: normal
bash=deny (preset), `git status`=allow, `git log *`=allow
read=allow (tools-fs default), `**/.env`=deny, `**/.env.*`=deny; outside the project=ask (tools-fs default)
write=ask (plugins.d/tools-fs.json), ...
```

`/permissions check <tool> <json-input>` dry-runs a call through
the real gate (e.g. `/permissions check bash {"command":"git push"}`);
`/permissions revoke <key>|all` drops grants -- for every session of the
run, as they were given.

### Upgrading from `permissions.json`

Earlier versions kept the rules in `permissions.json`, by tool *category*
(`read_only`, `file_write`, `execute`, `network`, `out_of_workdir`), and in
preset fields (`allowed_tools`, `permission_mode`, the `permission:`
block, `plugin_permissions`). Those are gone: a preset that still uses one
fails to load with an error naming the replacement, and `permissions.json` is
no longer read. `make install` converts the installing user's config dir
(see [Upgrading to 1.2](#upgrading-to-12)); to convert another one:

```sh
cmake --build build --target update-config   # first: replaces the bundled files you never edited
minimal-server --migrate-config --dry-run      # shows what would change
minimal-server --migrate-config
```

It rewrites the resolved config dir (set `MINIMAL_CONFIG_DIR` for another
one): `permissions.json` becomes `"permissions"` members in
`plugins.d/<plugin>.json` plus the `settings.json` `permissions` block
(`permissions.json` is renamed `permissions.json.pre-migrate`), and each
old-syntax `agents/*.md` is rewritten to `plugins:` entries (the later step
[One `plugins:` map per preset](#one-plugins-map-per-preset) gives them
their current shape) that keep every verdict the old rules gave (backed up as `<file>.pre-migrate`;
comments in its frontmatter are not carried over). Whatever cannot be
expressed exactly is reported, never silently dropped. The permission half
carries each rule onto the plugin that now governs it, so it needs the
plugins loaded: when none loads (a malformed `plugins.json`) it is skipped
with a warning that lists what the loader found, and every conversion that
needs no plugin still runs. `--dry-run` is accepted only with
`--migrate-config`.

---

## hooks.json

Hooks run shell commands at named hook points; `bundled/hooks.example.json` is
a commented template.

```json
{
  "default_timeout_ms": 10000,
  "hooks": [
    {
      "on": "core.pre_tool_use",
      "filter": { "tool_name": "bash" },
      "command": "~/bin/minimal-guards/check-bash.sh",
      "timeout_ms": 10000
    }
  ]
}
```

| Field | Required | Notes |
|---|---|---|
| `default_timeout_ms` | no | int, default `10000`; must be ≥ 0 (`0` = no budget; a cancellable emission can still be abandoned, an uncancellable one gets a 60 s floor) |
| `hooks` | no | array of actions |

Each action:

| Field | Required | Notes |
|---|---|---|
| `on` | **yes** | hook point name. Unknown/never-registered point → warning, not fatal |
| `command` | **yes** | run via `/bin/sh -c` with the JSON payload on stdin; never argv-interpolated |
| `timeout_ms` | no | int ≥ 0; default = `default_timeout_ms` |
| `filter` | no | object of string→string, exact-match, ANDed; only on fields the point declares filterable (a filter on any other field is a startup warning, and the action never runs) |

Any other field in an action is an error — including Claude Code's `matcher`,
which here is spelled `filter: {"tool_name": "..."}`.

Core hook points (plugins register more: `tools-bash.before_command`, and the
`subagents` plugin's `subagents.started` / `subagents.completed` below):

| Point | Filterable fields |
|---|---|
| `core.pre_tool_use` (veto-capable) | `tool_name`, `permission_key`, `plugin` (the plugin that owns the tool: `tools-bash`, `mcp` for every MCP tool, `""` for core's own) |
| `core.post_tool_use` | `tool_name`, `permission_key`, `plugin` |
| `core.user_prompt_submit` | — |
| `core.stop` | `stop_reason` |
| `core.session_created`, `core.session_ended` | — |
| `core.pre_compact`, `core.post_compact` | `trigger` |
| `core.permission_prompted` | `tool_name`, `permission_key`, `plugin` |

Plugin points of the bundled `subagents` plugin (observe-only):

| Point | Filterable fields | Payload |
|---|---|---|
| `subagents.started` | — | `parent_session_id` (the session whose call started the task: its owner while it runs), `child_session_id`, `continued` (a `session_id` continue, not a new child), `blocking`, `agent_preset`, `task` (a node preset's JSON task as its text) |
| `subagents.completed` | `stop_reason` | `child_session_id`, `stop_reason`, `hit_max_turns`, `is_error` (the parent's reading: a node's submitted result is not an error) |

They were `core.subagent_started` / `core.subagent_completed`; a hooks.json
still naming those warns that the point is unknown, and
`minimal-server --migrate-config` renames them.

`core.user_prompt_submit` carries `session_id`, `launched_by_session_id`
(empty when nothing launched the session), `depth` (above `0` for a child
session -- a subagent), `project_root` and `prompt`. It fires for every
prompt a person sends -- a new turn, and text sent while a turn runs -- in a
subagent's tab as anywhere else; `depth` is how a hook tells a subagent's
prompt apart. A subagent's task, which its parent's model wrote, never reaches
it. `core.session_created` and `core.session_ended` carry
`launched_by_session_id` and `depth` too. (They were `parent_session_id`
before store v17; a hook reading that key gets nothing now.)

A successful `core.post_compact` carries `folded_messages`,
`context_tokens_before` and `context_tokens_after` -- both the token
counter's figures for the whole context, so they compare; `0` with no
[token counter](#tokens) -- and `reported_tokens_before`, the
backend's own count of the last request's context (input + cache, the status
bar's basis; `0` when none was reported). A failed or skipped attempt carries
`error` or `skipped` instead.

**Exit codes:** `0` = pass. `2` = block the emission (veto-capable points
only; reason = first non-empty output line). Actions run in file order; on a
veto-capable point the first block skips the rest, on an observe-only point
every matching action runs. Anything else **fails open** and logs — a broken
hook never widens what the permission substrate allowed and never wedges the
session.

**Environment:** hook commands run with the server process's full environment
(no allowlist — unlike the `tools-bash` tool, which allowlists by default).
They also run as the server user with the server's working directory, so a
hook can read anything the server can; treat hook commands with the same care
as the server binary itself. Each action also gets `MINIMAL_SESSION_ID` and
`MINIMAL_GROUP_ID` (when the session is in a run group) of the session the
event is about -- for the lifecycle points (`core.session_created`,
`core.session_ended`, `core.stop`, `core.post_tool_use`) as for the rest.

---

## mcps.json

Top-level **array** of MCP server entries. File-level error only if the file is
not an array; per-entry problems become warnings and the good entries survive.

| Field | Required | Notes |
|---|---|---|
| `name` | **yes** | non-empty, unique (duplicate → error for that entry); only ASCII letters, digits, `_` and `-` (no spaces or control characters), no `__`, no trailing `_`, at most 56 characters so that `mcp__<name>__<tool>` fits in 64 (else warning, and the server is refused before it is started) |
| `transport` | **yes** | `"stdio"` or `"http"` |
| `command` | stdio: **yes** | non-empty |
| `args` | no | array of strings (stdio) |
| `env` | no | string→string map (stdio); values may contain `${ENV_VAR}` markers, resolved at connection time |
| `url` | http: **yes** | non-empty |
| `headers` | no | string→string map (http); `${ENV_VAR}` interpolation applies |
| `enabled` | no | bool, default `true` |

Owned by the `mcp` plugin, which validates it and reports problems as startup
warnings under its own name: stdio `command` not on PATH, http `url` not
well-formed, a `name` that cannot prefix tool names. A tool the server lists is
skipped (logged) when `mcp__<server>__<tool>` is not a name providers accept --
ASCII letters, digits, `_` and `-`, at most 64 characters -- or its name is
empty or contains `__`; it is never renamed, so two tools cannot collide. With the plugin disabled the file is ignored.

## channels.json

Top-level **object keyed by channel name** (external event ingress; stdio-only
in v1). Name must match `[a-z0-9._-]` -- the `mcps.json` name rules do not
apply, as a channel publishes no tools; `"sessions"` is reserved; a name that
also appears in `mcps.json` → warning, channel skipped. Owned by the `mcp`
plugin, like `mcps.json`; its channels are delivered through core's signal
router.

| Field | Required | Notes |
|---|---|---|
| `mode` | no | `"restricted"` (default) or `"extended"` |
| `signals` | restricted: **yes** | non-empty array of `[a-z0-9._-]` names. **Forbidden** on `extended` |
| `command` | **yes** | non-empty |
| `args` | no | array of strings |
| `env` | no | string→string map |
| `enabled` | no | bool, default `true` |

---

## Client configuration

### keybindings.json

Flat object mapping action name → key string (e.g. `"tab.next": "alt+down"`).
Missing file → built-in defaults; non-string value fails the load naming the
action; an empty string (`""`) unbinds the action. Unknown action names are **kept, not rejected** — plugin views
register runtime ids (a view's id, or its `client-plugins.json` alias when one
renames it). Bundled actions (see `bundled/keybindings.json`):
`tab.next`, `tab.previous`, `tab.goto.1` … `tab.goto.9` (`alt+1` … `alt+9`, the
number the tab bar shows), `jump.attention`, `session.picker`, `agent.picker`,
`model.picker`, `permission.cycle`, `panel.focus.next`, `panel.focus.prev`,
`tab.close`, `chat.load_older`, `notice.dismiss` (`alt+x`: closes the error
notice, like clicking its `[x]`), `turn.cancel`, `turn.background`
(`ctrl+alt+b`: moves the running tool calls to the background),
`session.pause`, `app.quit`, and the unit keys below.

A tab is a **unit of work**: a session and the runs under it (its subagents,
theirs), or a run group and its members -- one tab each, however many runs
it has. Its chat shows one **member** at a time, and these move between them
(each consumed even when there is nowhere to go):

| Action | Default | Does |
|---|---|---|
| `member.launcher` | `alt+-` | shows the run that launched the shown one (up a level) |
| `member.first_child` | `alt+=` | shows the run the members tree lists first under it (down a level) |
| `member.root` | `alt+0` | shows the unit's root (in a group: the member it is under) |
| `member.next` / `member.previous` | `alt+.` / `alt+,` | the run below / above it among its launcher's runs, in the members tree's order (waiting on you, running, idle, finished -- newest launched first within each -- then the stored ones, most recently active first), wrapping |
| `member.pop_out` | `alt+w` | opens the shown run in a tab of its own, after its unit's |
| `jump.attention` | `alt+a` | the next run waiting on you, in any tab: focuses the tab, shows the run |
| `jump.failed` | `alt+e` | the next failed run, the same way |
| `tree.follow` | `alt+n` | follow on / off (below) |

**Approvals across a unit.** A tab answers the questions of every run in
its unit, not only the one its chat shows: a run that waits on you is
attached, and its question appears in the tab, oldest first. A question
from a run the chat is not showing is marked as that run's -- a badge
`⤷ from <preset> › "<its title>"` line and where it sits (`in <root> › …`)
-- so it is never read as the shown session's own; each item of the list
below carries both. Several permissions waiting at once are one
**approvals** list, never a modal after a modal:
each is allowed or denied on its own, or all at once, with the list's own
keys (they act only while the list is up):

| Action | Default | Does |
|---|---|---|
| `approvals.allow` | `1` | allows the one under the cursor (↑/↓ move it) |
| `approvals.deny` | `2` | denies it |
| `approvals.allow_all` | `3` | allows every one still waiting |
| `approvals.deny_all` | `4` | denies every one still waiting |
| `approvals.grant` | `space` | ticks "allow what it offers · this run" for it: the allow (its own, or allow all) then covers the same ask anywhere in the run |
| `approvals.open` | `enter` | opens it in its own permission prompt: deny with a message, deny and stop, its whole preview |

Escape denies every one still waiting. As in every consent prompt, a key
typed while you are typing never answers (the **typing guard**): a prompt
that appears within `typing_guard_ms` (600 ms) of your last key -- typed
into the prompt, say -- takes every key but Escape as typing, its digits and
Enter included, until you stop typing for that long; then it takes its keys
(once a key went to it, the footer says `typing went here` until then).
↑/↓ (←/→ in a confirmation), Tab or a click anywhere in it arms it at once.
A key that is none of its own (a letter) is typing too, and the wait starts
again -- so a
sentence that starts with `1` answers nothing. A prompt that appears while
you are not typing answers its first key: `1` allows. The window is the
`consent-prompts` plugin's setting, in `client-plugins.d/consent-prompts.json`:
`{"typing_guard_ms": 600}` (`0` to `5000`; `0` turns the guard off, and every
key answers at once). A request joining the
list keeps the cursor, the arming and the ticks of the ones already listed;
the new one arrives unticked.

Sibling stepping is a convenience; the jumps, the member tree and its finder
are how a unit of many runs is crossed. The bundled `session-view` plugin
adds two views for it:

| View | Default | Does |
|---|---|---|
| `unit.tree` | `alt+s` | the focused tab's runs as a tree in the side column (open; focus it when open but not focused; close it when focused; it also opens by itself, without taking the keyboard, the first time a tab's unit gains a second session -- a run another client started does not count -- once that tab is focused) |
| `unit.find` | `alt+/` | the member finder: type part of a run's title, preset or id; the same checkboxes and preset drop-down |

The tree lists the runs waiting on you first, then the running ones, the
idle and finished-but-open ones, then the stored ones newest first (paged:
arrowing onto `… more` loads the next page); a branch with something live
under it is open, a finished one folded (`←` / `→` fold, your fold is kept).
`!` waits on you, `●` runs, `○` is idle, `✓` / `✗` / `…` ended (done,
failed, cut off); a dim `run` row is a `minimal run` a session's bash
started -- its own client's, so it is shown but not stopped from here; `◂`
marks the run the chat shows. Its header row holds the filters as controls:
the status checkboxes `you` (needs you), `run` (running or idle), `fail`,
`done`, and a preset drop-down (`tab` to them, `space` to flip or open, or
a click). With a box unticked or a preset chosen, the unit's matching runs
are listed flat, wherever they sit. The filters, folds and cursor are
remembered per unit. It is navigation only: `enter` shows the run, `/` opens
the finder, and a printable key or `escape` hands the keyboard back to the
prompt (the key is typed there). Its own keys, while it has the keyboard:

| Action | Default | Does |
|---|---|---|
| `unit.tree.waiting` / `.running` / `.failed` / `.done` | `ctrl+a` / `ctrl+r` / `ctrl+f` / `ctrl+d` | tick / untick a status box (in the finder too) |
| `unit.tree.preset` | `ctrl+g` | the next preset (in the finder too) |
| `unit.tree.pop_out` | `alt+w` | the run under the cursor into a tab of its own (`member.pop_out`'s key: here it takes the cursor's run, not the shown one) |
| `unit.tree.stop` | `ctrl+x` | interrupts the cursor's run (its turn and what it queued) |
| `unit.tree.terminate` | `ctrl+alt+x` | ends the cursor's run, and the runs it owns -- pressed twice; any other key or `escape` cancels |

`client-plugins.d/session-view.json`: `auto_open_tree` (`true`; `false`
leaves the tree to its key). **Watching.** A session you open that another
client drives -- a running headless job, a tool's run, one picked in
`/sessions` or given to `--resume` -- opens as an observer: the status line
shows `watching` and the tab bar `◌`, the session keeps running as its
driver has it, and a resume elsewhere is never refused because you watch
(your tab follows the resumed session). Your first input -- a message, a
command, a prompt answer, an interrupt -- makes the tab a driver on the
spot. A tab you started, and the runs under a session you drive, drive from
the start. A run you are not looking at holds no stream: it is attached when
shown (a stored one shows its transcript, and a message sent there resumes
it) or when it waits on you, and let go 30 seconds after nothing needs it.
**Follow**, on by default: a run its launcher waits on (a blocking subagent)
is shown when it starts -- only if you are looking at that launcher and the
prompt is empty; anywhere else it never takes the chat. Closing a tab whose
runs are still working asks first: `detach` (they keep running;
`/sessions` reattaches), `stop all` (the session ends, and the runs it owns
with it) or `cancel`; a run group's tab offers `detach` / `cancel` only --
its members are other runs. A popped-out run's tab closes without asking.

`group.next` / `group.previous` and `tab.filter_group` / `tab.filter_agents`
are gone (a tab is a unit; there is no flat list to filter). A
`keybindings.json` naming them keeps the lines, which do nothing, and startup
says so; `minimal-server --migrate-config` renames the first two to
`member.next` / `member.previous` and removes the filters
([Tabs per unit of work](#tabs-per-unit-of-work-keybindingsjson)).

Global actions see a key before the prompt does, so no default binding uses a
prompt-editing key, and none is `alt+left` / `alt+right` or `alt+b` /
`alt+f` (macOS word motion). Earlier versions shipped `turn.background` on
`alt+b`, `tab.filter_group` on `alt+f` and `group.previous` / `group.next` on
`alt+left` / `alt+right` — the prompt's word keys, which is why macOS
Option+arrow did not move by word — and the chat view's `chat.scroll_down`
on `ctrl+alt+j`, which sends the same bytes as one `alt+enter` encoding
(`chat.scroll_up` / `chat.scroll_down` are now `alt+shift+k` /
`alt+shift+j`). The install seeds `keybindings.json` with the defaults of
its release, and the file always wins over the defaults. Upgrading from 1.1,
the install replaces an unedited file, and the migration moves a line still
on its 1.1 default to the new one; a key you chose stays, and the startup
warning names each clash. To get word motion back from one of those, set
the action to the new default above (or delete its line).
Collisions are found by the bytes a key sends, not by its spelling:
`ctrl+alt+j` and `alt+enter` are reported as the same key.

Notices above the prompt come in two kinds. A **temporary** one (a command's
result, a cancelled command) clears itself once you carry on working. An
**error** (a failed command, a turn's provider/gateway error, a lost stream,
a transcript that keeps failing to refresh) is **persistent**: it stays,
marked `[x]`, until you close it -- so a failure that happened while you were
away is still there to read.
The prompt editor and the chat view declare their own actions, bound the same
way -- the bundled editor: `prompt.newline`, `prompt.word_left`,
`prompt.word_right`, `prompt.delete_word_left`, `prompt.delete_word_right`,
`prompt.undo`, `prompt.redo`, `prompt.clear`, `prompt.line_start`,
`prompt.line_end`, `prompt.kill_to_start`, `prompt.kill_to_end`; the bundled chat view: `chat.scroll_up`, `chat.scroll_down`,
`chat.scroll_bottom`, `chat.row_up`, `chat.row_down`, `chat.toggle_collapse`,
`chat.toggle_collapse_all`, `chat.toggle_thinking_fold`,
`chat.toggle_tool_fold`, `chat.toggle_timestamps`, `chat.copy` (`alt+y`: the
row cursor's row, or without one the newest reply, as its source text),
`chat.copy_code` (`ctrl+alt+y`: a fenced code block of the same, the next one
on each press) -- see the chat-view plugin's README for `/copy`, the
double-click and the clipboard route.

Modifiers: `ctrl` (or `control`), `alt` (or `option`/`opt` — the Mac key's
name — or `meta`, the Emacs/X11 name for the key that sends ESC), `shift`,
joined by `+` in any order. `cmd`, `super` and `win` are refused with a
startup warning: terminals keep Cmd/Super/Windows-key chords for themselves
or the desktop and never pass them on. `alt` + punctuation (`alt+,`) parses,
except the characters that start an escape sequence after ESC (`alt+[`,
`alt+]`, …); so does plain punctuation (`/`), the typed character -- for a
view's own key, since bound to a global action it would take that
character from the prompt. `shift` with `alt` is a key of its own (`alt+shift+k` is ESC
`K`, not ESC `k`); with `ctrl` on a letter it adds nothing to the legacy
control byte (which has no case), only to the extended forms below. Each key
matches the legacy encoding (ESC + key for alt, the control byte for ctrl,
xterm's `CSI 1;<mod>` for arrows) and, for letters, digits, punctuation,
tab, enter and backspace, the kitty keyboard protocol's `CSI <code>;<mod>u`
and xterm modifyOtherKeys' `CSI 27;<mod>;<code>~` — whichever the terminal
sends. Modified enter and backspace beyond `alt`, `shift+enter` and
`ctrl+backspace` (say `ctrl+enter`, `alt+shift+enter`) have only those two:
a terminal without either protocol sends them as the plain key.

macOS: by default Option+letter types a character (`å`, `∫`, `©`, …), and
those characters are always text in the prompt — no binding takes them. For
`alt` (and `ctrl+alt`) bindings to fire, have the terminal send Option as
Meta/Esc: Terminal.app → Settings → Profiles → Keyboard → "Use Option as
Meta Key"; iTerm2 → Profiles → Keys → Left/Right Option Key → `Esc+`;
Ghostty `macos-option-as-alt = true`; Alacritty `option_as_alt = "Both"`;
WezTerm `send_composed_key_when_left_alt_is_pressed = false`; or a terminal
using the kitty keyboard protocol. Option+left/right move by word in the
prompt either way (see Prompt word editing below).

Linux: most terminals (GNOME Terminal, Konsole, Alacritty, kitty, WezTerm,
foot) send Alt as ESC + key out of the box; xterm needs `metaSendsEscape:
true` (or `eightBitInput: false`). The desktop may take a chord before the
terminal sees it: GNOME and Ubuntu open a terminal on `ctrl+alt+t`
(`chat.toggle_thinking_fold`'s default) and switch workspaces on
`ctrl+alt+arrow` / `super+…`; KDE uses `alt+F-keys` and `ctrl+alt+…` for
window and session actions; a terminal's own menu accelerators (`alt+f`,
`alt+e` … in GNOME Terminal and xfce4-terminal, when its "enable menu
access keys" is on) take Alt+letter. Rebind in `keybindings.json`, or turn
the desktop or terminal shortcut off.

macOS keyboard-shortcut collisions: the defaults deliberately avoid two keys
macOS claims before the terminal ever sees them. `⌃↑`/`⌃↓` are bound
systemwide to Mission Control / Application Windows (System Settings →
Keyboard → Keyboard Shortcuts → Mission Control), so `chat.scroll_up`/
`chat.scroll_down` default to `alt+shift+k`/`alt+shift+j` instead of
`ctrl+up`/`ctrl+down`. `F1` is a hardware brightness key on Mac keyboards
unless Fn is held or "Use F1, F2, etc. keys as standard function keys" is
enabled, so the key-bindings overlay (the bundled `help-view` plugin's
`help.overlay` view) defaults to `alt+h` instead of `f1`. Both old
specs still parse and can be rebound in `keybindings.json` — e.g. after
disabling the relevant System Settings shortcut — they're just no longer
the shipped defaults.

Plugin panels and the keyboard (side views -- the column at the left,
`ui.json`'s `side_panel` -- work the same way): a panel's key acts on that
panel alone, by its state. Hidden, the key shows it and gives it the keyboard;
visible with the keyboard elsewhere (the prompt, another panel -- the member
tree opens so on its own), the key moves the keyboard to it; holding the
keyboard, the key closes it and the keyboard goes back to the prompt. Other
open panels stay as they are. While a panel holds the keyboard, the panel sees every key first; a key it does
not use still runs core's bindings (`alt+down`, `alt+v`, …), except a
printable one: the prompt is the one place text is typed, so a printable
key the panel has no use for gives the keyboard back to the prompt and is
typed there -- nothing is lost. `ctrl+c`, `app.quit` and
`panel.focus.next` / `panel.focus.prev` (`ctrl+alt+n` / `ctrl+alt+p`) work
whatever the panel does; the focus cycle runs through the visible side
view, then the visible panels, then the prompt. On a narrow terminal the side
view shows, over the conversation, only while it has the keyboard; put away,
it counts as hidden, so its key brings it back. Escape the panel does not use, closing the panel, or
cycling past the last panel gives the keyboard back to the prompt. A panel
a plugin makes visible on its own does not take the keyboard; one opened
by its key or a /-command does.

A plugin view declares its own keys, bound here like core's and listed in
the keymap help; they work only while that view has the keyboard, so one
may share a key with a global action. Lists (the widget kit's list widget,
the tasks panel's first) share the `list.*` actions: `list.up` / `list.down`
(`up` / `down`), `list.page_up` / `list.page_down` (`pageup` / `pagedown`),
`list.first` / `list.last` (`home` / `end`), `list.fold` / `list.unfold`
(`left` / `right`: fold a row or go to its parent, unfold it or go to its
first child), `list.select` (`enter`), `list.find` (`/`: the list's
finder, where text is typed), `list.next_control` (`tab`: to the filter
controls in the list's header) and `list.toggle_control` (`space`: flip the
chip or open the drop-down under the focus). Rebinding one moves it in every
list. A global action bound to a key that types a character (`x`, `/`,
`space`) is warned about at startup: the prompt could never take that
character. A view's own: the member tree's (above); the tasks panel's `tasks.panel.running`,
`tasks.panel.done`, `tasks.panel.failed` (`ctrl+r` / `ctrl+d` / `ctrl+f`:
show or hide those tasks) and `tasks.panel.scope` (`ctrl+a`: this tab / all
tabs).
The `/keymap` command opens the same overlay as the `help.overlay` binding:
a filterable listing of every bound action → key pair (an action unbound
with `""` is left out), each described by its owner: core's actions in
core's words, the prompt editor's, the chat view's and a plugin view's
declared actions in theirs, a plugin view's toggle by its title.

Prompt newline (`prompt.newline`, default `alt+enter`): Enter submits;
Alt+Enter inserts a newline (the prompt soft-wraps to the terminal width, at
most half the screen). Besides ESC CR / ESC LF, the default matches the
CSI-u encodings terminals emit when the kitty keyboard protocol or xterm
modifyOtherKeys is on (`13;3u`, `13;2u`, `27;3;13~`, `27;2;13~`) —
Shift+Enter inserts a newline on a terminal set to send those. minimal does
not switch the protocol on itself, so the terminal must send them unasked
(xterm `modifyOtherKeys: 2`, a kitty / WezTerm / Ghostty config that
reports all keys); otherwise Shift+Enter is plain Enter. macOS caveat:
Terminal.app, iTerm2, Ghostty, Alacritty and WezTerm send Option+Enter as a
plain `\r` until Option is configured as Alt (Terminal.app: "Use Option as
Meta Key"; iTerm2: Profiles → Keys → Left/Right Option Key → `Esc+`;
Ghostty: `macos-option-as-alt`; Alacritty: `option_as_alt`; WezTerm:
`LeftOption` as `LeftAlt`) — with no byte distinguishing that from plain
Enter, no in-app match can tell them apart. If enabling that terminal
setting isn't an option, rebind `prompt.newline` instead — e.g. to
`"shift+enter"` (on a terminal that sends the CSI-u form, see above) or
to any letter/digit spec unrelated to Enter (e.g. `"ctrl+alt+n"`), which
sidesteps the ambiguity rather than needing a distinguishing byte at all. The
same key breaks a line in the `ask_user` modal's "Type your own answer"
field, where Enter moves on.

Prompt undo (`prompt.undo`, default `alt+z`; `prompt.redo`, default
`ctrl+alt+z`): reverts the last edit to the prompt, per tab. Typing coalesces
into one step per word (a typed space, a caret jump or a pause over a second
starts a new one); a whole paste, a kill line (`ctrl+u`/`ctrl+k`), an
accepted completion and a history recall are one step each. Up to 100 steps;
submitting clears them. Not `ctrl+z` — that is the terminal's suspend key.

Prompt word editing, readline's keys: `prompt.word_left` / `prompt.word_right`
(defaults `alt+b` / `alt+f`) move the caret a word, `prompt.delete_word_left`
(`alt+backspace`) and `prompt.delete_word_right` (`alt+d`) delete one. A word
is a run of letters and digits; punctuation, spaces and line breaks separate
words, so motion and deletion cross lines. Whatever those four are bound to,
`alt+left` / `alt+right` and `ctrl+left` / `ctrl+right` also move by word and
`ctrl+backspace` deletes one (on terminals that tell it apart from
backspace: kitty keyboard protocol or xterm modifyOtherKeys). macOS
terminals send Option+left/right either as `alt+b` / `alt+f` (ESC b / ESC f)
or as `alt+left` / `alt+right`; both work (a global action bound to one of
those aliases -- an older `keybindings.json`'s `member.previous` (or
`group.previous`) on `alt+left` -- takes it first, and startup says so). Option+Delete is `alt+backspace`
once Option is configured as Alt/Meta (see Prompt newline above).

Prompt clear (`prompt.clear`, default `ctrl+alt+u`): empties the whole
prompt wherever the caret is (`ctrl+u`/`ctrl+k` kill only one side of it).
One undo step — `prompt.undo` brings the text back. Prompt editor only.

Prompt line editing, readline's keys: `prompt.line_start` / `prompt.line_end`
(defaults `ctrl+a` / `ctrl+e`) move the caret to the start / end of the
whole prompt (every line of a multi-line one), `prompt.kill_to_start` /
`prompt.kill_to_end` (`ctrl+u` / `ctrl+k`) delete everything before / after
it, one undo step each. A global action bound to one of those keys takes it
first, and startup says so.

### ui.json

| Field | Type | Default | Notes |
|---|---|---|---|
| `status_segments` | object | `{}` | the status bar's exceptions, by segment id: `false` hides one, `{"side": "left"\|"right", "order": N}` moves it (a key left out keeps the segment's own). Every segment places itself (below); an id no loaded plugin registers is warned about and ignored. Not seeded — `minimal status-bar` prints a complete block to start from |
| `scrollback_window_max_messages` | int | `0` (= built-in, 2000) | must be positive if set. A tab's window also keeps at most 4 MiB of messages, whatever the count (a single larger message still shows); older ones load on scroll-up either way |
| `tool_output_buffer_bytes` | int | `0` | |
| `panel_height` | int | unset (12) | rows for a panel's content (the tools panel and every plugin panel), at most: open panels share what a short terminal has left after the editor, the status bar and a few rows of conversation; minimum 3 |
| `side_panel` | object | `{"width": 32, "shown": false}` | the side column a side view (the checklist, the member tree) takes at the frame's left, beside the conversation, the panels and the prompt -- one at a time. `width`: its columns, border included, 16–120. `shown`: start with it open (the first side view the plugins register -- the bundled ones: the checklist; the prompt keeps the keyboard) -- otherwise a side view opens by its key, and the member tree by itself at a unit's second run (`session-view`'s `auto_open_tree`). Under 100 columns, or where the column would leave the conversation fewer than 40, the side view is drawn over the conversation instead, only while it has the keyboard |
| `theme` | string | `""` (= `"dark"`) | names `themes/<name>.json`; unknown name → terminal defaults + warning |

**The status bar.** Each segment says where it goes; the bar is what the
enabled plugins place, left side then right (`{>}` in the layout below),
ascending by order, ties by id:

| side | order | segment | plugin |
|---|---|---|---|
| left | 2 | `version` | session-status |
| left | 4 | `session` | session-status |
| left | 5 | `member` | session-status |
| left | 6 | `watching` | session-status |
| left | 10 | `activity` | session-status |
| left | 15 | `members` | session-status |
| left | 20 | `tokens` | session-status |
| left | 30 | `cost` | cost-view |
| left | 40 | `token_detail` | cost-view |
| left | 50 | `todo` | checklist-view |
| left | 55 | `tasks` | tasks-view |
| right | 5 | `model_metadata` | session-status |
| right | 10 | `model` | session-status |
| right | 20 | `agent` | session-status |
| right | 30 | `permission_mode` | session-status |
| right | 35 | `retention` | session-status |
| right | 40 | `paused` | session-status |

`tokens` is what the model received in the most recent request — input plus
prompt-cache reads and writes, not the response's output (reasoning tokens
are counted there and never sent back) — over the model's
`context_window_tokens`. It only grows within a session, apart from
compaction and rewind (a rewind keeps the figure until the next request
reports the shorter context). A `~` marks a figure the server counted rather
than the backend reported (the [token counter](#tokens)'s): a backend that
reports no usage, or the size after a compaction until the next report.

`model_metadata` reads `fetching model metadata` while the server fetches a
model listing, a metadata catalog or a price list, whichever tab is focused,
and is empty otherwise; what the fetch changes reaches the `/model` picker
and the sessions' limits when it lands ([Metadata
enrichment](#metadata-enrichment)).

`retention` is the session's retention class and its duration (`runs · 7d`,
`scratch · at end`), empty for `keep`; see [Session retention](#session-retention).

`member` says where the run the chat shows sits in its tab's unit -- the
root and the run that launched it, any between as `…` (`in auth-refactor ›
… › explore-api`; `session` names the run itself) -- empty while it shows
the unit's root. `members` is what the rest of the unit is doing
once it has runs besides the root (`5 in unit · 2 running · 1 waiting · 1
failed`), tinted for attention while one waits on you, else as an error
while one failed.

An empty segment takes its separator with it; when the bar overflows, whole
segments drop lowest-priority first (`version`, `retention`, `member`, `session` … `permission_mode`
last); a segment that declares a column cap (of the bundled ones, `session` and `member`) is cut to it with an ellipsis, a value without one is never clipped. To see the bar without starting a session:

```sh
minimal status-bar --width 120 --width 80
```

prints the layout, the bar rendered from a sample tab at each width (with
what dropped), and a complete `"status_segments"` block — paste it into
`ui.json`, change what you want, and run it again. (`status_format`, the old
format string, is gone; a leftover key is warned about as unknown.)

Unknown keys ignored; the file is never rewritten (it is yours) — the only
exception is the managed write of `theme` (`/theme`), which round-trips every
other key verbatim and refuses to touch a malformed file. (The fold defaults
are the chat-view plugin's config now: `fold_thinking` / `fold_tools` in its
`client-plugins.d/chat-view.json`; the `ctrl+alt+t` / `ctrl+alt+o` toggles are kept
in the plugin's own state until that setting changes. The tools panel's buffer
moved the same way: the old `tools_panel_stdout_buffer_lines` is tools-panel's
`output_lines`.)

### themes/&lt;name&gt;.json

Shape: `{ "name": ..., "colors": { ... } }` — hex color roles as in
`bundled/themes/dark.json`: UI roles (`user_message`, `assistant_message`,
`thinking`, `working`, `system_message`, `muted`, `error`, `attention`,
`border_focused`, `border_unfocused`, `row_focused`, `status_bar_bg`,
`background`, `banner_art`, `banner_hint`, `tool`, `on_tool`, `success`,
`cursor`; and `heading`, which no bundled theme sets), syntax roles (`syntax_keyword`,
`syntax_string`, `syntax_comment`, `syntax_number`, `syntax_function`,
`syntax_type`, `syntax_operator`, `syntax_plain`) and diff roles
(`diff_added`, `diff_removed`, `diff_hunk`).

- `assistant_message` is also the base color of message bodies and the prompt
  editor's text; `syntax_plain` is the base color of code blocks.
- `muted` is secondary text: hints, footers, line-number gutters, collapse
  markers (falls back to `system_message`), so it stands out no more than
  `system_message` does (every bundled theme keeps it so). The UI never uses
  SGR dim, whose look is up to the terminal.
- `border_unfocused` colors separators and rules.
- `cursor` on `status_bar_bg` is the picker / option cursor and the chat row
  cursor (falls back to `row_focused`); with neither set, or `status_bar_bg`
  unset, the terminal's reverse video is used instead.
- `tool` colors tool-call headers (falls back to `syntax_function`); keep it
  distinct from `user_message` so tool rows never read as your own turns.
- `on_tool` is text drawn on a `tool`-colored fill: the badge that marks
  another session's question in a prompt (`⤷ from …`). Falls back to
  `background`; a theme that sets neither (one for a transparent terminal)
  gets black or white, whichever contrasts more with `tool` -- never the
  terminal's own text color. Keep it at 4.5:1 against `tool`.
- `success` colors a successful tool outcome (falls back to `working`).
- `heading` colors markdown headings (falls back to `border_focused`).
- `background` is **optional**: when set it paints every cell the UI leaves
  unpainted; when omitted the terminal's own (possibly transparent)
  background shows through. Under tmux on a transparent terminal a theme
  with `background` can render patchy: tmux redraws runs of blank cells with
  erase sequences, and the terminal draws erased cells see-through even when
  they carry a background color. Two remedies: use a theme without
  `background` (`moss`, `slate`), or tell tmux the outer terminal cannot
  erase with a color, so it writes real cells and solid themes stay opaque --
  in `~/.tmux.conf`, `set -as terminal-overrides ',xterm-256color:bce@'`
  (match your outer `TERM`; reload with `tmux source-file ~/.tmux.conf`,
  then detach and reattach).

A missing role falls back to the terminal default. With `NO_COLOR` set or
`TERM=dumb`, no colors are emitted at all. Otherwise the depth follows
`COLORTERM` (`truecolor`/`24bit`), then the terminal's own identity (`TERM`
naming kitty, alacritty, wezterm, foot, ghostty or a `-direct` entry;
`TERM_PROGRAM` iTerm.app, WezTerm, vscode, ghostty, Hyper or Tabby), then a
`256color` `TERM`, else 16 colors.

Bundled themes: `dark`, `light`, `lucent-crm`, `lucent-crm-light`,
`lucent-grn`, `lucent-grn-light` — each sets its own `background` (dark
for the dark ones, near-white for `-light`), so they read the same on any
terminal. `slate` and `moss` are for **transparent dark** terminal
backgrounds: they set no `background`. Against a typical `#1e1e1e`
terminal, body text holds 7:1 or better and every other text role 4.5:1;
every text role stays at least 3:1 on anything from black to a mid-dark
wallpaper (`#333333`). They are not meant for light backdrops.

---

## agents/ and prompts/

- **The bundled presets** — `helper` (the default: answers, researches,
  writes code), `build` (the coding agent), `plan` and `review` (read-only
  but for their own `.minimal/plans/` or `.minimal/code-reviews/` files),
  `review-lead` and `review-node` (a review fanned out to headless runs),
  and the subagents `explore` (read-only code search), `general` (a child
  that may change files) and `research` (read-only web research: one
  question, answered from web sources with their URLs; it reads only what
  its own fetches saved).
  `helper` and `build` may spawn `explore` and `research`. What each may
  do unasked is in [the presets' table](#defaults-per-plugin).
- **`agents/<name>.md`** — agent presets ("declarations"): markdown with
  frontmatter; addressed by file stem (`build`, `plan`). At least one resolvable
  preset is **required**; a broken *non-default* preset only warns. A preset may
  name its own `model: <provider>/<model>` — **it applies only when the preset
  is spawned as a subagent** (a cheap explorer, a fast reviewer). A primary
  session runs on the model you chose (`--model`, `/model`, or the last pick
  remembered for the project) or else the default model (`default_model`, or
  the only one configured), and
  switching agents (`/agent`, the agent picker) never switches models. An
  unresolvable preset `model:` (a project preset written on another machine)
  warns at startup and its spawns fall back to the `subagents` plugin's
  `default_model`, then the parent's model. A preset may name its own
  `fallback_models: [<provider>/<model>, ...]` (at most 8) — unlike `model:`
  it applies wherever the preset runs, a primary session or a scheduled one
  too: it replaces `settings.json` `fallback_models` for the agent, and
  `fallback_models: []` turns fallback off for it ([Model
  fallback](#model-fallback)). An edit takes effect as any preset edit
  does (`/reload`, `/agent`, a resume, a new session). A preset may also name its own `compaction_strategy: <name>`
  — the strategy kind its compaction summaries use (`summarize`, or a
  plugin's: `structured`; see `compaction.compaction_strategy`). Absent = the
  settings-level strategy stands; a name nothing registered warns once per
  session and degrades the same way.
- **`plugins:`** — which tools the preset runs with, their permissions, and
  each plugin's per-preset settings: a map with one entry per plugin the
  preset uses, keyed by its `plugins.json` name (`tools-fs`, `memory`, ...):

  ```yaml
  plugins:
    tool-ask: {}                      # every tool it registers, its defaults
    tools-search:                     # the same, written empty
    tools-fs:
      enabled_tools: [read, write]    # only these of its tools
      permissions: {write: deny}      # its slice (Permissions)
    tools-python:
      enabled_tools: []               # none of its tools: it only configures
      options: {packages: [numpy]}
    skills: {permissions: [prompt-writing-and-qa]}
  ```

  An entry's three fields are all optional; an empty one (`name: {}`, or
  `name:`) is every tool the plugin registers, with its defaults. Any other
  field is a load error.

  - **`enabled_tools`** — the plugin's tools the preset is offered, by the
    names the plugin registers them under, never a surface alias (see
    `Aliases` under the `plugins.json` docs in `docs/PLUGINS.md`). Absent =
    every tool the plugin registers, now and later, so a plugin that gains a
    tool reaches the preset without an edit; `[]` = none (the entry only
    configures). Prefer a list where a preset must NOT get a plugin's future
    tools (the bundled read-only presets list `memory_read` rather than all of
    `memory`). A name another plugin registers is a resolve error naming its
    owner (`'read' belongs to tools-fs, not tools-search`); a name no plugin
    registers offers nothing and warns at startup -- it is kept, so a tool a
    plugin registers only when configured (`web_search` without a search
    backend) is offered once it is. `"*"` is refused: leave `enabled_tools`
    out for all of one plugin's tools. There is no every-tool-of-every-plugin
    spelling: an agent rarely needs every tool, and each one widens what the
    model can do.
  - **`permissions`** — the plugin's permission slice for this preset, in that
    plugin's shape ([Permissions](#permissions)), over its defaults and
    `plugins.d/<plugin>.json` `"permissions"`. A rule for one tool sits inside
    it under the tool's name: `tools-fs: {permissions: {read: {out_of_workdir:
    deny}, write: deny}}`. Tools governed by a plugin's own model
    (`web_fetch`, `web_search`, `skill`, MCP tools) take that model's shape.
  - **`options`** — the plugin's per-preset settings, a map in its own schema,
    handed to that plugin alone, which reads them once, when the preset
    resolves, for its tools, its preset-scoped definitions, its context
    section and its turn gates; never passed to the provider. The plugin
    checks them and names what is wrong, and the preset then does not
    resolve. Options given to a plugin that reads none (`subagents`, whose
    spawn targets are its `permissions`) fail the resolve too. The bundled
    ones: `memory` (`scopes`), below; `tools-python` (`packages`, `requirements`; see
    [tools-python](#tools-python-persistent-python-interpreter)); `node`
    (`input_schema`, `output_schema`, `description`, `input_template`; see
    [docs/PLUGINS.md](PLUGINS.md)); `mcp` (`servers`) and `sdk-tools`
    (`toolsets`), below.

  **Fail-closed: a plugin with no entry gives NO tools, so no `plugins:` means
  no tools** — except the ones a plugin implies for the preset: a node preset
  (one whose `node` options declare `output_schema`) gets `submit_result` and
  `report_failure` without listing them. A slice only decides what happens
  when an exposed tool is called; listing is what exposes it. `plugins:` must
  be a map: a list (the 1.2 shape), and the 1.2 keys `tools:`,
  `tool_config:` and `tool_sources:`, are load errors naming the new home and
  `minimal-server --migrate-config`
  ([Upgrading from 1.2](#one-plugins-map-per-preset)). There is no `core`
  entry: core registers no tool (`ask_user` is `tool-ask`'s, the
  `checklist_*` tools `checklist`'s, `wait_task`/`wait_tasks` `tasks`'s), and
  `core:` is a load error saying so. An entry naming no loaded plugin warns
  at startup and gives nothing (a typo, or the plugin is disabled), as does
  one for a loaded plugin with no tools that carries no permissions or
  options; a slice that does not fit the owning plugin's shape is a resolve
  error for that preset, named at startup. A subagent's tools are its own
  preset's, never its parent's. MCP and SDK tools are never listed: they
  follow the `mcp` and `sdk-tools` options below. Two names are
  conditional: `skill` (skills plugin) only surfaces when the preset may load
  a skill, and `spawn_subagent` (subagents plugin) only when the preset may
  spawn something (its `permissions`, below: every target denied -- `[]`,
  `deny` -- withholds the tool; none at all offers it with every spawn
  asking) and the session is not a
  child at the deepest level the plugin allows (`max_depth`; by default a
  subagent spawns nothing) -- a session property no preset can buy back. The
  tools each bundled plugin registers:

  | Plugin | Tools |
  |---|---|
  | subagents | `spawn_subagent` |
  | tools-bash | `bash` |
  | tools-fs | `read`, `write`, `edit` |
  | tools-search | `grep`, `grep_files`, `glob` |
  | tools-web | `web_fetch`, `web_search` |
  | tools-python | `python_exec`, `python_tasks`, `python_output`, `python_input`, `python_interrupt`, `python_restart` |
  | memory | `memory_read`, `memory_save`, `memory_forget` |
  | skills | `skill` |
  | checklist | `checklist_set`, `checklist_update`, `checklist_view` |
  | signals-message | `message_session`, `search_sessions` |
  | scheduler | `schedule_prompt_after`, `schedule_prompt_at`, `schedule_recurring_prompt`, `list_schedules`, `cancel_schedule` |
  | tool-ask | `ask_user` |
  | node | `submit_result`, `report_failure` |
  | tasks | `wait_tasks`, `wait_task` |

- **`plugins: {subagents: {permissions: [...]}}`** — the agent preset KEYS
  (the `agents/<name>.md` file stems, what `spawn_subagent`'s `agent_preset`
  accepts — NOT the frontmatter display `name:`, which need not match) this
  preset may spawn: the `subagents` plugin's permission in list form (the
  spawn permission in [Permissions](#permissions)). Absent = every
  spawnable preset may be named, but each start asks first; a list allows
  the presets it names and denies every other (`["*"]`: every preset, where
  the operator's rules do not say otherwise); `[]` or `deny` means no spawns
  at all — `spawn_subagent` is withheld from the session entirely, the same
  fail-closed rule as the skills plugin withholding `skill`. A denied target
  is refused by the permission gate before any child session exists. A
  listed name matching no preset warns at resolve time (a typo would
  silently shrink the set); a malformed list fails the preset's resolve.
  The spawn tool's per-preset definition (below) reflects the same rules:
  it lists exactly the presets not denied, carries a JSON-schema `enum` of
  them on its required `agent_preset`, and gives its `task` one form per
  such node preset -- that preset's input schema, as an `anyOf` beside the
  plain-text brief, while the forms fit a budget. It was the top-level
  `allowed_subagents:` key, and then `tool_config: {subagents: {allowed:
  [...]}}`; both fail to load, and `minimal-server --migrate-config`
  rewrites them ([Spawn targets are permissions](#spawn-targets-are-permissions)).

- **`plugins: {memory: {options: {scopes: {global: ..., project: ...}}}}`** —
  what this preset's sessions do with each memory scope, the `memory`
  plugin's option: `off` (the scope's facts and learned skills are left out
  of the session's memory: not in the Memory section, not read, saved or
  forgotten by the memory tools, and not in the skill tool's list or
  preloads; named directly, such a skill is no skill of the session's -- the
  skill tool refuses it as unknown), `read` (shown and read, never saved or forgotten) or
  `read_write` (the default for both). Each memory tool's
  `scope` enum lists only the scopes it may use; a tool left with none is
  withheld (`read` everywhere: no `memory_save` or `memory_forget`; `off`
  everywhere: no memory tools and no Memory section), and a call naming
  another scope is refused. The memory and skills directories stay read
  roots per project, whatever a preset says, and `/memory` still shows
  everything. An unknown key or scope, or another value, fails the preset's
  resolve, naming it. See the [memory README](../plugins/server/memory/README.md#scopes-per-preset).

  ```yaml
  plugins:
    memory:
      enabled_tools: [memory_read]
      options:
        scopes:
          global: read        # off | read | read_write
          project: read_write
  ```

- **`plugins: {compaction-structured: {options: {prompt: <name>}}}`** — the
  structured compaction prompt this preset's sessions use: `prompts/<name>.md`,
  with its own frontmatter (`description`, `schema`, `render`; see
  [compaction](#compaction)), in place of `prompts/compression-structured.md`.
  The session declares `record_summary` from that file, read when the preset
  resolves (a session start, `/reload`, `/agent`), and its compactions
  validate and render with the same reading. A name that is not a bare file
  name, or has no file, or another key fails the preset's resolve. It applies
  when the session compacts with `structured`; a `compression_prompt:` still
  replaces the instruction and runs as free text, though a `record_summary`
  call in reply is still validated and rendered with this file.

  ```yaml
  compaction_strategy: structured
  plugins:
    compaction-structured:
      options: {prompt: compression-terse}   # prompts/compression-terse.md
  ```

- **`plugins: {mcp: {options: {servers: [...]}}}`** and **`plugins:
  {sdk-tools: {options: {toolsets: [...]}}}`** — the dynamic tool members
  those plugins offer:
  `mcp: {options: {servers: [github, search]}}` allows those `mcps.json`
  servers' tools, `sdk-tools: {options: {toolsets: [calc]}}` those toolsets'.
  Absent = none. Each member is brought up at session start and on `/agent`;
  one that cannot come up is reported as a session error and its tools stay
  hidden. A subagent's are its own preset's. Their tools are the members',
  so such an entry takes no `enabled_tools` (a non-empty list is a resolve
  error); its `permissions` are the plugin's model's slice. Another key in
  the options, or a member that is not a name, fails the preset's resolve;
  a member the source does not know warns at startup.

- **Preset-scoped tool definitions** — a plugin may ship a per-preset
  definition for its tool: a builder registered through
  `minimal_plugin_register_preset_extensions` runs ONCE per resolved preset
  — lazily, inside the resolve cache keyed (preset, project root) — and its
  result rides `AgentPreset::tool_definition_overrides`;
  `AgentLoop::BuildSystemAndTools` swaps it in for the tool's static
  definition by name. The definition is constant per session, so the request
  prefix the provider's prompt cache keys on never shifts. `skill`,
  `spawn_subagent` and the memory tools use it today — the skill listing that
  used to render into the system prompt now rides the skill tool's
  description, the spawn tool's description/enum are built the same way, and
  each memory tool's `scope` enum follows the preset's memory scopes. The builders' shared per-root inputs (the spawnable-presets
  scan — which, unlike the picker listing, includes `hidden` and
  `mode: subagent` presets, and the merged skill view) are memoized per
  canonical project root.

- **More preset fields**:
  `mode: all|primary|subagent` (subagent = spawnable but hidden from the agent
  picker; never gates spawnability), `disable: true` (refuses to resolve, not
  listed), `hidden: true` (not listed, still spawnable), `color: "#rrggbb"`
  (agent picker), `steps: <int>` (ceiling on tool rounds per turn,
  wherever the preset runs -- a subagent, a headless `minimal run`, a TUI
  tab; a spawn request may lower it, never raise it, and a child is told its
  budget and how its last round takes the answer. The last round is for the
  answer, in two tiers. First a cache-safe nudge: the round's request is a
  normal round's (same tools, tool choice, thinking and parameters, so the
  prompt cache holds), behind a notice asking for the answer -- for a
  `tool_choice: required` or `final` preset offered a tool that ends the
  turn (a node's `submit_result`), the call that submits it -- and a call to
  any tool that does not end the turn is refused unrun. Only when that round
  does not end the turn comes the hard yank: one more request that, for such
  a preset, offers only the tools that end the turn with a call demanded,
  and for any other turns tools off; it is the one request at the limit
  that misses the cache. Background work the turn started (a command or python code past
  its foreground wait or detached, a subagent started without waiting) is
  waited for before the last round, never stopped, and its results reach
  the model first; each task's own limits bound the wait (a task with
  none -- a server, under `tools.max_runtime_s: 0` -- holds it until the
  turn is cancelled), and cancelling the turn ends it. A subagent's parent receives such an answer labelled
  as possibly incomplete; a headless run that ends there exits 2). A
  `permission:` block is refused (a load error naming the replacement):
  write the rules as the `permissions` of the `plugins:` entries.
- **`tool_choice: auto|required|final`** -- how the preset's turns end
  (default `auto`: the model may end a turn in prose). `required` demands a
  tool call on every request; `final` lets the model work freely but ends
  the turn only through a tool that ends it (a node's `submit_result` or
  `report_failure`) or the `steps` ceiling, and a prose reply before that
  gets one reminder with a call demanded. Unset or empty is `auto`; any other
  value is a load error. The
  node plugin's README has the details for pipeline nodes.
- **`retention: CLASS`** -- the retention class a session started on this
  preset is kept under (`keep`, or a `sessions.retention_classes` name; a
  duration is refused at load). An undefined class refuses the session start.
  Ignored, with a notice, in a project-local preset. See
  [Session retention](#session-retention).
- **`parameters:`** — provider request parameters for this preset, a map
  passed through verbatim and overriding the model config's values
  (`parameters: {reasoning_effort: high, seed: 7}`). A top-level
  `temperature`, `top_p` or `reasoningEffort` is a load error naming
  `parameters:` (`minimal-server --migrate-config` moves them). Request fields the harness owns (`tools`, `tool_choice`,
  `messages`, `stream`, `model`) are refused. Values keep their YAML type, and a
  quoted value stays a string (`"007"` is not 7).
- **`context_contributors:`** — which plugins' context sections (the
  project-context plugin's `AGENTS.md`, `memory`'s saved entries, ...) this
  preset's sessions get, by plugin name. `{enable: [...]}` is exactly those
  (`{enable: []}`: none). A pipeline node whose contract must not depend on
  the directory it runs in or on what was saved to memory sets
  `{enable: [permissions-brief]}`, keeping only its own permission rules;
  `{disable: [...]}`
  is every section but those. Absent = all of them. One or the other, not
  both. It only narrows: a disabled plugin contributes nothing. A name no
  running plugin
  registered a section under warns per session. Applied when the session
  starts (and on resume) with the preset it starts with: the context is
  frozen for the prompt cache, so `/agent` mid-session does not re-filter it.
- **Every other frontmatter key is an error.** A typo'd key (`allowed-tools`)
  used to ride to the provider as a request field. The fields of the earlier
  permission model — `allowed_tools`, `permission_mode`, `permission`,
  `plugin_permissions` — are refused with their replacement in the error
  (`minimal-server --migrate-config` rewrites them; see
  [Upgrading](#upgrading-from-permissionsjson)).
- **No `//` comment keys.** A key starting with `//` is a comment in the JSON
  config files, but the frontmatter is YAML: write a comment with `#`. A `//`
  key is an error at any depth -- at the top, as a `plugins:` entry or field,
  in an entry's `permissions` or `options`, under `parameters:` -- naming
  the key and where it sits
  (it used to be dropped silently, or sent to the provider under
  `parameters:`). `minimal-server --migrate-config` lists each one, in the
  config dir's presets and the project's, and rewrites none: turn it into a
  `#` comment or delete it.
- **Project-local presets** (loaded only for trusted directories — see
  `project_local.*`) — a session's project root (walked up to the
  enclosing git worktree root, `ProjectDirs`) is searched for
  `<dir>/.minimal/agents/<name>.md` BEFORE the config dir; the nearest declaration wins
  and a project preset shadowing a global one is logged. Project presets are
  merged into the agent picker listing (the picker sends the client's project
  root) and resolve with the session's root for `/agent` and subagent spawns.
  Project-local problems surface at resolve time as resolve errors/warnings,
  not at startup. Per `plugins:` field: `permissions` can only narrow what
  the defaults give ([Defaults and presets](#defaults-and-presets));
  `enabled_tools` is taken as written (offering a tool grants nothing a
  rule does not); `options` reach the plugin as written, the project's
  trust being the gate (a `tools-python` package list installs).
- **Project-local skills** (same trust rule) — the same walk scans `<dir>/.minimal/skills/*/SKILL.md` plus
  the Claude-compatible `<dir>/.claude/skills/*/SKILL.md` and
  `<dir>/.agents/skills/*/SKILL.md`; the nearest directory wins on a name
  collision and a project skill shadows a global one. A skills directory or
  skill that is a symlink out of the project's root is not loaded (logged).
  A description longer than 1 KiB is cut in the listing. The `skill` tool's
  preset-scoped description (see the preset-scoped tool definitions note
  above), the skills slice's resolution, and the tool itself all
  consult the same session-scoped view, so the description never advertises a
  skill the tool would refuse.
- **Skill access (the `skills` plugin)** — a preset's `plugins: {skills:
  {permissions: ...}}` slice over the plugin's default (changed, rarely, in
  `plugins.d/skills.json` `"permissions"`); a preset entry replaces the
  default for that name — a project-local preset can only narrow what the
  default gives, a `preload` counting as `allow`. The
  list form means every entry is `allow`; the map form gives per-skill `allow`
  (listed, tool loads outright), `ask` (listed, marked "(asks before
  loading)"; loading prompts with the stable grant key `skill:<name>`, so
  "always" covers later loads of that skill only), `deny` (hidden; the tool is
  refused), and `preload` (the full body ships in the system prompt and
  survives compaction like any constant section; not tool-callable). `"*"` is
  legal in both forms and an explicit entry beats it for that name.
  `"@learned"` covers every **learned skill** (frontmatter `learned: true`, as
  the `memory` plugin's `memory_save` writes them; honoured only in the
  global `skills/` and the worktree root's `.minimal/skills/`, where memory writes --
  a skill in `.claude/skills/` or `.agents/skills/` claiming it is not
  learned) and sits between the two:
  name entry, then `@learned`, then `*`, else deny. The plugin's default is
  `{"@learned": "allow"}`, so every preset may load what the model taught
  itself. Skills are rescanned when their files change, so a skill
  saved mid-session loads at once (the tool's listing stays as the session
  started). Deleting the `learned:` line makes a skill an ordinary one. A
  subagent's skills are its own preset's, never its parent's. A preload is
  never tool-loadable: the body is already in the prompt.
- **`prompts/<name>.md`** — system prompt fragments (e.g. `compression.md`;
  `subagent.md` is the `subagents` plugin's prefix for every spawned child).
  Read when used: every new session or child reads them as they are on
  disk, and a live one at `/reload` (below). Missing `compression.md` →
  no default compaction prompt.

### Hot reload: editing prompts while sessions run

Prompt content is read when it is used, so editing it needs no restart:

- **New sessions** — a new tab, a resume, a fork, a spawned subagent — read
  the agent presets, `prompts/*.md` (`compression.md`, `subagent.md`,
  `compression-structured.md`), skills, context sources (`AGENTS.md`,
  memory) and command files as they are on disk now. A preset or prompt an
  edit broke refuses the spawn, naming the preset and the reason.
- **A live session** keeps the prompt it started with — its preset, its
  prefix, its context sections — until you type **`/reload`** in it, so an
  edit never changes a running conversation's request behind your back (it
  would re-send the whole context uncached). What is read only when used
  reaches every session at its next use: a skill's body, a command file.
  The structured compaction prompt is not one of those: its schema is part
  of the request, so a session keeps the reading it started with, like its
  preset. `/reload`
  re-reads everything above for that session and applies it at once —
  typed mid-turn, at the next tool-call return, then the turn continues;
  the model is not told. The answer lists what changed and about how many
  tokens the next request re-sends without the provider's prompt cache, or
  says nothing changed (the cache is kept); it names what did not load,
  and the sessions this one launched, which it leaves as they are (type
  `/reload` in their tabs). An
  edit that broke the preset leaves the session as it was. Headless:
  `minimal run --resume <id> /reload`.
- **Commands**: an edit to a command file runs at its next invocation, in
  every session. A global command file added or removed is picked up at the
  next session start or `/reload` in any tab, which rescans `commands/` when
  anything in it changed (`/reload` lists each `/x added`, `/x removed` or
  `/x re-read`, and a file that did not load, with why). Typing `/` or
  listing commands never rescans the global directory. A command already
  running finishes as it started. Project commands are rescanned on their
  own.
- **Settings saved from `/config`**: `settings.json`'s live fields --
  `default_agent_preset`, `default_model`, `fallback_models` and
  `compaction.compaction_strategy` -- apply without a restart, to every
  session started from then on. A
  running session keeps its agent and model; it takes a changed compaction
  strategy at its `/reload` (the answer says `compaction strategy: summarize ->
  structured` and lists the strategy's tool as added or removed). A
  `plugins.d/*.json` field marked live in `/config` is taken by its plugin
  at once. A hand edit of either file waits for a restart.
- **What still takes a restart, and why**:
  - every other `settings.json` field. Most are read into each session's
    loop and wiring at startup: the other `compaction.*` keys, `tokens.*`
    (a session caches the counts it took), `tools.*`,
    `provider_retry.*`, `background_wake`, `pause_auto_resume_on_submit`,
    `context_contributors.*`, `tools_view.*`, the permission run mode and
    advisor. `logging.*`, `sessions.*`, `server.*`, `session_db_path` and
    `project_local.mode` are the process's lifecycle, its store and its
    trust posture, where a restart is the honest signal;
  - `providers.json`: a change needs the shared provider instances dropped
    and a rule for the sessions running on them;
  - `hooks.json`: its hook points are sealed at startup, so sessions emit
    hooks without a lock;
  - `plugins.json` (which plugins load, their aliases), `mcps.json`,
    `channels.json` and `decision-advisor.json`: what is loaded and
    registered is fixed for the process;
  - a `plugins.d/*.json` field not marked live, and its `permissions`
    member (the operator's slice, read at startup).

---

## commands/ (custom slash-commands, `commands-md` plugin)

Every `commands/*.md` file becomes a `/`-command (the file stem is the name).
Step-by-step walkthrough with runnable examples:
**[docs/COMMANDS_HOWTO.md](COMMANDS_HOWTO.md)**.
Discovery merges `<config>/commands/` (global: loaded at server startup and
rescanned at a session start or `/reload` when a file there was added,
removed or changed) with the SESSION's own project root's `.minimal/commands/`
(registered lazily, the first time a session rooted there needs its
catalog, then cached for that root and rebuilt when a file there changes —
`ProjectCommandSource`); the nearest
directory wins a stem collision, and a project command may shadow a global
markdown command of the same name (never a built-in or plugin command). A
global file named like a built-in or plugin command is not loaded: that
command keeps the name, and the startup check and `/reload` warn (rename the
file, or give it a `plugins.json` alias `"commands-md.<stem>"`). The composed prompt is submitted as the turn itself via
the sanctioned shorthand path — results of the RUN (errors, the submit
notice) never enter the chat.

```markdown
---
description: Deploy the thing          # autocomplete text
args: [env]                            # required, bound to positionals in order
optional: [namespace]
sources:                               # execution lives HERE, not in the body
  branch:
    run: ["/usr/bin/git", "branch", "--show-current"]   # argv, each entry a template
  summary:
    run: ["/bin/sh", "-c", "make summary \"$1\"", "--", "{{ env }}"]   # a shell, values after --
    output: {type: json, fields: [plan]}               # addressable fields
    timeout: 30                        # seconds; default 600; 0 = infinite
    output_cap: {max: 50000, on_exceed: confirm}       # token estimate; confirm|fail
---
Deploy {{ env }} from {{ branch }} per {{ output.summary.plan }}.
```

- **The body is an inert template**: Jinja's syntax as
  [inja](https://pantor.github.io/inja/) implements it (`{{ x }}`,
  `{% if %}`/`{% for %}`, `{# comment #}`, functions such as `default`,
  `exists`, `length`, `join`), compiled when the file loads -- a body that
  does not compile refuses the file, with its `file:line:col`. It renders
  against these values:

  | Name | Value |
  |---|---|
  | `args` | the typed arguments joined with spaces |
  | `positional` | the typed arguments, a list from `positional.0` |
  | each `args:` / `optional:` name | its argument (an unfilled optional: `""`) |
  | each source name | its stdout, trailing newlines stripped |
  | `output.<source>` | a JSON source's parsed stdout (`output.<source>.<field>`) |
  | `json.<name>` | the JSON text of `args`, an argument or a source (a JSON source: its parsed output), `json.positional.<n>`, `json.output.<source>.<field>` -- for a body that is a JSON document, e.g. a node preset's input |

  A string renders as itself, null as nothing, anything else as its JSON. A name the
  invocation does not define is an error when the command runs (a position
  not typed included: `default(positional.2, "")`), naming its
  `file:line:col`, and nothing is submitted; so is a prompt past 4 MiB. An
  empty string is true (`{% if x != "" %}`). Single braces are text, and
  so is a line starting `##`; `{{ "{{" }}` writes a literal `{{`. Inserted values are never re-evaluated; a
  template reads no file, no other template (`include`/`extends` are
  refused) and no environment. A declared name must start with a letter or
  `_` and hold only letters, digits, `_` and `-`; `args`, `positional`,
  `output`, `json`, `true`, `false`, `null`, `and`, `or`, `in` and `not` are
  taken. A truly empty composed prompt, a missing required argument, or a
  failed source is a hard error too.
- **Sources are flat**, evaluated in declaration order. A source is `run:`,
  an argv list whose every entry is a template -- the body's syntax and
  values, compiled when the file loads (a `file:line:col` for one that does
  not compile) -- rendered to exactly one argument each. An entry reads the
  arguments and the sources declared BEFORE it (`{{ branch }}`,
  `{{ output.src.field }}`, `{{ json.x }}`); its own and later sources are
  not defined yet, and a name not defined is an error when the command
  runs, as in the body. No shell parses an entry: the program gets the list
  as rendered, each entry and the whole line at most 4 MiB.
- **An entry that renders to exactly `""` is left out** of the command
  line -- how an optional drops its argument:
  `"{% if n != \"\" %}--max-count={{ n }}{% endif %}"`, or `"{{ n }}"` alone.
  So an empty argument cannot be passed.
- **A shell is a program like any other**, given its script as one fixed
  entry and the values as entries after `--`:
  `run: ["/bin/sh", "-c", "git log -n \"$1\" -- \"$2\"", "--", "{{ count }}", "{{ path }}"]`.
  The shell takes `--` for `$0`, so the first value is `"$1"`. Values go
  after `--`, never into the `-c` script: the shell would parse them as
  code. An empty value is left out there too, moving the ones after it down
  a parameter: give an optional a value that is never empty
  (`"{% if n != \"\" %}{{ n }}{% else %}-{% endif %}"`) or branch in the
  script on `$#`.
- **No body** → the prompt is the sole text source's stdout (a CLI util that
  computes the whole prompt).
- **Per-turn overrides**: frontmatter `model: <provider>/<model>` and
  `agent: <preset>` ride as PER-TURN overrides: the turn the command submits
  runs on the borrowed model and/or preset (a borrowed preset brings its
  prompt and policy, not its `model:`), the session's sticky choices
  untouched; a malformed `model:` refuses to load, an unresolvable one fails
  the turn with a named error.
- **Only these keys.** The frontmatter takes `description`, `args`,
  `optional`, `model`, `agent` and `sources`, and a source `run`,
  `output`, `timeout` and `output_cap`. A source's `sh:` (the shell string
  before `run:` entries were templates) refuses the file, naming the
  `run: ["/bin/sh", "-c", ...]` form; `--migrate-config` rewrites it
  ([Sources are argv templates](#sources-are-argv-templates)). Any other key (a typo, another
  tool's `allowed-tools` or `argument-hint`) refuses the file at load, with a
  warning naming the key and the file; `minimal-server --migrate-config`
  lists such files.
- **A `$` or a backticked `!` in the body is prose.** A `$ARGUMENTS`
  (opencode's spelling, which an older release rewrote) fails to load,
  naming `{{ args }}`; `minimal-server --migrate-config` converts old files
  (see [Coming from opencode](#coming-from-opencode)), and bodies in the
  placeholder syntax before templates too
  ([Command bodies are templates](#command-bodies-are-templates)).
- **Failures** (nonzero exit, timeout, missing JSON field, declined cap) surface
  as error status lines; nothing is submitted and nothing reaches the model.

---

## scheduler (scheduled prompts)

A bundled plugin, enabled by default, that lets the model schedule a prompt
to come back to its own session later: once (`schedule_prompt_after`,
`schedule_prompt_at`) or on a 5-field cron schedule in local time
(`schedule_recurring_prompt`), with `list_schedules` and `cancel_schedule`
for its own. The bundled `helper` and `build` presets list it. It takes no
settings (`plugins.d/scheduler.json` may carry only `"permissions"`; all five
tools default to `allow`).

**Commands.** `/schedules` lists every schedule on the server -- id, next
run, how often, the session that set it, the prompt's first line -- and
`/unschedule <id>` cancels one, whichever session set it. The session that
set it is told, as `<signal source="scheduler" signal="cancelled"
schedule="sch-3">The user cancelled scheduled prompt sch-3 ("..."): it will
not run again.</signal>` (the prompt's first line), so its model stops
counting on it; like any signal this wakes an idle session for a short turn.
Only a live session is told: one the reaper closed is not reopened for it,
and a deleted one has nothing to hear. The model's own `cancel_schedule`
sends nothing.

**Firing.** A due prompt arrives in its session as `<signal
source="scheduler" signal="prompt" schedule="sch-3">` (a late one adds
`due="..."`, below): an idle
session wakes for it, a busy one reads it between model rounds; a paused one
writes it into the transcript at once and answers it when it is resumed, so
it is kept even if the server exits first. A session the reaper closed is reopened from the store
the way a `--resume` reopens it (its preset's run mode; nobody attached, so
`sessions.initial_attach_guard_seconds` after its work is done it is
collected again). A deleted session's schedules are dropped.

**The server stays up while a schedule is pending.** Like a client or a
running task, a pending schedule holds the idle exit (`server.idle_grace_ms`)
off, however far ahead it is; with none left the server exits by the usual
rules once the woken session's work is done. A `minimal run` that schedules
and exits leaves its server waiting to fire.

**Catch-up (best effort).** Schedules survive a restart (plugin storage).
A run that came due while the server was down, or the machine asleep, fires
once when the server is next started (by any client); 2 minutes or more late,
it opens with a note saying so and when it was due, and its frame
carries `due`. A recurring schedule's other missed runs
are not replayed: the note counts them, and the schedule continues with its
next run after that moment. Nothing starts a server to catch up.

**Bounds.** At most 20 schedules per session and 200 per server, a prompt of
at most 16 KiB, a one-time schedule at most a year ahead; a refusal says which.
See [plugins/server/scheduler/README.md](../plugins/server/scheduler/README.md).

## tools-python (persistent Python interpreter)

A bundled plugin giving the model a persistent per-session Python interpreter
(`python_exec` and its companions) and `/python [restart]` for the operator.

**The environment is per-project; the state is per-session.** Every session,
tab, and subagent working in one `project_root` shares ONE venv at
`<project_root>/.venv` (created on demand with `uv venv`, else
`python3 -m venv`); each session gets its OWN interpreter process, so globals
and live connections never collide. The interpreter binary is
`<venv>/bin/python` when the venv exists (a `.venv` without its
`bin/python`, left by a failed creation, does not count), else the bare
`python` fallback from plugin config.

**Declaring the environment** — in an agent preset:

```markdown
---
name: rev
plugins:
  tools-python:
    options:
      packages: [impacket, pefile==2023.2.7]
      requirements: [requirements.txt]
---
```

`packages` takes pip requirement specs: a registry name with optional extras
and version specifiers (`pefile==2023.2.7`, `requests[socks]>=2`), or one that
names where its package comes from -- a URL, a path (a relative one from the
project root), `name @ url` -- which is installed from there. Only a spec starting with `-` is refused: the installer
would read it as an option (`--index-url`, `-e`). The presets this project
ships name registry packages only.

The declared set is ensured additively at every interpreter start
(`uv pip install --python ...`, else the venv's own pip; `requirements:` paths
are passed with `-r`, resolved against the project root). The declared contract
is diffed against the running interpreter on EVERY call:

- **new package names / requirement paths** → auto-installed into the shared
  venv (immediately importable by the running interpreter) and noted in the
  result;
- **a same-name different-spec declaration** (`pefile==2024.1.1` while the
  session runs `2023.2.7`) → a one-time rejection naming the conflict — the
  shared environment is never silently re-versioned; install manually or
  restart with `python_restart`;
- a venv appearing under a bare (system-python) interpreter → a one-time
  notice; `python_restart` moves the next `python_exec` into it.

**Waits demote, never destroy.** `python_exec` waits for its code up to
`tools.auto_detach_s`; then (or on `turn.background`, ctrl+alt+b, or on turn cancel) the request
CONVERTS to async — the interpreter and its state are untouched, and when it
finishes the result reaches the model as a separate `<task-result>` message
at the next turn boundary (not as the call's tool result; on an idle
session, in the next turn), or inside the turn through `wait_task`.
`detach: true` converts at once. The kill deadline is the model's optional
`timeout`, as in bash, never past `tools.max_runtime_s`, which applies when
it passes none. The interpreter itself is killed only by such a deadline
when the code ignores its interrupt, explicitly
(`python_restart`, `/python restart`) or
structurally (session terminate, server exit). A soft interrupt
(`python_interrupt`, SIGINT) fails the running request with
`KeyboardInterrupt` and preserves everything; the tool reports whether the
interrupt demonstrably landed.

---

## Coming from opencode

minimal reads only its own config shapes; nothing reads opencode's files at
run time. Two one-time steps bring an opencode setup over:

```sh
minimal-server --migrate-config --dry-run   # shows what would change
minimal-server --migrate-config
```

and the API keys opencode kept in its own credential store, re-entered once
(in the TUI), each bound to the host it is sent to and named from the
provider's entry:

```
/secret set anthropic <key> --host api.anthropic.com
```

with `"api_key": "secret:anthropic"` on that `providers.json` entry (see
[Secrets](#secrets)). The migration notes every converted entry left without
a key, and every reference to opencode's store it rewrote (below).

`--migrate-config` rewrites files in the config dir in place, backing each up
first as `<file>.pre-migrate` (a backup an earlier run left is kept: it is the
original):

- **`providers.json`**: an entry in opencode's shape becomes core's.
  `npm: "@ai-sdk/openai-compatible"` → `backend: "openai"` (another package
  needs `backend` set first); `options.baseURL` / `apiKey` / `headers` →
  `url` / `api_key` / `headers` (in `options.apiKey`, a whole-value
  `{env:NAME}` → `env:NAME`, and any other `{env:…}`/`{file:…}` is refused;
  `baseURL` and `headers` are carried as written); `models.<id>.limit.context`
  / `.output` → `context_window_tokens` / `max_tokens`; `models.<id>.options`
  → `parameters`; display `name`s are dropped. A native key already set wins,
  as it did at run time; what that drops is reported.
- **`secret:opencode-compat:<name>`** (opencode's store, read live by the
  removed plugin), anywhere in `providers.json` or a `plugins.d/*.json`, →
  `secret:<name>` (`secret:opencode-<provider or plugin>` when `<name>` is no
  valid secret name), noted with the `/secret set` that stores the key.
- **`settings.json`**: `small_model` → `compaction.compaction_model` (both set to
  different models is refused).
- **`agents/*.md`**: top-level `temperature`, `top_p` and `reasoningEffort` →
  under `parameters:` (a `parameters:` key of the same name wins).
  `reasoningEffort` is still sent as written; an OpenAI-compatible backend
  reads `reasoning_effort`.
- **`commands/*.md`**: `$ARGUMENTS` → `{{ args }}`, `$1`..`$9` → positions
  (`{{ default(positional.0, "") }}`, ...), each `` !`cmd` `` → a declared
  source running it through a shell (`{{ cmd1 }}`, ...; `run: ["/bin/sh",
  "-c", "<cmd>", "--", ...]`, a `$1` in it the script's `"$1"`, handed
  `{{ positional.0 }}`); `subtask: true`
  is dropped (`subtask: false` is reported, as a key commands-md does not
  read). Files in the config dir's `.opencode/commands/` are written,
  converted, into `commands/` (new files, so no backup; the originals stay
  and are no longer read). A `commands/<name>.md` already there is left
  alone, noted when it differs.

A project's own files are reported, never rewritten: run it from inside the
project and it lists the `.minimal/agents/` presets and `.minimal/commands/`
files still in opencode's shape, and any `.opencode/commands/` directory
(no longer read: move its files to `.minimal/commands/`). Whatever cannot be
carried over exactly is an error naming the entry, and this step leaves that
file as it was -- or, when the permission migration (above) rewrote it in
the same run, with only that rewrite (the error says so; the original is in
`<file>.pre-migrate`).

---

## Fatal vs warning at startup

**Fatal:** `settings.json` / `providers.json` /
`hooks.json` parse errors; a malformed `plugins.json` or an invalid entry in it; no usable provider; no agent preset at all; config/data dir missing or unwritable; session DB
failure; a **bundled** plugin failing to load (its `plugins.d` file refused
included); service/tool/command name
collisions; duplicate provider-kind registration; two plugins registering
one tool source; a
plugin's permission spec or model claiming another plugin's tool.

**Warning (startup continues):** anything a loaded
plugin reports about its own config (the `mcp` plugin: malformed `mcps.json` /
`channels.json`, MCP command/url and channel command problems) — printed under
the plugin's name; unregistered `backend` kind; an unresolvable
`default_agent_preset` or `default_model`; a `fallback_models` entry that
does not resolve or names `default_model`; broken
non-default presets; missing `prompts/compression.md`; a member a preset's
`mcp`/`sdk-tools` options name that the source does not know; unknown permission advisor; unknown
`compaction_strategy` (settings or an agent preset's frontmatter naming no
registered kind); a preset's `plugins:` entry naming no loaded plugin, or a
loaded one with no tools and no permissions or options; an `enabled_tools`
name its plugin does not register (a 1.2 split tool with the tools that
replaced it); a preset that does not resolve -- a tool listed under
another plugin's entry, options a tool source refuses, a permission slice
that does not fit the owning plugin; a `plugins.d` `permissions` member for a plugin that governs no
tools; a plugin model's lint (an MCP server, channel or skill a slice names
that does not exist, or an MCP `signals` key that is not `<channel>/<signal>`,
`<channel>` or `*`); a registered tool no plugin declares permissions for (it asks);
dangling aliases; a **user** plugin
failing to load.
