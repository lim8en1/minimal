# Plugin reference

Nearly everything interesting in minimal ships as a plugin using the same shape
a third-party plugin would: read/write/edit/bash, the OpenAI and Anthropic
providers, and the built-in `/`-commands are all bundled plugins, not
privileged code paths. Core owns *mechanisms*; plugins own the rest.

Plugins are shared libraries (`.so` / `.dylib`) loaded at startup, guarded by
an **ABI tag** (`<compiler-id>-<compiler-version>-cxx20-<system>` baked into
both host and plugin — a mismatch refuses to load). They are source-compatible,
not binary-compatible: rebuild them with the harness.

## Bundled server plugins (`plugins/server/`)

Installed to `<libdir>/minimal/plugins/server/`; an install removes the bundled plugins a release no longer ships, and the server then drops their `plugins.json` entries unless the file says `"retire_missing_bundled": false` (see "Discovery, enablement, replacement"; BUILD.md, "What gets installed"). All enabled by default unless noted. Every plugin that registers tools owns their permissions: the defaults in its `permission.hpp`, the keys in its README's **Permissions** section, changed defaults, rarely needed, in the `"permissions"` member of its `plugins.d/<name>.json` ([CONFIGURATION.md, Permissions](CONFIGURATION.md#permissions)).

| Plugin | Provides |
|---|---|
| `tools-fs` | Tools `read`, `write`, `edit` |
| `tools-search` | Tools `grep` (matching lines), `grep_files` (the files that match), `glob` (RE2-backed, linear-time regex) |
| `tool-ask` | Tool `ask_user` — structured model→operator questions (up to 4, options with descriptions, multi-select, optional free text), asked through core's plugin prompt (kind `ask`) and answered in the `ask-view` client plugin's modal; see ARCHITECTURE.md "Asking the user" |
| `tools-bash` | Tool `bash`; command `/restart-shell`; hook point `tools-bash.before_command`; per-session cwd/env retention |
| `tools-web` | Tools `web_fetch`, `web_search` (a search API spoken through a backend plugin, `search.backend`; the contract is `include/minimal/ext/tools-web/search_backend.hpp`); a per-host permission model for them (`{default, hosts}` in `plugins.d/tools-web.json` `"permissions"` or a preset's `tools-web` entry's `permissions`, see its README) |
| `tools-python` | Tools `python_exec`, `python_tasks`, `python_output`, `python_input`, `python_interrupt`, `python_restart`: a persistent per-session Python interpreter (a project `.venv` or declared packages when set up); command `/python` |
| `search-searxng` | The `web_search` backend `searxng` for tools-web (`"search": {"backend": "searxng"}`): a SearXNG instance's JSON API, or any API of its shape; `options.auth` bearer or basic; `http://` only on a private host, a numeric host read as `inet_aton` reads it (`010.1.2.3` is `8.1.2.3`). Inert unless selected. Also the `/secret import` format `searxng`: an env file with `SEARXNG_URL` and `SEARXNG_USER`/`SEARXNG_PASSWORD` or `SEARXNG_TOKEN`, stored as `secret:searxng` bound to the URL's host |
| `search-brave` | The `web_search` backend `brave` for tools-web: the Brave Search API's web search (`X-Subscription-Token`, `count` at most 20); billing (402, a spent monthly quota), rate and key errors told apart by status and `error.code`, the message naming `error.id` (Brave documents no request-id header), with the reset time from `X-RateLimit-Reset`. Inert unless selected. Also the `/secret import` format `brave`: the dashboard's key file (a key with whitespace or a control character is refused), stored as `secret:brave` bound to the API host |
| `search-ateve` | The `web_search` backend `ateve` for tools-web: the Ateve Search API (a POST with `{query, max_results}`, Bearer key); every documented error status classified, the message naming the status, `error.code` and `X-Request-Id` (and `Retry-After`, `X-Ateve-Limit-Scope` on a 429), never the body. Inert unless selected |
| `mcp` | The MCP client: `mcps.json` servers as tool source `mcp` (`mcp__<server>__<tool>` tools), their per-server permission model, `/mcp`, the `mcp.endpoint` the `mcp-view` picker reads, and `channels.json` channels as external signal channels. Limits in its `config` (`connect_timeout_ms`, `request_timeout_ms`, `max_list_pages`, `restart_cooldown_ms`). Disabled, nothing MCP remains |
| `provider-openai` | Provider kind `openai` (the plain chat-completions protocol) + model catalog for it, and its `@effort` variant params (a ladder the model's dialect reads, advertised rungs sent verbatim). Reads reasoning as `reasoning_content` or `reasoning`, and sends it back to the model that wrote it as `reasoning_content` (`options.reasoning_replay`). A platform's differences are a **dialect** plugin selected by an entry's `dialect` (the `openai-*` rows); it exports the contract, `minimal/ext/provider-openai/dialect.hpp`. Validates an openai entry's `dialect` and `options` when providers.json is parsed. The token counter `openai` (opt-in): the entry's dialect counts the request (`Dialect::CountTokens`) |
| `openai-openrouter` | provider-openai's `openrouter` dialect: the session id as a top-level `session_id` (sticky routing, default on), `parameters.cache_control` prompt-cache markers, the `reasoning` field and `reasoning_details` (both sent back to the model that wrote them), error `metadata.provider_name`/`raw`, catalog `context_length` and `top_provider.max_completion_tokens`, the `@effort` ladder from `reasoning.supported_efforts` (advertised rungs sent verbatim), and `options.app_id` attribution headers. Inert until an entry says `"dialect": "openrouter"` |
| `openai-litellm` | provider-openai's `litellm` dialect, for a LiteLLM proxy: discovery reads `max_input_tokens`/`max_output_tokens` and fetches `/model/info`, whose rows give each model's `@effort` ladder (advertised rungs sent verbatim) and fill a missing window or cap. Inert until an entry says `"dialect": "litellm"` |
| `openai-vllm` | provider-openai's `vllm` dialect: catalog `max_model_len`, the window a discovering entry needs for compaction (vLLM's errors are provider-openai's, read on every entry). Inert until an entry says `"dialect": "vllm"` |
| `openai-llamacpp` | provider-openai's `llamacpp` dialect, for `llama-server`: catalog `context_length`, else `meta.n_ctx`, else `meta.n_ctx_train`: the window a discovering entry needs for compaction (llama-server's errors are provider-openai's, read on every entry); a router's `--model` file or `--hf-repo` as the weights a metadata catalog looks the model up by; the server's own reasoning settings (`--reasoning off`, `--reasoning-effort`) as "no ladder"; every `@effort` rung verbatim, `@none` as `enable_thinking: false` for the chat template; the exact token count for the `openai` counter (`/apply-template`, then `/tokenize`). Inert until an entry says `"dialect": "llamacpp"` |
| `openai-deepseek` | provider-openai's `deepseek` dialect: DeepSeek's flat `prompt_cache_hit_tokens` as the cached prompt tokens. Inert until an entry says `"dialect": "deepseek"` |
| `provider-anthropic` | Provider kind `anthropic` (Messages API, prompt caching); the token counter `anthropic` (the API's `count_tokens`, opt-in per entry or model) |
| `metadata-modelsdev` | A metadata catalog over [models.dev](https://models.dev) for every backend kind: a model's missing context window, output cap and `@effort` ladder, after its config and its backend's listing (CONFIGURATION.md "Metadata enrichment"). Downloaded at the first lookup, never at startup or a session's start; stored in the plugin's data dir (`catalog.json`) and refreshed in the background (`plugins.d/metadata-modelsdev.json`: `refresh_hours`, `fetch_timeout_ms`). Offline, no answer, never a failed listing. Disabled, models get only what config and listings say |
| `metadata-huggingface` | A metadata catalog over [Hugging Face](https://huggingface.co), asked after `metadata-modelsdev`, for a model whose listing names its weights (the `llamacpp` dialect's `--model` file or `--hf-repo`): the upstream repository of exactly that name, and from its chat template the `@effort` ladder -- `@none` when it switches thinking off on `enable_thinking`, the `reasoning_effort` values it compares (also by membership in a named list or dict, or through an alias); an upstream without a template read through its GGUF copy's extracted metadata from the API, never a model file; never a guessed one (CONFIGURATION.md "Metadata enrichment"). Looked up at a listing fetch, never at startup or a session's start; answers stored in the plugin's data dir (`answers.json`) and checked again by ETag (`plugins.d/metadata-huggingface.json`: `refresh_hours`, `fetch_timeout_ms`). Offline, no answer, never a failed listing. Disabled, nothing is asked |
| `tokens-estimate` | The token counter `estimate`, the one settings.json's `tokens.counter` names by default: a request's serialized bytes -- text, tool inputs, tool definitions -- over `bytes_per_token` (`plugins.d/tokens-estimate.json`, default `4`). A guess, not a tokenizer: code and non-Latin scripts run denser. Disabled, a model with no counter of its own is sized only by what its backend reports (CONFIGURATION.md `tokens.*`) |
| `commands-core` | Commands `/help`, `/clear`, `/compact`, `/reload`, `/agent`, `/model`, `/sessions`, `/secret` (named secrets in `<data dir>/secrets.json`, referenced as `secret:<name>`; `/secret import` reads a key file in a format a plugin's `SecretImporter` provides) — `/mcp` is the `mcp` plugin's, `/subagent-model` the `subagents` plugin's |
| `commands-md` | Turns `commands/*.md` files into `/`-commands (config dir and project `.minimal/commands/` — see CONFIGURATION.md, how-to in COMMANDS_HOWTO.md). An edited file runs at its next invocation; the global files are its replaceable command set, rescanned by its reloadable `commands` at a session start or `/reload` when the directory changed (a name a built-in or plugin command holds is left out, with a warning) |
| `checklist` | Tools `checklist_set`, `checklist_update`, `checklist_view` + cross-plugin RPC endpoint `checklist.rpc`, and the `checklist.endpoint` whose push stream `checklist-view` subscribes to. A session's list outlives its end (a resume keeps it) and goes when the session is deleted or purged (`OnSessionDeleted`) |
| `sdk-tools` | Tools served by a connected SDK client (tool source `sdk`, tools `sdk__<toolset>__<tool>`): the client subscribes to `sdk-tools serve`, each call is pushed to it, and its `result` call answers. Routed per session (`bind`); default permission allow. Inert until a client connects. See its README |
| `signals-message` | Tools `message_session` (message a session by id, or `"parent"`) and `search_sessions` (find sessions and their relation to you), on the core `signals` and `session_support` services |
| `scheduler` | Tools `schedule_prompt_after` (`delay_minutes`), `schedule_prompt_at` (`time`, local `YYYY-MM-DD HH:MM`), `schedule_recurring_prompt` (`cron`, 5 fields, local time), `list_schedules`, `cancel_schedule`, and the commands `/schedules` (every schedule on the server) and `/unschedule <id>`: the model schedules a prompt to come back to its own session. A due prompt arrives as a signal on the plugin's `scheduler` channel, addressed to that session (`core.signals`' `DeliverExternalTo`), which is reopened from the store first when the reaper closed it (`core.session_support`'s `ReopenSession`); a deleted session's schedules are dropped (`OnSessionDeleted`). While any schedule is pending the plugin holds one `core.pending_tasks` task, so the idle exit waits for it as it waits for a client. Kept in plugin storage; a run missed while the server was down fires once at the next start, saying it is late, and a recurring one goes on from then. At most 20 schedules per session and 200 per server. Disabled, nothing fires and nothing holds the server. See its README |
| `tasks` | Command `/tasks`, the `tasks.endpoint` (`list` + a `changes` push stream) `tasks-view` reads, and the tools `wait_tasks` (`until`: `all`/`any`, `wait_s`) and `wait_task` (`task_id`, `wait_s`): every session's background tasks, whichever producer runs them (bash, python, non-blocking subagents), indexed from `SessionObserver::OnBackgroundTask`. They wait inside the turn and return the finished tasks' results inline, taking each out of the injection queue (`ToolContext::claim_task_result`) so it is delivered once and wakes no turn -- how a preset that may only end its turn through a tool call (a node) waits for work it detached. In memory; a session's tasks are dropped when it ends. Disabled, both are gone and results arrive as `<task-result>` messages as before |
| `cost-tracker` | Command `/cost` (`/cost by hour\|day\|week\|month [N]`: every session's spend by local period; `/cost project [by …]`: only the sessions started in this session's project directory or under it); startup auto-refresh of pricing snapshots (also `minimal plugin call cost-tracker refresh_rates`); per-session cost accumulation; RPC endpoint `cost-tracker.rpc`, and the `cost-tracker.endpoint` whose totals push stream `cost-view` subscribes to and whose `spend` method answers spend by period (`minimal plugin call cost-tracker spend '{"by":"day","format":"text"}'`; `"project": "<dir>"` narrows it, and `list`, to that directory tree); a spend ceiling per run, its subagents included (`minimal run --plugin-option cost-tracker.max_usd=5`, or `max_session_usd` for every run), and per run group (`cost-tracker.group_max_usd`, usually set on the group: `minimal group create --plugin-option cost-tracker.group_max_usd=20`): a round gate refuses the next request once the spend reaches it, failing closed when the spend cannot be priced; `/cost group` and `totals {"group": id}` sum a group split by member; `totals_many {"session_ids": [...]}` answers a page of sessions in one call (session-view's member-tree cost column) |
| `auto-naming` | Session observer that titles sessions after their first turn, and gives run groups a display title from their first member's first message (~100 tokens per session; the core `session_support` service). Formerly `session-titler`. **Ships disabled** |
| `skills` | `SKILL.md` instruction bundles: the `skill` tool, its per-skill permission model (a preset's `skills` entry's `permissions` over `plugins.d/skills.json` `"permissions"`), the per-preset listing in the tool description and preloaded bodies in the system prompt (a learned skill only where memory's `memory.learned_visibility` says the preset reads its scope: otherwise the gate and the tool treat it as unknown), and the project's skill dirs in the trust prompt; the reloadable `skills` names at `/reload` the skills that do not load. Disabled, no skill concept remains |
| `memory` | Tools `memory_save`, `memory_read`, `memory_forget`: facts and learned skills the model saves for later sessions, as markdown files (`.minimal/memory/`, learned `SKILL.md`s) under one token budget; every saved entry of a scope the preset reads is in each session's Memory section (context contributor); `/memory` and the `memory.endpoint` the `memory-view` modal reads. A preset narrows each scope (its `memory` entry's `options.scopes`: off, read, read_write) through per-preset tool definitions, and Provides `memory.learned_visibility` (`minimal/ext/skills/learned_visibility.hpp`) so the skill tool lists and loads only the learned skills a preset reads (a scope turned `off` is unknown to it, named directly too). See its README |
| `project-context` | The project's instructions file (`AGENTS.md`, else `CLAUDE.md`) as the first section of every session's context (context contributor, priority 0), for trusted projects only (`project_local.mode`); a preset opts out with `context_contributors`. Config: `{"files": [...], "max_bytes": 262144, "search_ancestors": false}`. Disabled, no instructions file is read |
| `permissions-brief` | A session's permission rules as a section of its system context (context contributor), rendered once from the rules its calls will meet. Allow-only: one line per offered tool with ask counted as denied, each permission model's summary, and the brief notes of the listed rules' specs (tools-bash's: how shell commands are matched). Any other run mode: only what no prompt can approve -- tools denied by default (with their exceptions), deny patterns, denials outside the project, the lines of models that deny something, and the listed rules' notes; no section when nothing is denied. No config. Disabled, no section is added |
| `compaction-structured` | The `structured` compaction strategy: the summarizer answers through a `record_summary` tool call, validated against its schema and rendered through a template into the summary (by default: task, done, next steps, topics, important, lessons, future tasks). `prompts/compression-structured.md` holds the instruction (its body) and, in its frontmatter, the tool's description, schema and template; a preset picks another file with `plugins: {compaction-structured: {options: {prompt: <name>}}}`. Re-read at each session start and `/reload` (the reloadable `compaction`; a changed schema is `record_summary schema changed`). Only sessions compacting with `structured` declare `record_summary`; `compaction_strategy: summarize` (live from `/config`) is its off switch. Disabled, a setting or preset naming `structured` warns at startup and falls back to core's `summarize`, and `/config` refuses switching to it |
| `node` | Pipeline nodes. A preset's `node` entry's `options.input_schema` gates the prompt (a turn gate: not JSON or a violation, then `STOP_REASON_REJECTED`, `minimal run` exit 65); its `options.input_template` (a Jinja template, `minimal/common/template.hpp`, compiled when the preset resolves) renders the validated input, as `input`, into the prompt the run receives -- a `minimal run` prompt and a node spawned as a subagent alike; an input it cannot render (a name it does not define) is rejected like a violation, the template's line:col in the reason; its `output_schema` becomes the `submit_result` tool's input schema (strict when closed and fully required), every call is validated, and a valid call finishes the turn with its input as the turn's structured result (`--output-format result`). `report_failure {reason}`, offered beside it, finishes the turn as failed instead (`TurnCompletedEvent.result_failure`, `minimal run` exit 7), so a task the input does not support is reported as failed rather than as a value shaped to pass the schema. A preset with an `output_schema` gets both tools whatever its `enabled_tools` say (the plugin implies them), a node spawned as a subagent included; the permission rules still apply, so a `deny` refuses the call. Pair with the preset's `tool_choice: final` (free rounds; a prose ending gets one reminder and a request that demands the call) or `required` (every request demands one; a reply without a call gets the same one reminder). Either way, a preset with `steps` (or a spawn's step limit) runs only calls to these two tools on its last round -- a cache-safe nudge: the request is a normal round's, only the notice and the refusals are new -- and when that round does not end the turn, the hard yank follows: one more request that offers only them, with the call demanded; without `steps` (as in `examples/agents/node-extract.md`) the turn is unbounded and neither applies. Exports its contracts to other plugins (`include/minimal/ext/node/contracts.hpp`, Provided as `node.contracts`: a preset's input/output schemas, the input check, and the prompt an input becomes), which `subagents` uses for a node preset spawned as a child. Disabled, neither tool is offered and `--output-format result` exits 6 |
| `subagents` | Tool `spawn_subagent(agent_preset, task, session_id?, blocking?, max_turns?, model?)`: a task run by a child session started -- or, with `session_id`, continued, live or stored, switched to the preset and model named -- through core's `core.child_sessions` (`Start`/`Continue`); only the child's launcher or a session above it may continue it. `task` is a brief, or a node preset's JSON input (a form of `task` per node preset, an `anyOf` on the property; a JSON string is read leniently). Owns the policy -- the spawn permission per target preset (a preset's `subagents` entry's `permissions`, a list of the targets allowed, or per-target rules), the limits `max_concurrent`/`max_depth`/`max_per_run` and the fallback `default_model` (`plugins.d/subagents.json`, all live), the model order, naming the `prompts/subagent.md` prefix (core reads it per child), the result the parent reads (a tool result, or a `<task-result>` plus a background task for a non-blocking child), hook points `subagents.started`/`subagents.completed`, the command `/subagent-model` (kept in its plugin storage), and the parent's and child's subscriptions to each other through `core.signals`. A node preset's JSON task is checked against its schema before the child starts, and the child is seeded with the prompt the node renders of it (`USES node`). A deleted session's `/subagent-model` choice goes with it (`OnSessionDeleted`). Disabled, no session can spawn. See its README |
| `repetition-guard` | Stops a model stuck repeating itself. As a stream guard, it cuts off a response repeating one block of text or thinking verbatim (by default at least 8 times over at least 2 KiB). As a round guard, it stops a turn whose tool rounds make the same calls and get the same results 10 rounds in a row, or 4 when every result is an error. `plugins.d/repetition-guard.json`, all live. Without it, a looping model bills until `max_tokens` or the `steps` ceiling. Core does the stop: no retry and no further provider call, the stored message keeps one cycle of a text loop, an error names the plugin, and the turn ends `STOP_REASON_GUARDED`. Disabled, neither is watched |
| `decision-advisor` | A permission advisor (docs/EXTENSIBILITY.md §3): a decision model answers yes/no hazard questions, chosen by why the call asks, and a table allows a call only when every answer is a clear no and denies one on a clear harmful yes; the rest reach you as usual; settings in `decision-advisor.json`. **Ships disabled** |

## Bundled client plugins (`plugins/client/`)

Installed to `<libdir>/minimal/plugins/client/`. Four provide what the TUI
cannot start without (**required**): replace one by disabling it in
`client-plugins.json` and enabling a plugin that provides the same.

| Plugin | Provides |
|---|---|
| `chat-view` | **Required.** The chat surface (exclusive `chat_surface` slot): the transcript and the turn in flight, row folding, timestamps, line-granular scrolling, the row cursor, `chat.copy`/`chat.copy_code`. Draws rows through the message and display renderers |
| `prompt-editor` | **Required.** The prompt editor (exclusive `prompt_editor` slot): multi-line editing with soft wrap, undo/redo, history recall, bracketed paste, `@`-mention and `/`-command suggestions |
| `ui-kit` | **Required.** The widget kit (exclusive `widget_kit` slot) every view draws with: the filterable menu, the schema form, the model selector, the filterable paged list/tree and its finder, the modal chrome |
| `consent-prompts` | **Required.** The prompt renderers for core's `permission`, `permission_batch` and `confirmation` kinds: the permission modal (answers, grants for the run, deny with a message), the batched approvals list (several waiting in a unit, answered one by one or all at once) and the confirmation modal; another member's question is marked `⤷ from <asker> › "<title>"`. `client-plugins.d/consent-prompts.json`: `typing_guard_ms` (default `600`, `0`-`5000`; `0` turns the guard off) -- a prompt that appears within it of the user's last key takes keys as typing until they stop that long |
| `chat-renderers` | Fallback renderers for every chat row kind (messages through the markdown engine, thinking, tool activity, attachments, system notes, switches, compactions, delivered signals) and the core display kinds (`diff`, `file`, `process`, `markdown`). A plugin claiming one kind replaces just that one. Disabled: rows read as plain text |
| `markdown-md4c` | The markdown engine (exclusive `markdown_engine` slot): GFM via md4c, code highlighted by the host's highlighter, streaming reparse on a debounce. Disabled: core's plain-text engine |
| `syntax-grammars` | The tree-sitter grammars (cpp, python, javascript, typescript, bash, json, yaml, rust, go) for the host's highlighter. Disabled: code renders plain |
| `tab-bar` | The tab bar (exclusive, optional `tab_bar` slot): a cell per tab -- one per unit of work -- with the shown run, the unit's other runs (`+N`), its state and attention mark; click to focus. Disabled: no bar |
| `session-status` | The status bar's usual segments: `{permission_mode}`, `{activity}`, `{model_metadata}`, `{model}`, `{agent}`, `{tokens}`, `{paused}`, `{watching}`, `{retention}`, `{members}`, `{session}`, `{member}`, `{version}` |
| `session-view` | The `sessions` modal (resume a stored session, delete one, load more, sort, every project's), the `subagents` modal, the `unit.tree` side view (the focused tab's runs as a tree: live first, finished branches folded, status checkboxes and a preset drop-down, each run's cost from `cost-tracker`'s `totals_many` when it is loaded; `alt+s`, and on its own at a unit's second run) and the `unit.find` member finder (`alt+/`, or `/` in the tree). `client-plugins.d/session-view.json`: `auto_open_tree` (default `true`) |
| `selection-view` | The `agents`, `models` and `subagent-models` modals: choose the focused tab's agent preset, model, or its subagents' model |
| `help-view` | The `help.overlay` keymap (`alt+h`, `/keymap`) and the `help.commands` list (bare `/help`) |
| `theme-view` | The `theme` picker and `/theme [name]` |
| `tools-panel` | The `tools.panel` view (`ctrl+t`): every open tab's tool calls with status, timing and the tail of their output |
| `logo` | The start view's banner. By default the `wordmark` style: `# minimal_` drawn in braille at the largest size the tab body fits (8, 6 or 4 rows -- a side view docked beside it narrows it; `# minimal_` as plain text below that), the `#` in the theme's `error` colour. `client-plugins.d/logo.json`: `styles` lists the allowed styles -- `wordmark` and/or the generated block styles (`blocks`, `runes`, `digits`, `binary`, `hex`, `letters`, `symbols`, `shades`, `strokes`, `brackets`, `solid`, `noise`, `static`), one drawn at random per session; `text` (a text other than `minimal` skips the wordmark), `charset` (overrides the block styles' fill), `regenerate_per_session` |
| `notice-line` | The notice rows above the prompt, in the optional `notice_line` slot: a persistent failure with a clickable `[x]` (or `notice.dismiss`), and the temporary notice below it. Disabled: no notice rows |
| `cost-view` | The `{cost}` and `{token_detail}` status-bar segments (subscribe to `cost-tracker.endpoint`'s totals stream, polling only as a fallback; render cumulative $ and the token breakdown) + the `cost.panel` view (default binding `alt+u`): today / this week / this month, and spend per hour, day, week or month with proportional bars (`Tab` cycles; `p` narrows to this project's directory tree), fetched from the endpoint's `spend` method while the panel shows |
| `ask-view` | The client half of `tool-ask`: the `ask` prompt renderer (the question modal, with the origin line when another member of the unit asks) and the `ask` display renderer (the transcript row, expanded by default). Disabled, every ask is answered "unavailable" |
| `config-view` | `/config [plugin]`: the `config` modal view over core's `plugins` endpoint — the configurable plugins, then a plugin's schema form (values, defaults, live/restart, restart pending), edited in place and validated by the plugin. The form is the widget kit's (`WidgetKit::SchemaForm`) |
| `mcp-view` | The `/mcp` picker: the `mcp` modal view (`view_hint` "mcp") over the `mcp` plugin's `mcp.endpoint` — lists servers with live status, Enter toggles one |
| `memory-view` | The `/memory` modal (`view_hint` "memory") over the `memory` plugin's `memory.endpoint` — budget use, every saved entry (type, scope, pin, cost, preview), the full entry, deletion after a confirmation |
| `checklist-view` | The `{todo}` status-bar segment + the `checklist.panel` side view (both fed by one shared worker holding `checklist.endpoint`'s change stream, polling only as a fallback; the view, in the side column, toggles between a focused-tab tasklist and a per-tab summary; default binding `alt+l`) |
| `session-export` | `/export`: the focused session's transcript to a `.md`/`.txt` file through a modal; and `minimal plugin call session-export export '{"session_id": …}'` (`format`, `include_thinking`, `tools`: `full`/`brief`/`none`, `from_compaction`, `last`), the same document on stdout. See its README |
| `tasks-view` | The `{tasks}` status-bar segment + the `tasks.panel` view (`/tasks`, default binding `alt+r`) and its `tasks.find` finder (`/` in the panel) over the `tasks` plugin's `tasks.endpoint` change stream, polling only as a fallback, on the kit's list widget: the focused tab's background tasks (running first, live elapsed time) or every tab with tasks, unfolding to them; state chips (`ctrl+r`/`ctrl+d`/`ctrl+f`), the scope (`ctrl+a`) and a text filter, remembered per session |

## User plugins (`user-plugins/`)

Plugins that live outside this repo — your own, or third-party ones — are
developed against the harness build itself and deploy into the config dir.
Because the ABI tag pins plugins to the exact harness tree (source-compatible,
not binary-compatible), the plugin sources are *built by* the harness build:
`make build` compiles them with the same compiler, flags, and ABI tag, then
deploys them. There is no SDK to install and nothing to re-point after a pull.

### Registering a plugin

Each plugin is one directory under `user-plugins/server/` or
`user-plugins/client/` (both gitignored). The subtree is the plugin's **kind**;
a plugin's `CMakeLists.txt` is the same one-liner on either side:

```cmake
minimal_add_user_plugin(my-plugin plugin.cpp)
```

To park an entry without unlinking it (an unmaintained plugin whose sources
lag the harness), create an empty `user-plugins/<kind>/<name>.skip` beside it:
the entry is not configured or built until the file is removed.

Entries can be:

- a **symlink** into your own plugin repo — how a repo holding both server and
  client plugins registers (one link per plugin, in the matching subtree).
  `tools-windbg` is the worked example:

  ```sh
  scripts/new-plugin.sh --link ../minimal-for-vulnerability-research/server/tools-windbg
  ```

- a **git clone** of a third-party plugin repo (cloned directly into the tree;
  works identically),
- a **real directory** — what the scaffold creates.

New entries are picked up by the next `make build` (the glob re-runs on
configure).

### Creating one

```sh
scripts/new-plugin.sh my-plugin            # server; add --client for the client side
scripts/new-plugin.sh --link ../my-plugins/server/my-plugin
```

The scaffold writes `user-plugins/server/my-plugin/{CMakeLists.txt, plugin.cpp,
test.cpp}` (and the server side's `permission.hpp`) — a working minimal plugin
(one tool, or one status segment) with commented pointers to every other
registration hook, and a Catch2 test of it that `make test` runs (see
["Testing a plugin"](#testing-a-plugin)). In-repo sources are unversioned
(the directory is gitignored); move a plugin into its own repo and re-register
with `--link` once it earns its keep.

### Deploy and enablement

Every `make build` deploys rebuilt user plugins into `<config>/plugins/`
(server) or `<config>/client-plugins/` (client) — an atomic copy+rename, so a
rebuild cannot truncate the artifact under a running server or client. The
deploy **overwrites the previous build but never prunes**: the user dir is also
the by-hand drop location, so retiring a plugin means deleting its `.so` there
yourself.

User plugins default **disabled** (a trust boundary, not friction): run the
server once so discovery records the entry, then set `"enabled": true` in
`plugins.json` / `client-plugins.json`. A failed user plugin warns instead of
aborting startup, and the basename-collision rule is the designed way to
replace a bundled plugin with your own version of the same name (see
"Discovery, enablement, replacement" below).

The deploy destination resolves at configure time, in the same order the
server resolves the config dir: `MINIMAL_CONFIG_DIR` → `XDG_CONFIG_HOME/minimal`
→ `~/.config/minimal`. Override it (e.g. for CI) with the CMake cache variable
`MINIMAL_USER_PLUGIN_DEPLOY_DIR`.

## Discovery, enablement, replacement

Two directories are scanned at startup:

- **Bundled dir** — resolved relative to the running executable (the install
  layout above; a build-tree fallback also works). Scanned recursively.
- **User dir** — `<config>/plugins/` (server) and `<config>/client-plugins/`
  (client), scanned flat. Drop `.so`/`.dylib` files here to install.

Enablement is recorded in `<config>/plugins.json` (client:
`<config>/client-plugins.json`), written automatically at each startup:

```json
{
  "plugins": [
    { "file": "tools-fs.so", "provenance": "bundled", "enabled": true }
  ],
  "aliases": { "bash_over_ssh.bash": "ssh_bash" },
  "retire_missing_bundled": true
}
```

- Entries are keyed by **bare filename**. To toggle a plugin, set its
  `enabled` field (`true`/`false`); the file is rewritten on every startup, so
  edits persist.
- **Default state is by provenance:** bundled plugins default **enabled**,
  user plugins default **disabled**. A bundled plugin can opt out of the
  enabled default from its own build: `minimal_add_plugin(<name>
  DISABLED_BY_DEFAULT ...)` installs a `<name>.disabled-by-default` marker
  beside the module (`auto-naming` and `decision-advisor` do). Once an
  entry says `enabled`, your value wins forever.
- A hand-written entry may omit `provenance` (the file name picks the
  plugin; an error when both directories ship that name) and `enabled` (the
  default above). Both are written back once resolved.
- **A bundled plugin a release no longer ships** has its entry dropped at
  the next start while `"retire_missing_bundled"` is `true`, noted once (the
  server prints it; the client prints it to the terminal before the TUI
  starts). Only `"provenance": "bundled"` entries, only when the bundled dir
  was read whole and holds at least one plugin (a missing or empty dir
  retires nothing); user entries are never dropped. The key is always written, `true`
  unless you set it `false` (a file without it gets `true` added on the next
  rewrite). Set it `false` when several builds share one config dir (an
  installed server and a build-tree one) and their plugin sets differ: each
  would otherwise drop the other's entries, and a plugin you disabled would
  come back enabled. A value other than `true`/`false` is an invalid entry
  (fatal for `plugins.json`, a warning for `client-plugins.json`) and
  retires nothing.
- **A plugin's own settings** live in their own file, one per plugin:
  `<config>/plugins.d/<stem>.json`, where `<stem>` is the module's file name
  without its extension — the plugin's name for every bundled server plugin;
  and `<config>/client-plugins.d/<name>.json`, by the client plugin's
  declared name (its module is `minimal_<name>.so`, a `-` in the name
  written `_`: `session-view` is `minimal_session_view.so`). The object is forwarded verbatim
  (e.g. `client-plugins.d/logo.json` holds the `logo` plugin's
  `text`/`styles`/`charset` options); no file means `{}`. Only enabled
  plugins' files are read. A file that is not a JSON object fails its plugin,
  naming the file. A leftover `config` key on a `plugins.json` entry is a
  startup error naming the file it moved to.
- Every bundled plugin parses its file strictly: an unknown field or a bad
  value is a startup error naming `plugins.d/<plugin>.json: <field>`. A
  server plugin that exports none of the config symbols below
  (`minimal_plugin_config_schema`, `minimal_plugin_validate_config` -- one
  `MINIMAL_PLUGIN_CONFIG_SCHEMA` line defines both --,
  `minimal_plugin_reconfigure`, `minimal_plugin_check_config`) takes no
  settings: core refuses any key in its file other than `permissions` and
  `"//"` comments, with the same outcome. A server plugin that reads its file
  must therefore declare its schema. (A client plugin declares none; core
  does not check its file.) A third-party plugin gets the same behaviour from the SDK's `config::Reader`
  (`minimal/common/config_reader.hpp`), labelled with
  `common::PluginConfigLabel` (`minimal/common/plugin_config_label.hpp`;
  further files of its own through `minimal/common/json_config_loader.hpp`),
  which names the file and full path in every error and treats `"//"` keys as
  comments.
- **The file is strict.** Invalid JSON, any entry with a wrong type or an
  unknown field, or a second entry for the same file and provenance, is fatal
  on the server (no plugin loads, the file is not rewritten) and a warning
  on the client (that entry is skipped, the file is not rewritten).
  Degrading to defaults would silently re-enable a plugin you disabled.
- A failed **bundled** plugin is a fatal startup error (losing `tools-fs` or
  the provider is a useless harness); a failed **user** plugin only warns.
- To replace a bundled plugin with your own version of the same name: disable
  the bundled entry in `plugins.json` and drop yours in the user dir (two
  registrations with one name are fatal).

### Turning plugins on and off from the TUI

`/config` lists every plugin, server and TUI, on or off, with what each
provides; space turns one on or off. The change is written to `plugins.json`
or `client-plugins.json` and takes effect at the next server or TUI start
(the row says so until then). Two refusals keep a start possible: disabling
the plugin that provides the last backend providers.json's models use, and
disabling a TUI plugin that fills a slot the TUI requires (the chat surface,
the prompt editor, the widget kit, core's permission and confirmation
prompts). Editing the files by hand works as before.

### Configuring from a shell: `minimal plugin`

```
minimal plugin                          # every plugin: enabled, configured or not
minimal plugin tools-web                # every field: value, default or set (*), apply, doc
minimal plugin get tools-web search.api_url
minimal plugin set tools-web search.backend searxng
minimal plugin set tools-web search.api_url 'http://localhost:8888/search?format=json'
minimal plugin unset tools-web fetch.timeout_ms
minimal plugin tools-web --json         # schema, file contents, effective values
```

Keys are dotted paths into `plugins.d/<name>.json`. A value is parsed by
the field's type (integers, booleans and enums as such, strings verbatim,
lists and opaque fields as JSON) and then checked by the plugin's own parser
before the file is written, so a refused value never reaches the file:

```
$ minimal plugin set tools-web fetch.max_bytes 1
minimal: plugins.d/tools-web.json: fetch.max_bytes: must not be below fetch.default_max_bytes
```

`set` says how the change applies: **live** (every changed field is `live`:
a running server takes it without a restart) or **restart**. When a server
is running, `minimal plugin set`/`unset` then asks it to apply the change
(the `plugins` endpoint's `apply`) and reports the outcome; a restart change
stays listed as pending there until the server restarts. Unsetting the last
key removes the file. A written file is owner-only (an existing one loses
its group and other permission bits), since a secret field may hold a
literal key. The work runs in `minimal-server plugin ...`,
which opens plugins for their config symbols only — no registration, no
storage — so it is safe beside a running server. A secret field's literal
value is shown as `****`; a `secret:`/`env:` reference is shown as written.

### Calling a plugin from a shell: `minimal plugin call|subscribe`

```
minimal plugin call <plugin> <method> [<json>]       # one PluginCall; prints the answer
minimal plugin subscribe <plugin> <method> [<json>]  # one PluginSubscribe; each push as sent
```

Both reach the plugin's endpoint (or `.rpc` handler) through the running
server — spawned if none runs, like `minimal run` — so they work beside live
sessions and see their state. The arguments are JSON and default to `{}`; the
answer is the plugin's -- JSON for most, or text where a method offers it
(cost-tracker's `spend` with `"format": "text"`) -- printed as sent, with a
newline after a payload that does not end a line. `subscribe` runs until the plugin or server ends the stream or
stdout closes, and prints every payload -- a plugin's keep-alive lines too
(cost-tracker's and checklist's `{"type":"heartbeat"}`), which a script
filters. A refused call or subscription exits 1; no server, or one that
stopped answering (gone mid-call, or past the call's deadline), 69. Example: the
cost of a running `minimal run` session (cost-tracker's README, "From a shell").

`call` also reaches a **client** plugin's method (`PluginMethod`, below) when
no server plugin has the name: the client plugins `client-plugins.json`
enables load in the `minimal` process -- their methods hook alone, so nothing
else of theirs starts -- and the method runs there, on the machine whose shell
takes its output. session-export's transcript, for a redirect:

```
minimal plugin call session-export export '{"session_id": "…", "format": "text"}' > session.txt
```

## Writing a third-party plugin

See ["User plugins"](#user-plugins-user-plugins) for the build-and-deploy
workflow (`user-plugins/`, `scripts/new-plugin.sh`); this section is the API
itself.

A plugin is a module that links the shared core (`minimal::server_core` or
`minimal::client_core` — one copy in memory, ordinary symbol resolution) and
exports C symbols. Symbol *presence* is the capability declaration — there is
no manifest.

**Required (both hosts):** `minimal_plugin_abi_tag()` /
`minimal_client_plugin_abi_tag()`, `minimal_plugin_name()` (client twin), and
`minimal_plugin_version()` (client twin). Define these with the
`MINIMAL_PLUGIN_ABI_SYMBOLS(plugin_name_literal)` macro (server) /
`MINIMAL_CLIENT_PLUGIN_ABI_SYMBOLS(plugin_name_literal)` macro (client) from
`plugin_abi.h`, invoked once at file scope — not by hand. A handwritten
`return minimal::common::AbiTag();` compiles and looks right, but
`minimal_common` is a static library re-exported by the shared core, so the
call binds at `dlopen` time to the *host's* copy, not anything baked into the
plugin: the "you forgot to rebuild" guard then compares the host against
itself and always passes, even for a stale plugin. The macro instead returns
the tag the plugin's own build baked in: a generated TU (CMake target
`minimal_plugin_abi_tag`) that `minimal_add_plugin`,
`minimal_add_client_plugin` and `minimal_add_user_plugin` link into every
module, hidden so it never binds to the host's copy. A module built without
them must link that target itself, or it fails to link.

**Optional server registration hooks** (`src/server/plugins/include/minimal/plugins/plugin_abi.h`;
it only declares the registries, so a `plugin.cpp` includes the header of each
registry it fills, and `plugin_context.hpp` comes with it):

- `minimal_plugin_register_tools` — tools (with the plugin's own `config`)
- `minimal_plugin_register_provider_factories` — new `backend` kinds for
  providers.json. A provider parses a tool call's arguments with
  `llm::ParseToolArguments` (`minimal/llm/tool_arguments.hpp`): arguments that are
  not valid JSON, or nest deeper than `llm::kMaxJsonDepth`
  (`minimal/llm/json_policy.hpp`), leave the call in
  the response with an empty `input` and `malformed_input` set (plus
  `input_too_deep` for the latter, whose answer asks for flatter arguments),
  and the loop answers it with an error instead of running it -- not a
  `ParseError` that loses the whole response. The depth guard is inside it;
  don't run one of your own first. A wire that carries the arguments as a
  JSON value in the body marks such a call with `llm::MarkToolInputTooDeep`
  instead. A transport failure (`net::HttpError`) carries a kind that says
  whether resending can help: `TlsCertificateError` and `LocalFailure` recur
  on every attempt -- map them to `LlmErrorCategory::RequestError`, which the
  loop never retries; the other failure kinds to `Transport`, which it
  retries. A backend that says the model is not there (a 404, a not-found
  code) or that the account's quota is spent maps to
  `LlmErrorCategory::ModelUnavailable`: not retried, but unlike
  `RequestError` the turn falls back to another model on it (settings
  `fallback_models`), as it does once a retryable error outlasts its
  retries -- keep
  anything the request itself got wrong (a bad shape, a context overflow) a
  `RequestError`. `Cancelled` is the caller's own abort (`should_abort`, or your
  stream sink returning false): never classify it -- return a `ChatResponse`
  with `StopReason::Cancelled` and whatever content arrived, from `Complete`
  and `StreamComplete` alike, so the loop ends the turn instead of retrying
  a request the user stopped
- `minimal_plugin_register_session_observer` — fire-and-forget session events;
  `OnSessionDeleted(id)` is where state a plugin persisted under a session id
  goes (the session was deleted or purged; an ended one is resumed, so
  `OnSessionEnded` is too early). An observer that prices turns reads
  `TurnSummary::usage_by_model`: a turn a fallback model took over mid-turn
  (settings `fallback_models`) was served by more than one model, and
  `model`/`provider` name only the last
- `minimal_plugin_register_commands` — `/`-commands. A command that runs
  something slow before it answers (commands-md's source scripts) reports it
  through `CommandContext::runs()` (`minimal/commands/command_context.hpp`):
  `Started`/`Output`/`Finished` per run id, shown in the TUI as a live
  tool-style row with its output tail. Display only — never a tool call,
  never persisted; the client drops the rows with the command's result
  (a failed command's stay until the next submit). Return
  `CommandResult::Cancelled` when the user declined or interrupted it
- `minimal_plugin_register_replaceable_commands` — `/`-commands the plugin
  replaces whole while the server runs, for commands built from content
  that changes (commands-md's global files). Called once at startup with
  the plugin's own `commands::ReplaceableCommands` set
  (`minimal/commands/replaceable_commands.hpp`): keep it, fill it with
  `Replace`, and call `Replace` again when the content changed -- from your
  reloadable (below), so the work happens at a session start or `/reload`,
  never when a command is looked up. `Replace` answers what it added and
  removed. A name a code command (or an earlier plugin's set) holds is left
  out and reported as a conflict: a startup warning, not a failed start.
  `plugins.json` aliases apply to the set's commands at each `Replace`. A
  command running from the old set finishes on it
- `minimal_plugin_register_services` — cross-plugin pull services
  (`ServiceRegistry`)
- `minimal_plugin_register_mention_resolver` — `@`-mentions (exclusive)
- `minimal_plugin_register_context_contributors` — sections pre-filled into
  each session's system context (additive; asked when the session is built
  and again when its preset changes -- `/agent`, `/model`, `/reload`, a
  child's task switch -- and frozen in between; see `minimal/agent/context_contributor.hpp`). A contributor
  returns a title, a body and, for text it did not write (a file), its
  source; core frames each section as
  `<context-section title=".." source="..">…</context-section>` (an empty
  title or source is omitted), so the model always sees where one ends.
  Preset prompt appendices (`AddPromptAppendix`) return the same sections
  and get the same frame
- `minimal_plugin_register_permission_advisor` — auto-answers `Ask` decisions.
  The `PermissionRequest` it reads says why the call asks as structure:
  `ask_causes` (every gate step that resolved to ask -- the tool's rule with
  the command stages no allow pattern won, the call's path outside the
  project, a file it reads or writes beyond that path, a plugin permission
  model, the tool's own narrowing -- each with the absolute path when the
  host placed one) and the session's `project_root`. Read those, not the
  operator's `reason` text, which may name config and has no fixed shape
- `minimal_plugin_register_permission_models` — the permissions of the
  plugin's OWN tools: a declarative spec or a permission model (one per
  plugin; see [Permissions](#permissions) below). Required for a plugin that
  registers tools: a tool nothing governs asks on every call, with a startup
  warning
- `minimal_plugin_register_tool_sources` — dynamic tools a preset allows by
  member, named in the plugin's own options (`mcp: {options: {servers:
  [...]}}`; the source reads them in `MembersFor`); pair with
  `ToolRegistry::ReserveNamespace` + `ReplaceGroupTools` in `register_tools`
  (`minimal/tools/tool_source.hpp`)
- `minimal_plugin_shutdown` — stop threads/processes after every session
  ended (plugins are never unloaded). By then the host calls nothing more:
  every session-observer notification has been delivered and the observers
  released, and a permission advisor's abandoned call has been waited for
  (bounded). A `ToolSource::Activate` a session stopped waiting for can
  still be running: the shutdown waits for it. A thread the plugin started
  is its own to stop here (`minimal/common/in_flight.hpp` counts detached
  ones for a bounded wait)
- `minimal_plugin_register_model_catalogs` — lazy model discovery
- `minimal_plugin_register_metadata_catalogs` — windows, caps and effort
  ladders for models the config addresses, after config and listing
  (`minimal/llm/metadata_catalog.hpp`)
- `minimal_plugin_register_token_counters` — token counters by name
  (`minimal/llm/token_counter.hpp`); see "Token counters" below
- `minimal_plugin_register_compaction_strategies` — a strategy by name
  (`minimal/agent/compaction_strategy.hpp`): its `request_tools` ride every
  request of a session compacting with it, and a stray call to one is
  answered with its `stray_call_reply` in any session. Settings select it by
  name, live from `/config` (new sessions at once, a running one at its
  `/reload`)
- `minimal_plugin_register_hook_points` — new veto-capable hook events
- `minimal_plugin_config_schema` / `minimal_plugin_validate_config` — the
  plugin's `plugins.d` schema and a dry-run check, both from its own parser
  -- optional only for a plugin that takes no settings: without any config
  symbol, core refuses every key in the file but `permissions`:
  one `MINIMAL_PLUGIN_CONFIG_SCHEMA(label, parse)` line
  (`minimal/common/plugin_config_schema.hpp`). Called with no registration
  context (the `minimal plugin` CLI, the config view), so the parser must
  be side-effect free. Describe mode runs it against `{}`, so it must
  accept an empty object: one that throws there (a required top-level
  field) leaves the plugin not configurable. Describe mode records every field the parser reads
  through `config::Reader` (path, type, default, range, choices);
  `reader.Describe(key, {doc, apply, secret, format, empty_label})` adds the
  rest (`format = FieldFormat::kModelRef` marks a `<provider>/<model>`
  string, which `/config` offers from the server's models; `empty_label`
  says what leaving it empty means), and
  `reader.RelevantWhen(key, field, {values})` / `RelevantWhenSet(key, field)`
  say a field matters only in some modes (an http backend's fields only
  under `strategy: http`). The CLI and `/config` show an unused field as such,
  and changing one has no effect on the running plugin
- `minimal_plugin_reconfigure` — take a changed config without a restart.
  Only fields declared `ApplyPolicy::kLive` change this way; the host calls
  it only when every changed field is live. Keep the settings in a
  `common::LiveValue<T>` (`minimal/common/live_value.hpp`) and read one
  snapshot per call. Keep configured values out of tool definitions: a
  definition sits in every cached prompt prefix, so quoting a limit there
  leaves the model a stale number after a live change and invalidates the
  cache on every edit. State the limit in the result where it applied
  instead (bash's timed-out result, web_fetch's truncation footer)
- `minimal_plugin_check_config` — check a config against the world: the URL
  answers, the model is served, the key is accepted, the interpreter runs.
  The host runs it on its own thread (never inside a request) after every
  save of the plugin's config and when the user presses `c` in `/config`,
  within `ConfigCheckContext::budget`, and shows each finding on the field it
  names (`path`: a dotted field path, `list[i].field`, `map.<name>.field`,
  or `""` for the plugin) as ✓/⚠/✗ with its message. A newer save cancels a
  check in flight (`context.cancelled()`), and so does the budget running
  out: probes made one after another share it -- give each
  `context.remaining()`, never the whole `budget`. A probe that costs money
  (a model call, a paid search query) runs only when `context.on_demand`
  (the user pressed `c`); after a save, say it was skipped. It also runs for a plugin that is
  not running, with `context.services` null: probe what needs no host, say
  what was skipped. At startup it runs once more for every loaded plugin,
  with `context.startup` set: the server is not serving yet, so probe
  nothing over the network and nothing slow -- answer what the config and
  the host can at once (a model reference resolves, an executable is on
  PATH), and say nothing about a probe skipped for it. Its warnings and
  errors print in the startup report as `[plugin_config]` warnings
  (`minimal-server --check` shows them too). Findings are information --
  never a refusal (validation refuses) -- and a check has no side effects
  beyond its probes.
  `minimal/plugins/config_check.hpp` carries `CheckReport` and the probes
  most checks need: `ProbeHttp` (failures in words: cannot connect, the key
  was refused, a typo in the path, not an API), `ModelRefProblem`,
  `ResolveKey`, `ExecutableProblem`.
  The bundled checks: decision-advisor, cost-tracker,
  auto-naming, subagents, tools-web, tools-python, tools-bash

A plugin that owns a config file validates it itself and reports problems
through `PluginRegistrationContext::report_warning`; the startup sanity check
prints them under the plugin's name. Fail registration (throw) only for
something the plugin cannot run without.

<a id="per-preset-configuration"></a>
**Per-preset options** — a plugin can take settings from the active agent
preset, in the `options` of its own entry:

```markdown
---
name: rev
plugins:
  tools-python:
    options:           # tools-python's own schema
      packages: [impacket]
---
```

The pattern ("per-preset options"):

1. Nothing to declare: an entry's `options` belong to the plugin the entry
   is keyed by (its `plugins.json` name), and to no other. Core never
   interprets them and never hands them to another plugin.
2. Parse them once per preset, in a **state binder**
   (`PresetExtensionRegistry::SetStateBinder`, in
   `minimal_plugin_register_preset_extensions`; one per plugin). Core calls
   it when a preset resolves -- and when the spawnable presets are listed --
   with the preset's key and THIS plugin's options (null when the entry
   gives none), and keeps what it returns, an immutable
   `config::PresetState` (`std::shared_ptr<const void>`: make a
   `std::shared_ptr<const YourState>`; null for "nothing to keep"). Throw for
   options you refuse: the preset fails to resolve, named, and no session --
   no model -- ever meets them. Keep it pure: it runs on any thread, for
   every preset, possibly more than once.
3. Read the object you made where your code runs -- a `const void*` you
   cast back to your own type, null when you bound none: `ctx.preset_state`
   on `ToolContext` for a tool (by the plugin that registered it -- an
   aliased tool's too, and a tool group's by the plugin owning its
   namespace), from the active preset each call, so `/agent` switches take
   effect at the next tool call; `PresetToolContext::preset_state` in a
   definition builder, prompt appendix or implied-tools hook;
   `ContextRequest::preset_state` in a context contributor;
   `TurnGateRequest::preset_state` in a turn gate. A tool source reads its
   members from the raw options instead (`ToolSource::MembersFor(options)`,
   a null value when the entry gives none). Options given to a loaded plugin
   with tools but neither a binder nor a tool source fail the preset's
   resolve: nothing would read them.
4. Own your schema and merge: decide how the options combine with your own
   `plugins.d` file. Bundled example: `tools-python`'s declared package
   contract (`packages`, `requirements`) shares no key with its `plugins.d`
   knobs, so nothing is merged.
5. Another plugin reaches your state only through your contract header: a
   service that takes the preset's whole `config::PresetStates` and reads
   YOUR entry from it (`config::PresetStateOf(states, "<plugin>")`) -- never
   another plugin's. `node`'s `ContractOf(states)` (read by `subagents`) and
   memory's learned-skill visibility (`LearnedVisibility::Sees` and
   `SeesAny`, read by `skills`, which answers memory's `SkillNames::Find`
   for the same states) are the bundled ones. The states ride `AgentPreset::plugin_states`,
   `AgentPresetSummary::states` (the listing) and `ToolContext::preset_states`.

**Naming a tool in text** — an operator alias can rename any tool, so a
description never names a tool bare. It writes a reference to the name the
tool *declares*, and core renders it as the name the model calls
(`minimal/tools/tool_references.hpp`):

```cpp
"Do not poll: call {tool:wait_tasks}, or end your turn."   // any plugin's wait_tasks
"Run it with {tool:tools-bash.bash}."                      // that plugin's bash
```

- An unqualified `{tool:<name>}` means the declaring tool's own plugin's
  `<name>` first, else the one live tool declaring it. `{tool:<plugin>.<name>}`
  names one plugin's tool -- the qualification `plugins.json` `aliases` keys
  use -- for a name another plugin may also declare.
- Rendered in the tool's description and every `description` string in its
  `input_schema`, preset-scoped definitions included (a definition builder
  writes references exactly like a static spec), whenever a request is built.
- A reference to no live tool, or to a name several plugins declare (an
  alias resolved the collision), reads as the plain `<name>` and is logged
  once at startup. Word a mention of a tool from another plugin for its
  absence: "if {tool:wait_tasks} is among your tools".
- Result text is opt-in, per string: `ctx.ResolveToolReferences(text)` on the
  `ToolContext` resolves the same way (an acknowledgment, a next-step hint).
  Never pass it content the tool did not write -- a file read or a command's
  output may contain the syntax as data. With no executor behind the context
  (a test calling `execute()` directly) references read as their plain names.
- English words stay words: "read the file" is prose, "use {tool:read}" is a
  tool. MCP tool descriptions are the remote server's text and are sent as
  written.

**One tool, one operation** — how the bundled plugins build their tools,
and the guidance we offer for yours (nothing enforces it on a third-party
plugin). A tool does one thing, and its schema is fixed: every field that
thing needs is required, and an optional field is only a pure modifier with
a safe default -- a filter, a limit, `detach` -- never the switch that picks
what the call does. Two operations under one name (`op: set|update|view`,
an `output_mode`, a `kill: true`) leave the schema unable to require
either one's fields, and a model mixes them: fields "required when ..." or
"only with ..." are the sign. Split them instead -- `checklist_set`,
`checklist_update` and `checklist_view`; `grep` and `grep_files`;
`python_interrupt` and `python_restart` -- and keep the split's cost down by
saying a shared contract once and pointing at it from the sibling
(`{tool:grep}`). One word means one thing across the tools: in the bundled
ones `wait_s` is always a wait and `timeout` always a kill deadline. Close
the schema (`additionalProperties: false`): the executor then refuses a field
it does not declare before your tool sees the call, naming the field and your
tool's fields (`minimal/tools/arguments.hpp`; `CheckArguments` there also
checks required fields and types, for a tool that wants it), so a removed or
misspelled field is never silently ignored. Every bundled schema is closed
but `submit_result`'s, which is each node preset's own output schema, checked
by the node plugin's validator. A `tool_conformance` test
(`tests/tool_shape_conformance_test.cpp`) checks the bundled tools for what
it can see mechanically: no field that selects the operation (`mode`, `op`,
`output_mode`, `action`), no conditionally required field, closed schemas,
the exact set of tool names, and the reshaped tools' total size against what
they cost before the split. The rest of the rule is review's.

**What a tool tells the model** — the model reads a tool's description, its
results and its errors, and none of them carries configuration detail: no
config file path (`plugins.d/<name>.json`, `providers.json`,
`settings.json`), no setting name (`search.api_url`), no list of the loaded
plugins, backends or dialects, no secret name or `secret:`/`env:` reference.
The model cannot change any of it, and naming it invites the model to try
(or to recite the operator's setup back). Say what the model can act on
instead: retry later, call another tool, or tell the user --
web_search's `web search is not available in this setup -- use web_fetch on
a known URL, or tell the user`. The operator gets the detail where they
look: the server log (`ctx.logger`; for a config problem that fails every
call the same way, once rather than per call) and the plugin's
`minimal_plugin_check_config`, which names the field. `/`-command output
and config-check messages are the operator's and may name anything. Core
keeps the same split: a permission denial tells the model the rule
(``a rule denies `write` ``) while the prompt, the log and `/permissions`
say where it is written (`PermissionAnswer::model_why` beside `why`), and
`core.child_sessions` reports a refused start as a kind and a detail and
logs the reason, so the `subagents` plugin's `spawn_subagent` tells the
parent what failed, never the preset file, `providers.json` or a guard's
reason.

**Client registration hooks** (`src/client/plugins/include/minimal/client/sdk/client_plugin_abi.h`),
every one optional for a plugin to define. Additive: views, start views,
client-side /-commands (run in the TUI, no server round trip; the client's
own commands win a name collision), shell methods (`PluginMethod`,
`plugin_method.hpp`: what `minimal plugin call <plugin> <method>` runs when
no server plugin has the name; it throws the shared `PluginRefusal` for a
request it cannot serve), per-tool renderers, display renderers, prompt
renderers (the modal for a server plugin's `prompt_user` kind; the
`permission`, `permission_batch` and `confirmation` kinds must be rendered or
the TUI refuses to start; `PromptView::origin` says which member of the tab's
unit asks, and a renderer marks another member's question as such; a
renderer may declare its own rebindable keys, `PromptRenderer::Actions()`), message renderers, status-bar segments, syntax grammars, and
observers (`ObserverRegistry`: tab opened/closed, focus, turn start/end and
session metadata, on the UI thread). Exclusive, one holder each: the chat
surface, the widget kit and the prompt editor -- **required**, the TUI
refuses to start without them -- and the markdown engine, the tab bar and
the notice line, optional (none: plain text, no bar, no notice rows).
A status-bar segment reading `TabStatus::tokens_used` gets what the model
received in the last request (input + cache read + cache creation, no
output), `tokens_estimated` set while it is a figure the server counted
rather than the backend reported (`0` with `tokens_estimated` when nothing
counted it: show no size); a renderer
showing a compaction's figures words them through `CompactionTokenFigures`
(`sdk/chat_model.hpp`), as the chat row and session-export do.
`TabStatus` also carries the focused session's retention (`retention_class`,
`retention_seconds`: -1 kept forever, 0 purged when it ends;
`retention_unknown`), which session-status renders as `{retention}`, and the
tab's unit: `member_path` (the shown session's place, the root first) and
`unit_counts` (`total`, `running`, `waiting`, `failed`), which it renders as
`{member}` and `{members}`. `TabStatus::watching` (and `TabActivity::watching`)
is set while the shown session's stream only watches -- an observer, on a
session another client drives -- until the first input promotes it;
session-status renders it as `{watching}`, the tab bar as `◌`.

**Where a view goes** (`ViewSpec::placement`, `sdk/views.hpp`): `Panel`
under the tab body, above the prompt editor, sharing the rows with the
other open panels; `Side`, the side column at the frame's left, from under
the tab bar down to the status bar, with the tab body, the panels and the
editor to its right; `Modal`, the modal layer. The side column holds one side
view at a time -- showing one hides the other -- and is `ui.json`'s
`side_panel.width` columns wide, border included (32 by default); a side view
is not told its width and lays its rows out to what it gets, so draw what
fits 30 columns. On a terminal under 100 columns (or one where the column
would leave the chat fewer than 40) the side view is drawn over the left of
the chat instead, and only while it has the keyboard: the focus cycle, or its
key (to which it counts as hidden), brings it up, and the keyboard going back
to the prompt puts it away (it stays open, and docks again once the terminal
is wide enough). Panels
and side views share everything else: the focus rules (a focused one holds
the keyboard; a printable key or Escape it declines hands it back to the
prompt -- the input model below), what the view's key does (hidden: show and
focus it; visible with the keyboard elsewhere: focus it; focused: close it,
the keyboard back to the prompt -- so a view a plugin shows on its own with
`SetPanelVisible` is reached by its key, not closed by it),
`HostUi::ShowView`/`SetPanelVisible`/`FocusPanel`/`CloseView`, the chrome
(a title strip in a border) and `HostUi::PanelRows()` (for a side view, the
column's height less its chrome). A plugin that fits text to a width itself
rather than through the layout -- the prompt editor's wrap, the logo's art --
reads `HostUi::MainColumns()`: the width beside a docked side view, the
terminal's otherwise. `HostUi::LastKeyAt()` is when the TUI last took a key,
wherever it went (the prompt editor's included): what a modal that must not
take the rest of a sentence as its answer reads when it appears
(`consent-prompts`' typing guard). `checklist-view`'s `checklist.panel` and
`session-view`'s `unit.tree` are the in-tree side views; a side view's list
sets `ListViewSpec::compact_header` so its filter controls fit the column.

**A view's own keys** (`ViewSpec::actions`, `sdk/views.hpp`): the
`DeclaredAction`s a view answers while it has the keyboard (a focused panel
or side view, the open modal) -- id, default key, description. Core registers each default
where `keybindings.json` binds nothing and lists them in the keymap help; the
view matches its events against them through `ActionKeys`
(`ClientPluginRegistrationContext::keys`: `Matches(action, event)`,
`KeyFor(action)` for hints), usable from render and events. Name one after
the view (`tasks.panel.scope`). They are scoped, so a default may sit on a
key a global action also uses (the view sees the key first); an id that is
core's, a slot's or a view's toggle is ignored with a startup warning, and two of
one view's actions on one key are warned about. An id is one binding for
every view declaring it: the list widget's `list.*` ids are shared by every
list view, and a plugin's own id by its views (a panel and its finder), as
long as each gives the same default; another plugin's id, or a shared one
with another default, is ignored with a startup warning. A prompt's own keys
(`PromptRenderer::Actions`) follow the same rules. A plain punctuation key (`/`) parses
for them: it is the typed character, which only a view that takes no text
should claim.

**The list widget** (`sdk/list_model.hpp`, drawn by the kit's
`WidgetKit::ListView` and `ListFinder`): a filterable, paged list or tree.
The view supplies:

- **a data source** (`ListDataSource::Fetch`): one page of `ListRow`s for a
  `ListPageRequest` -- the filter state, the parent (`""` for the top level,
  a row's id for its children) and the cursor (`""` for the first page, then
  the last page's `next_cursor`; an empty `next_cursor` ends the node, a
  short page does not). A row with `has_children` is a tree node whose
  children are fetched the first time it unfolds. A source over the server
  pages there (`ClientApi::ListSessions`'s cursor); one over a list held in
  memory pages it with `PageLocally`. `Generation()` moves when the data
  changed with no filter change (a push): the model fetches what it shows
  again and keeps the cursor on its row. A row's own data rides
  `ListRow::item` (`ListItem<T>(row)` reads it back). A node is shown closed
  until unfolded unless its row says `open_by_default` (a live branch): then
  it is open until the user folds it, and folds again on its own once a
  refetch stops saying so. The user's own folds and unfolds win either way,
  remembered with the rest (`ListMemory::unfolded` / `folded`);
- **the filters it declares** (`ListFilter`): free text (typed only in the
  finder), toggle chips (`ListToggle`, each with its own action) and
  drop-downs (`ListChoice`s, one action stepping them). The model hands
  their state (`ListFilterState`) to every fetch. A drop-down whose choices
  arrive later (a server's list) takes them with `ListModel::SetChoices`; a
  remembered choice that is gone falls back to the first. A toggle's
  `short_label` is what a compact header (`ListViewSpec::compact_header`, a
  side column) shows: `✓run` on, `·run` off -- the tick, not the color;
- **a row renderer** (`ListViewSpec::render_row`), called only for the rows
  in view; the kit draws the cursor, the indent and the fold glyph;
- **its keys**: `ListActions()` (the shared `list.*` ids: arrows, page keys,
  home/end, ←/→ to fold, enter, `/` for the finder, tab to the filter
  controls, space to flip one) plus the filters' own, in its
  `ViewSpec::actions`, and `ListViewSpec::keys`.

`ListModel` owns the state: the loaded pages per node, the flattened tree,
the cursor (kept by row id), the virtualization window (`Viewport(height)`:
only what is in view is drawn; a "more" line in view, or the cursor stepping
onto it, fetches the node's next page) and the remembered state -- the
filters, the unfolded rows and the cursor -- per scope (`SetScope(key)`, a
session id; the most recent `kListMemoryScopes` are kept). Fetches run
through `Options::post` (the view's `TaskWorker` for a blocking source,
inline for one in memory) and land on the UI thread at the next `Pump()`; a
page fetched for a filter state since left is dropped. All of it is UI-thread
state; the kit pumps it before every render and event.

The input model: the prompt editor is the one text input on screen. The
embedded list (`ListView`, in a panel or a side view) is navigation only -- it declines
Escape and any printable key it has no use for, and core then hands the
keyboard back to the prompt (a printable key goes on to it, so nothing typed
is lost; the Escape is spent). Text
filtering happens in the finder (`ListFinder`), a modal view of the
plugin's own that takes text while it is open; share one model between the
two and they show one state. A panel or side view sizes itself with `HostUi::PanelRows()`
(the rows its content gets this frame, read while it renders; pass the
`HostUi` as `ListViewSpec::ui`). The tasks view (`plugins/client/tasks-view`)
is the worked example over a list in memory; session-view's member tree
(`plugins/client/session-view/unit_tree.hpp`) is the server-paged one, with
lazy children per node and a finder of its own model.

**The server's model catalog, for plugins** (`sdk/host.hpp`).
`HostUi::ModelCatalog()` reads what the server last said about it outside
any session: the model-metadata fetches running now (`fetches`, their task
names; session-status's `{model_metadata}` segment shows them) and the
catalog `generation`, which moves when a landed fetch changed the model
list. A view showing that list re-fetches when the generation moves; the
kit's model selector does so itself given `ModelSelectorSpec::catalog_generation`
(selection-view's `/model` picker wires it), keeping its filter and
selection.

**A tab's unit, for plugins** (`sdk/host.hpp`). `TabActivity` (from
`HostUi::Activity()`) carries the unit: `unit_kind`, `unit_id` (its root
session, or its group) and `unit_members` -- every session of the unit the
TUI knows of now, in tree order (`UnitMember`: id, launcher, level, title,
`state` -- `unknown`, `idle`, `running`, `waiting`, `done`, `gone` --
`failed`, `run`, `attached`, `raised` -- a plugin raised attention on
it). That is the live set, fed by the unit's streams
and its status watch and bounded like the member index; the history is
`ListSessions`' to page (`SessionQuery::root_session_id`: one unit across
projects, at any depth). The verbs on a member of the focused unit are
`HostActions::SelectMember`, `PopOut` (into a tab of its own), `StopMember`
(interrupt its turn) and `TerminateMember` (end it: `EndSession{TERMINATE}`,
which ends the runs it owns -- ask the user first); a member the TUI holds
no stream to is attached for them. `Observer::OnUnitMembers(tab, sessions)`
says when a tab's unit grew or shrank (its root and the runs it owns, or a
group's members) -- session-view opens its tree on it.

**Wire types in the SDK headers.** The SDK headers forward-declare the
`minimal::v1` wire types they name (`minimal/v1/fwd.hpp`) instead of including
the generated `minimal/v1/session_service.pb.h`. A client plugin that reads a
field, builds, copies or destroys a value -- calling a `ClientApi` method that
returns one (or a container of them), or overriding one -- includes
`minimal/v1/session_service.pb.h` itself; both headers are in
`scripts/client_sdk_headers.txt`.

**Session management on `ClientApi`** (`sdk/host.hpp`): `SessionQuery` takes
`roots_only` (the picker's top level: launched runs and group members fold
away), `group_id` (a group's members), `children_of` (a session's subagents
and launched runs, from any project), `root_session_id` (a unit: its top and
every session under it, from any project), and the `live_states`, `outcomes` and
`agent_presets` filters; every filter is the server's, applied before the page
is cut. Page by the response's `next_cursor` (fed back as
`before_updated_at`/`before_id`): its absence, not a short page, marks the
end. Each `SessionSummary` carries `live_state` (`NOT_LIVE`, `IDLE`,
`RUNNING`, `WAITING`, `ENDED`) and, while waiting, `pending_prompt_kind`.
`ListChildren` is gone: a children list is a paged `children_of` query.
`RetentionClasses`, `SetSessionRetention`, `ListGroups`, `SetGroupRetention`
and `DeleteGroup` have defaults answering "unavailable", so a host or test
fake that predates them still builds (the first three are defined in
`minimal::client_core`, which every client plugin and test links). Server side, `SessionControl` gains
`Retention()`/`SetRetention()` (the `/retention` command), and
`SessionListQuery::roots_only` keeps a stored scan to sessions people started
(`search_sessions`).

**The agent and model switch is core's** (`minimal/commands/session_selection.hpp`):
`commands::SelectAgentPreset` and `commands::SelectModel` re-resolve and apply
the session's sticky preset or model through `SessionControl`, keeping the
session's own model choice across an agent switch. It is what the wire's
`SetAgentPreset` / `SetModel` client events run (the TUI applies a picker's
choice through them, so it works with commands-core disabled), and
commands-core's `/agent`, `/model` and `/think` call it too; a command
plugin that switches calls it rather than repeating the sequence.

**A confirmation names its safe option.** `commands::ConfirmationRequest::safe_option`
(the wire's `ConfirmationRequest.safe_option`, the `confirmation` prompt
payload's `"safe_option"`) is the option that backs out without doing
anything -- one of `options`, or empty when every option acts. A renderer
focuses it first and answers Escape with it, and never infers it from an
option's wording. The first of `options` is the affirmative one: a headless
`--dangerously-bypass` run answers with it. Core stamps the question with the asking command's
request id (`command_request_id`, on the wire too): a headless run answers
only its own command's question, never one another client's command put.

**Generic RPC channel:** the generic `PluginCall`/`PluginSubscribe` RPCs dispatch by plugin name through the `ServiceRegistry`, under two suffixed conventions that cannot collide:

- **`<name>.rpc`** — a `PluginRpcHandler` (`plugin_rpc.hpp`): unary request/response. `checklist`, `cost-tracker` and `tasks` ship `.rpc` handlers for cross-plugin callers.
- **`<name>.endpoint`** — a `PluginEndpoint` (`plugin_endpoint.hpp`): unary `Call` plus a `Subscribe` half that pushes to the subscriber until it disconnects or the plugin ends the stream (`PluginSubscriptionSink::End`). `Push` never waits on the client: it queues, and a subscriber that falls 8 MiB behind loses its stream (`RESOURCE_EXHAUSTED`), the next `Push` answering false. A request that cannot be served throws `PluginRefusal(reason)`: the caller gets `FAILED_PRECONDITION` with the reason alone, and nothing is logged; any other throw is a plugin fault (`INTERNAL`, logged). `PluginSubscribe` dispatches to `.endpoint` providers only. `checklist`, `cost-tracker`, `mcp`, `memory`, `tasks` and `sdk-tools` ship one; the client views over them subscribe.

`PluginCall` tries `.endpoint` first, then falls back to `.rpc`.

A client view decoding such an answer reads its members with `FieldOr`
(`sdk/json_fields.hpp`): an absent or mistyped member answers the fallback
instead of throwing `type_error` out of the worker that parsed it, as
`json::value()` does.

**Plugin storage:** per-plugin namespaced KV store (SQLite, under the data
dir) plus a per-plugin scratch directory `<data>/plugins/<plugin_name>/`.

Full API details and design notes: `docs/EXTENSIBILITY.md`.

### Testing a plugin

A plugin's tests build against the **test SDK**: header-only fakes and
helpers under `tests/sdk/include/minimal/testing/`, listed in
`scripts/test_sdk_headers.txt`, all in namespace `minimal::testing`. They
include no test framework, so a plugin can test with any; the scaffold's
tests use Catch2, as the harness's own do.

| Header | Contents | For |
|---|---|---|
| `minimal/testing/server/fake_provider.hpp` | `FakeLlmProvider` (its own queue of responses and errors; every request recorded), `ScriptedProvider` (one script several providers consume in turn), `UserText`, `TextResponse`, `ToolUseResponse` | dialects, compaction strategies, commands or tools that call a model |
| `minimal/testing/server/permission_fakes.hpp` | `AlwaysAllowPermissionChecker`, `AlwaysDenyPermissionChecker`, `UnreachablePermissionChecker`, `GrantingPermissionChecker`; the policies a permission spec produces, written directly: `Rules`, `AddPatterns`, `UniformPolicy`, `AllowAllPolicy`, `DenyAllPolicy` | permission models and advisors |
| `minimal/testing/server/fake_tool.hpp` | `FakeTool`: a configurable tool that records its calls | round guards, hooks, anything that wraps tools |
| `minimal/testing/temp_dir.hpp`, `minimal/testing/env_guard.hpp` | `TempDir` (a unique directory, removed on scope exit), `ScopedEnv`, `ProxyEnv` | plugins that read files or the environment |
| `minimal/testing/client/ftxui_harness.hpp` | `RenderFrame`, `SendEvent`, `RenderElement`, `ScreenLineOf`: a component driven and rendered without a terminal | client views |

The `server/` headers include only server SDK headers, the `client/` ones
only client SDK headers, and the others no project header: the standard
library and POSIX (ctest `plugin_conformance` holds them to it).

**Registering a test.** One more line beside the plugin's, the same in a
linked plugin repo:

```cmake
minimal_add_user_plugin(my-plugin plugin.cpp)
minimal_add_user_plugin_test(my-plugin test.cpp)
```

`minimal_add_user_plugin_test` builds `my-plugin-tests` from the test sources
and the plugin's own objects, its entry TU included, so a test calls the real
`minimal_plugin_register_*` hooks as the host would. It links Catch2's own
main (`Catch2::Catch2WithMain`) and the test SDK target for the plugin's kind:
`minimal::plugin_test_support` (with the server core) or
`minimal::client_plugin_test_support` (with the client core). Sources,
include directories, definitions and libraries the plugin's CMakeLists adds
to `my-plugin` reach the test as well; put sources in the
`minimal_add_user_plugin` call or add them to `my-plugin`, not to its
objects. Warnings are on, without `-Werror`, as for the plugin. The test is
never deployed. A build without the test suite (`MINIMAL_BUILD_TESTS=OFF`,
the server-only preset) skips it.

**Running the tests.** `make build` skips the test binary, as it does the
harness's own:

- `make test` builds and runs them with the harness's own tests.
- `ctest --preset default -L user-plugin` runs only user-plugin tests, and
  `-LE user-plugin` skips them.
- `cmake --build --preset default --target my-plugin-tests` rebuilds one.
  Its tests run as `my-plugin: <test case>`.

**Stability.** The test SDK is SDK surface and follows the SDK's rule: v0,
unstable, source-compatible, rebuilt with the harness. A fake changes in the
same change as the interface it fakes; the harness's own tests compile every
fake, so a fake never drifts from its interface unnoticed. Renames and
removals are named in the release notes, with no compatibility shims before
2.0. Like the SDK, it is not installed: plugins and their tests build in this
tree.

### Extending another plugin

Some plugins are **hosts**: they do one generic job and let other plugins
supply the parts that differ per platform. A host publishes those parts as
**contract headers**: abstract, header-only C++ interfaces under its own
`include/minimal/ext/<host>/`. An **extension** implements one, Provides the
object through the `ServiceRegistry`, and the host looks it up by name when
it needs it.

**The host** writes the interface under
`plugins/server/<host>/include/minimal/ext/<host>/<kind>.hpp`.
`minimal_add_plugin` sees the directory and puts `include/` on the host's own
include path, so the host reaches its contract by the path its extensions
do. Extensions build in this tree, beside the host: neither the contracts
nor the SDK they include are installed. A contract must be:

- **Abstract and header-only.** Pure-virtual methods and plain data, with no
  `.cpp`. The host's `.so` is loaded `RTLD_LOCAL`, so a symbol defined there
  never resolves in another plugin. A virtual call needs no symbol.
- **Closed over the SDK.** A contract may include only SDK headers
  (`scripts/sdk_headers.txt`), the same host's other contracts, and the
  standard or third-party libraries the SDK already uses. A host-private
  header would reach every extension.

**The extension** names the host in its CMake:

```cmake
minimal_add_plugin(openai-vllm plugin.cpp dialect.cpp USES provider-openai)
```

Sources come before `USES`, because every argument after `USES` is read as
a host name. A host that ships no contracts is a configure error.

The extension then includes
`"minimal/ext/provider-openai/dialect.hpp"`, implements the interface, and
Provides the object from `minimal_plugin_register_services`. The name is
`<host>.<kind>.<name>`, for example `provider-openai.dialect.vllm` or
`tools-web.search.ateve`:

```cpp
void minimal_plugin_register_services(minimal::plugins::ServiceRegistry& services,
                                      const minimal::plugins::PluginRegistrationContext&) {
    static VllmDialect dialect;  // lives as long as the process: plugins are never unloaded
    services.Provide("provider-openai.dialect.vllm", &dialect);
}
```

**The host resolves lazily.** It keeps `context.services` from registration
and calls `Find("<host>.<kind>.<name>")` when it first needs the strategy,
not while plugins are still loading. Plugins load in file order, so an
extension may load after its host. When the lookup is null, the extension is
disabled or missing. The host's error then lists what is available with
`NamesWithPrefix("<host>.<kind>.")`.

`plugin_conformance` (`scripts/check_module_deps.py --plugins`) enforces
these rules:

- An include of `minimal/ext/<host>/…` is allowed only in the host itself,
  or in a plugin whose `minimal_add_plugin` says `USES <host>`.
- The included contract must exist in the host.
- Contract headers include only SDK headers and the same host's contracts.
- The `ext/` tree holds only headers, filed under the host's own name.

### Importing a key file: `SecretImporter`

`/secret import <file>` turns a credential file a service hands out into a
stored secret. Core owns the contract, `minimal/config/secret_importer.hpp`
(in the SDK); a plugin that knows a format implements it:

- `Type()`: the format's name, what `--type` takes (`"brave"`): lowercase,
  no spaces. `/secret` reads it back from the service name, so Provide under
  exactly this name.
- The file arrives parsed: a JSON file as its JSON, a dotenv file
  (`KEY=VALUE` lines) as a flat object of strings, `{"KEY": "VALUE", ...}`.
- `Detect(json)`: whether the parsed file is this format. Make it strict:
  when two formats claim one file, the user has to pick with `--type`.
  Must not throw.
- `Import(json)`: the secret's `name`, `value` and `hosts`, plus
  `next_steps` lines shown after storing (the commands that finish the
  setup). It is also called without `Detect` under `--type`, so it validates
  on its own and throws `SecretImportError` for a file it cannot import. The
  message is shown as is, so it must never quote the key; any other
  exception is reported as the importer failing, without its text.

Provide it under `SecretImporterServiceName(Type())`, which is
`core.secret_import.<type>`:

```cpp
void minimal_plugin_register_services(minimal::plugins::ServiceRegistry& services,
                                      const minimal::plugins::PluginRegistrationContext&) {
    static const auto importer = MakeMyImporter();  // lives as long as the process
    services.Provide(minimal::config::SecretImporterServiceName(importer->Type()),
                     importer.get());
}
```

`/secret` stores what `Import` returns under `/secret set`'s rules, and
stores nothing when one fails: the name non-empty, with no `:` or
whitespace; the value non-empty; each host a `host` or `host:port`, with no
`/`, `@`, `?`, `#`, whitespace or control character; and no `next_steps`
line quoting the value. An existing secret of that name is replaced. Two plugins claiming one type is a
fatal service-name collision at startup. `search-brave` is the reference
(`brave_importer.cpp`) for a JSON export, `search-searxng`
(`searxng_importer.cpp`) for a dotenv file.

### Reloadable caches: `minimal_plugin_register_reloadables`

A plugin that keeps prompt content between uses -- an instruction file read
at load, a parsed template, an index -- registers a refresh for it, so its
users get the file as it is on disk without a restart:

```cpp
#include "minimal/agent/reload_registry.hpp"

void minimal_plugin_register_reloadables(minimal::agent::ReloadRegistry& registry,
                                         const minimal::plugins::PluginRegistrationContext&) {
    registry.Register("my-prompt", [](const minimal::agent::ReloadScope& scope) {
        minimal::agent::ReloadReport report;
        // Re-read what changed since the last call (scope.project_root is the
        // session's, for project-scoped content). Unchanged: report nothing.
        if (/* the file changed and parses */) report.changed.push_back("instruction re-read");
        if (/* it does not parse */) report.problems.push_back("instruction: <why>");
        return report;
    });
}
```

- **When it runs**: core runs every refresh at each session build (create,
  resume, fork, spawn -- after the preset resolves, before the session's
  prompt is assembled) and when a person types `/reload` in a session. The
  registry is process-wide: a refresh updates the cache for every session.
  So keep what a cache feeds out of a live session's request (its system
  prompt and tools change only at its own `/reload`); text read at its use
  -- a compaction instruction, a command body -- may follow the refresh.
- **Cheap and thread-safe**: refreshes run on whatever thread builds the
  session, sometimes beside each other. Check a stamp (mtime and size) and
  parse only on change; hand readers a `LiveValue<T>`
  (`minimal/common/live_value.hpp`) snapshot or a value under your own lock.
- **The report** is what `/reload` shows: `changed` for what this call
  re-read (empty when nothing moved), `problems` for what does not load now,
  and why, every time it is asked -- a broken edit keeps the last good value
  in use. The lines reach the person (and the server log), never the
  model; name things the way the person knows them. A throw is reported as
  that cache's problem; the other refreshes still run.
- **Not needed** for content read per use (a file opened at every call is
  already fresh) or for content another plugin re-reads.

The bundled consumers are `compaction-structured` (its prompt files),
`commands-md` (rescans its global command files) and `skills` (what does
not load).

### Token counters: `minimal_plugin_register_token_counters`

A plugin that can tell how many tokens a request is -- a backend's count
endpoint, a tokenizer, a guess -- registers a counter by name. The operator
picks one per providers.json entry or model (`token_counter`) and a default
(settings.json `tokens.counter`); core asks the model's counter, then the
default, and otherwise knows a context only from what the backend reports.
Every counter is the same to core:

```cpp
#include "minimal/llm/token_counter.hpp"

class MyCounter final : public minimal::llm::TokenCounter {
public:
    minimal::llm::CountBasis Basis() const override {
        return minimal::llm::CountBasis::Additive;
    }
    std::optional<std::int64_t> Count(const minimal::llm::TokenCountInput& input) const override {
        // input.system, input.tools and input.messages: any of them may be
        // empty -- an Additive counter is asked for one message at a time.
        // input.backend and input.connection: the model the count is for.
        return /* the count */;
    }
};

void minimal_plugin_register_token_counters(minimal::llm::TokenCounterRegistry& registry,
                                            const minimal::plugins::PluginRegistrationContext&) {
    registry.Register("my-counter", std::make_shared<MyCounter>());
}
```

- **The basis**: `Additive` says the parts of a request sum to its count, so
  core counts each message once, caches it, and counts the fixed part
  (system prompt and tools) apart. `WholeRequest` says only the whole
  request counts (a chat template adds tokens between the parts); core asks
  it for whole requests only, once per working set and fixed part, and takes
  per-message figures from the next additive counter in the chain.
- **Can't, failed, slow**: return `nullopt` for a request the counter cannot
  count (another backend, a model it does not know): core asks the next one,
  and that is not a failure. A throw is one, and so is a count that ends
  past `input.deadline` (2 s), whatever it returns: poll
  `input.should_abort()` in a long wait and return at once when it says so
  (it also says the session cancelled, which is no failure). After three
  failures in a row core leaves the counter alone for a minute; its first
  failure is logged once per session.
- **Thread-safe**: every session's worker calls `Count`, sometimes at once.
- **`CheckModel(backend, connection)`** (optional): a reason the counter
  cannot count for a providers.json entry, printed as a startup warning
  (`minimal-server --check`) for each entry and model that names it. Never a
  refusal: at run time the counter returns `nullopt` and the next one counts.
- **Calibrated by core**: after a response reports usage, core sizes the
  next request as that report plus the counter's count of what was added
  since, so a counter's error touches only the new part. A whole-request
  counter is then asked only near a decision (the trigger, the window), or
  when nothing anchors the figure (a resume; after a fold, an elision or a
  rewind; another model; until a backend that reports nothing does) or no
  additive counter can count what was added since.
- **What the figure feeds**: the compaction trigger, the compaction's cut,
  the output cap clamped to the window, the room a tool round's results get,
  round gates' input estimate, `/reload`'s figure, the status bar after a
  fold and for a round the backend reports no usage for. A counted figure is
  never billed.

The bundled counters are `tokens-estimate`'s `estimate` (additive, the
default), `provider-anthropic`'s `anthropic` (whole-request: the Messages
API's `count_tokens`) and `provider-openai`'s `openai` (whole-request: the
entry's dialect counts, `Dialect::CountTokens`; openai-llamacpp through
llama-server's `/apply-template` and `/tokenize`).

### JSON Schema and templates: `json_schema.hpp`, `template.hpp`

Two SDK modules for a plugin that takes structured input from a model or a
user and turns it into text. Both build on `nlohmann::json`; their libraries
(json-schema-validator, inja) stay behind the headers, and a plugin gets them
through `minimal::server_core`.

- **`minimal/common/json_schema.hpp`** -- JSON Schema draft-7.
  `CompiledSchema(schema)` compiles once, checking the schema against the
  draft-7 meta-schema first (a typo like `type: strng` is refused, not
  compiled into a schema that accepts anything) and refusing a `$ref` to
  anything outside it; it throws `std::invalid_argument`. `Validate(value)`
  returns every `Violation` (`path`, a JSON pointer, and `message`), and
  `FormatViolations` makes them lines, capped. `SchemaCache` keys compiled
  schemas by their canonical text, bounded. `IsStrictCompatible(schema)` says
  whether providers' strict tool mode takes the schema as a tool's
  parameters (every object closed and fully required, only the keywords
  strict mode knows); any other schema still works, enforced by validating
  what comes back.
- **`minimal/common/template.hpp`** -- Jinja-style templates (inja 3.5's
  syntax: `{{ x.y }}`, `{% if %}`, `{% for %}`, `{%- -%}` whitespace control,
  and inja's built-in functions). `Template::Compile(source)` compiles once
  and throws `TemplateError` with the position (`"line:col: message"`);
  `Render(data, max_bytes)` renders against a JSON value and is thread-safe.
  A variable the data does not define is an error, not an empty string
  (`exists()` and `default()` read an optional one), and an empty string is
  true in a condition (test `!= ""`). A template reads no file (`include`
  and `extends` are refused at compile), no environment and calls no
  function beyond inja's own; a value is inserted as text, never evaluated
  again; output stops at `max_bytes` (`kMaxTemplateOutputBytes` by
  default). A line starting `##` is text: there are no line statements.

The bundled consumers are `node` (its contracts and `input_template`),
`compaction-structured` (the `record_summary` schema and its summary
template) and `commands-md` (its command bodies and `run:` entries).

### Background work: `core.pending_tasks`

The server exits once no client, session or pending task needs it (a
model-metadata fetch aside, below), a short grace after the last one
(`server.idle_grace_ms`). Work a plugin runs on a
thread of its own -- a download at startup, a refresh, a pass over its
store -- tells core it is running, so the server neither exits under it nor
waits on a guess of how long it takes. Core Provides the service before any
plugin loads, as `minimal::lifetime::kPendingTaskServiceName` (interface in
the SDK, `minimal/lifetime/pending_task_service.hpp`):

```cpp
auto* tasks = static_cast<minimal::lifetime::PendingTaskService*>(
    context.services->Find(minimal::lifetime::kPendingTaskServiceName));
// Begun where the work is decided on -- a registration hook runs before the
// server listens, so no exit can slip in ahead of the worker.
worker_ = std::thread([task = tasks->Begin("my-plugin: refresh")] {
    while (more_to_do() && !task->cancel_requested()) do_a_step();
});  // the task ends with the thread, which destroys the handle it owns
```

- **The handle is the task.** `Begin(name)` registers it; destroying the
  handle ends it. Hold it while the work runs and no longer: a thread that
  idles between passes begins one task per pass, never one for its whole
  life, or the server never exits. Name it `<plugin>: <what>`.
- **A wait someone asked for is work too.** The `scheduler` plugin holds one
  task for as long as any schedule is pending (`scheduler: pending
  schedules`): the server was asked to fire a prompt at a time, and waits for
  it as a starting server waits for its first client. It drops the handle
  when the last schedule goes -- after its prompt is delivered, when the
  session it woke already holds the server itself, so there is no moment in
  between with nothing holding it; or when it is cancelled, given up or
  dropped with its session.
- **A fetch of model metadata says so.** Background work that fetches what
  the model catalog is built from -- a model listing, a metadata catalog's
  download, a price list -- begins with
  `Begin(name, PendingTaskKind::kModelMetadata)`. So does a lookup that
  fetches in place, inside the resolve that asked, as `metadata-huggingface`'s
  do: its thread may be one the exit joins before the plugins shut down (a
  background refresh filling its listing), and the task's cancel is what
  abandons the request there instead of waiting out its timeout.
  The TUI shows `fetching model metadata` while one runs, and its end is
  what makes core ask the metadata catalogs again and pass what changed on
  to the `/model` picker and the live sessions (ARCHITECTURE.md, "Model
  metadata is fluid"). Such a task does **not** hold the server: it is a
  cache for whoever looks next, so once no client, session or other task
  needs the server the idle exit goes ahead and cancels it, and the next
  start fetches again. Any other work is `kOther`, the default.
- **Shutdown is cooperative.** When the server stops (a signal, or its idle
  exit), every task's cancel signal rises: check `cancel_requested()` between
  steps, or sleep in `WaitForCancel(d)`, which returns as soon as it rises.
  Nothing is interrupted, and the plugin still joins its own thread at its
  teardown. A task begun after shutdown started is born cancelled.
- **Thread-safe**, and a handle may outlive the service object.
- `cost-tracker`'s startup rates refresh is the reference
  (`rates_refresh.cpp`); `metadata-modelsdev`'s catalog refresh, begun from
  a lookup rather than at registration, is another (`modelsdev_catalog.cpp`).

### Permissions

A plugin owns the permissions of the tools it registers: what they may do
by default -- which alone must make every bundled preset work -- and what a
preset can set over that (a `plugins.d` file may also redefine the
defaults, rarely). Core owns only the machinery (resolving the rules, the
folds that only narrow, run modes, grants, the prompt). Declare the defaults in **one file,
`permission.hpp`** beside your `plugin.cpp`, and nowhere else — so what
your tools may do is never a hunt; `scripts/new-plugin.sh` scaffolds it.
The bundled plugins are held to this by `scripts/check_permission_specs.py`:
the file exists, a `PermissionMode::` value appears in no other file of the
plugin (comparisons and a model's own implementation excepted), and the
README has a `## Permissions` section naming every tool.

Most plugins declare a **spec** (`minimal/tools/permission_spec.hpp`, whose
header comment is the authoritative description of the slice shape and its
precedence):

```cpp
// permission.hpp
#include "minimal/tools/permission_spec.hpp"

// Reading is free; writing asks. Both take path patterns and an
// out_of_workdir rule.
inline minimal::tools::PermissionSpec MakePermissionSpec() {
    using minimal::tools::PatternSubjectKind;
    using minimal::tools::PermissionMode;
    return {.tools = {{"my_read", PermissionMode::AlwaysAllow, PatternSubjectKind::kPath, true},
                      {"my_write", PermissionMode::Ask, PatternSubjectKind::kPath, true,
                       {"**/.env", "**/.env.*"}}},
            .out_of_workdir = PermissionMode::Ask};
}

// plugin.cpp
void minimal_plugin_register_permission_models(
    minimal::tools::PermissionModelRegistry& registry,
    const minimal::plugins::PluginRegistrationContext& /*context*/) {
    registry.RegisterSpec(MakePermissionSpec());
}
```

Per tool: its permission key (the original, unaliased name), its default
mode, what pattern rules match (`kNone`, `kPath` — the canonical absolute
path from `Tool::ExtractPath`, `kCommand` — `Tool::PatternSubject` and its
stages), whether it is path-confined (`out_of_workdir` applies; the tool
must implement `path_confinement_supported()`/`ExtractPath()`), and default
deny globs (replaced, not merged, wherever `deny` is set), and
optionally a `brief_note` (`tools::BriefNote`: an `allow_only` and a
`denied` paragraph). Wherever the rule is listed, the `permissions-brief`
plugin says its note after all of the brief's lines, once however many
listed rules carry the same text -- the allow-only text in an allow-only
session, the denied text where the rule denies something. Use it
for what the rule lines cannot say about how your plugin reads its subject
(tools-bash: how a command is cut into stages); write it to the model, so
no config file, key or path. Core only carries it onto the resolved
`ToolRule`. Core then
parses the changed defaults (`plugins.d/<name>.json` `"permissions"`, lifted
out before your own config parser sees the file, and shown on your `/config`
form) and the preset's slice (`plugins: {<name>: {permissions: {...}}}`)
against the spec: an unknown key, patterns on a tool that takes none, or
`out_of_workdir` on a pathless tool is a load error naming the key.
A tool whose call also writes or reads files beyond its subject (bash's
redirects and the operands of the programs it knows only read) names a
sibling path rule for each direction (`Tool::write_rule`, `read_rule`) and
reports the paths per call (`WritesFiles`, `ReadsFiles`); core judges each
like the path tools' subject. Report the paths the call names, not every
file it may reach: a directory a recursive read descends is one path. A
walk under it cannot see a hard link to a secret under another name, a
symlink the program follows, or a file created after the check, and it
costs every call a tree walk; a tool that must judge each file it opens
(tools-search's grep) does so while it reads. A read the tool cannot place
(`unresolved`: `cat "$F"`) is refused where the rule's outside fold denies
and otherwise judged by the rule's own mode; an unresolved write counts as
one outside the project.

A path tool that only reads sets `reads_only` on its spec entry. Then a
**read root** lifts the `out_of_workdir` default for it: a directory outside
projects that holds a plugin's own content, which the model is pointed at
and reads by path. A plugin registers its roots from
`minimal_plugin_register_tools` with `ToolRegistry::AddReadRoots` -- a
source asked with the session's project root, so it names a project's
directories only for a project it trusts -- and they go when the plugin is
disabled. Writes are never lifted, and the rule's patterns still apply, so
a `deny` pattern wins. Roots are canonicalized and must be absolute.
Keep them to your own content: a root as broad as the home directory opens
everything under it to every preset's reads, read-only presets included.

A plugin whose rules have another shape — per host, per server, per item —
registers a **`PermissionModel`** instead (`registry.Register(model)`,
`minimal/tools/permission_model.hpp`): it claims its own tools
(`Claims`), builds a session's rules from its defaults (as `plugins.d`
changed them) and the preset's slice (`BuildLayer`; with `preset_trusted ==
false` -- a project-local preset -- it may only narrow what the defaults
give),
answers each call (`Resolve` → `{mode, why, model_why}`: `why` is for the
user and may say where the rule is written, `model_why` is what a
denial shows the model and names no config -- `tools::model_rule_text`
words it as core does; left empty, core writes ``a rule denies this
call`` (or allows, or asks), naming no rule), and describes itself for
`/permissions` (`Describe`), for the model's permissions brief
(`DescribeForModel` → `ModelRules`: the mode the gate answers for each name
the model calls -- tool globs, hosts, skill names -- never a config key,
preset or plugin name; core hands the entries to the brief, which words
the line and keeps it in a denied brief when an entry's mode is deny) and for `/config` (`DescribeSlice`). Keep its
defaults in `permission.hpp` too (tools-web's `kDefaultHostMode`, mcp's
`kDefaultServerMode`, skills' `DefaultSkillAccess`). Either way, a plugin
may rule only on its own tools — claiming another plugin's is fatal at
startup — and everything core folds around the answer (project-local
narrowing, run modes, hooks, grants, the advisor, the
human) cannot be bypassed. Document every key and default under
`## Permissions` in the plugin's README.

## The sidecar core (`minimal/sidecar/`)

`src/server/sidecar/` is the shared machinery behind every non-blocking
tool — the parts tools-bash and tools-python used to each carry a private
copy of, now one implementation in the shared core. New tools should build
on it instead of forking process code again:

| Header | What it gives you |
|---|---|
| `minimal/sidecar/process.hpp` | `fork`+`execve` launcher with pipe plans (which pipe end lands on which child fd, incl. `>2` passthrough fds), rlimits, `setsid` + `killpg`, the process-global pgid set with the atexit sweep |
| `minimal/sidecar/drain.hpp` | `DrainAndReap`: sliced poll of the launched pipes into per-pipe sinks (`kCapped` head+tail with an optional live emit tap, `kBounded` all-or-nothing accumulate, `kDiscard`), deadline + cancellation, bounded post-kill reap; `DrainOptions::handoff` stops draining without killing and returns the live process for a later drain |
| `minimal/sidecar/capped_buffer.hpp` | The head+tail capped output buffer |
| `minimal/sidecar/task_registry.hpp` | The generic background-task registry: id minting, per-session records/limits, `STARTED`-before-watch ordering, result injection at a turn boundary staged before the lifecycle event that ends the task, terminal-state-stored-last quiescence, watcher containment; `WaitForWatchers` (and the destructor) waits, bounded, for its watchers to end |

The non-blocking contract a tool gets by combining the task registry with the
deferred-completion handles on `ToolContext` (`emit_output`,
`schedule_injection`, `emit_task_event`, `session_lifetime`): the tool call
acknowledges immediately, output streams to the operator live, the result
reaches the model as an injected message at the next turn boundary, session
death terminates the work, and cancelling the turn that started it does not.
A producer that reports its own tasks stages the result BEFORE it emits the
task's terminal event (`TaskRegistry::Finish` keeps that order): core counts
a task live until its end, so the other order lets a session read idle with
the result not yet queued. The watchers are detached, but a registry does not
go before them: one still stopping its task when the process exits would log
through statics the exit has destroyed. A plugin that holds its registry for
the process waits for them in `minimal_plugin_shutdown`
(`WaitForWatchers(kWatcherWindDownCeiling)`), after every session has ended;
a watcher stuck past that bound is left to the exit.
`tools-bash` (background tasks) is the worked example.

A tool whose call can run long may also let the operator move a running call
to the background (ctrl+alt+b): override `Tool::backgroundable()` to return true
and poll `ToolContext::BackgroundRequested()` while waiting -- true means a
`BackgroundToolCalls` landed after this call started. Stop waiting, hand the
work to a background task (the same registry and handles as above), and return
an acknowledgment. Never kill on it: if the work cannot move, keep waiting.
`tools-bash` (`DrainOptions::handoff` + `BackgroundTaskRegistry::Adopt`) and
`tools-python` (a demoted sync wait) are the examples. A resource that lives
outside this process is torn down the same way: the watcher thread that owns
it polls `session_lifetime`, and `SessionObserver::OnSessionEnded` releases the
per-session bookkeeping.

A tool whose successful call may finish the turn (`ToolResult::turn_result` or
`turn_failure`) overrides `Tool::ends_turn()` to return true. When a
`tool_choice: required` or `final` preset's bounded turn (`steps`) reaches
its last round and an offered tool declares it, that round's notice names
those tools and only calls to them run: a call to any other tool is answered
unrun, so the model spends the round on the result rather than on one more
search. That round is a cache-safe nudge: its request is a normal round's.
When it still does not end the turn (refused calls, a rejected submission,
or no call), the hard yank follows: one more request offers only those
tools, with a call demanded, and refuses the same way. A tool that sets either field without declaring it
is refused there. The `node` plugin's `submit_result` and `report_failure`
are the examples.

**Session identity in child processes.** `Launch` sets `MINIMAL_SERVER`,
`MINIMAL_SESSION_ID` and `MINIMAL_GROUP_ID` on every child from the calling
thread's session context (core sets it around a session's work) and removes
any inherited copy; a plugin neither passes nor exports them. A `minimal run`
started from such a child links its session to the launching one and joins
its group.

### tools-windbg (user plugin)

The `windbg`/`windbg_interrupt` tools are a **client of a dbgd server**
(dbg-cli): the debugger engine — DbgEng via pybag, with dbg-cli's worker
isolation and dbgsrv/KDNET remoting — lives in the dbgd process on the
debugger host; the plugin only speaks its HTTP/JSON protocol
(`/v1/sessions`, exec with the ack-within-grace → job pattern, job
long-poll, the lease-free interrupt, `DELETE` on session end). Fast commands
answer inside the grace window; slow ones become background tasks (above)
whose watcher streams the job transcript and injects the verdict.

It used to be bundled; it now lives in its own user plugin repo, registered
through the `user-plugins/` tree (see "User plugins" above) — the reference
example of the user plugin workflow, tests included. Enable its
`plugins.json` entry once discovery records it (provenance `user`, so it
starts disabled), and configure it in `plugins.d/tools-windbg.json`:

```json
{
  "base_url": "http://debugger-host:8477",
  "bearer_token": "<token from dbgd configure>",
  "default_target": { "kind": "exec", "server": "tcp:server=10.0.0.9,port=5555" }
}
```

`default_target` is a dbgd `TargetSpec` passed through verbatim (`exec`, `pid`,
`dump`, or `kernel`); a call can also supply its own `target` object, which
wins for that first connect. Closing a session on harness-session end uses
the `on_session_end` disposition (`detach`, the default, or `kill`).

## Aliases

Aliases live in the `"aliases"` map of `plugins.json` (client: the same map in
`client-plugins.json`) and **rename what the model and the user see**:

```json
{ "aliases": { "bash_over_ssh.bash": "ssh_bash" } }
```

- Only **names** are aliasable — keys a plugin chooses and a user or the
  model addresses: tools and commands (server), view ids and status segments
  (client). The renamed entry answers to its alias everywhere it is
  addressed: the model calls the tool by it, the user types the command,
  `keybindings.json` binds the view, `ui.json`'s `status_segments` moves the
  segment, a command's view hint opens it. A plugin's own code keeps using
  its original id.
- **Slots are never aliased** — keys that are a contract with something
  outside the plugin: service names, hook points, renderer payload kinds, the
  tool a result renderer draws, grammar languages, client commands. Renaming
  one would only detach it from what it serves, so an alias naming a slot is
  a startup warning and a slot collision is resolved by disabling a plugin.
- Keys are fully-qualified **`plugin.original_name`**; values are the surface
  name. A plugin providing a tool and a command under one name renames both.
- Aliasing is the designed way to **resolve name collisions** — duplicate
  registrations are fatal, but applying an alias before registration makes
  both coexist (the canonical example: two plugins both providing `bash`).
- **Permission keys are never aliased.** A preset's `enabled_tools`,
  every permission slice, and Ask-disclosures always use the *original* name,
  no matter what surface name the model sees.
- **Descriptions follow the alias.** A description names tools by
  `{tool:<name>}` references to their declared names (see "Naming a tool in
  text" above), which render as surface names: after
  `"tasks.wait_tasks": "wait"`, bash's description says `wait`. Where an
  alias resolved a collision, a reference from the renamed tool's own plugin
  means its own tool, a qualified one names its plugin's, and a bare one from
  a third plugin reads as the plain name (logged at startup). A preset-scoped
  definition (the skill listing, `submit_result`'s schema, the spawn preset
  list) follows its tool to the alias.
- Dangling alias keys (matching nothing) produce startup warnings.
- **No aliases exist for models** (always `<provider>/<model>`) or agent
  presets (always the `agents/<name>.md` file stem).
