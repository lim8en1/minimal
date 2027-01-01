# Bundled plugins

Everything under `plugins/server/` is loaded by the server's plugin loader
using exactly the seams a third-party plugin uses — bundled plugins are not
structurally privileged, just pre-installed. Each plugin directory has its own
README with what it adds and how to configure it.

Entries are configured in `plugins.json` (see
`src/server/plugins/plugin_discovery.cpp` for the exact shape):

```json
{
  "plugins": [
    { "file": "tools-fs.so", "provenance": "bundled", "enabled": true }
  ]
}
```

Each plugin's own settings live in their own file beside it,
`plugins.d/<name>.json` (e.g. `plugins.d/tools-fs.json`), passed to the plugin
verbatim — each plugin owns its schema, documented in its README, and every
one treats a missing file or partial config as normal (defaults apply). A
plugin that takes no settings declares no schema, and core refuses any key in
its file but `"permissions"`. The one member core reads is `"permissions"`: the
operator's permission rules for that plugin's tools, lifted out before the
plugin sees the file. Every plugin that registers tools declares their
defaults in its `permission.hpp` and lists the keys in its README's
"Permissions" section (docs/CONFIGURATION.md "Permissions"). `auto-naming` and
`decision-advisor` ship disabled; everything else is load-bearing for the
default harness.

## Tools

| Plugin | Adds | README |
| --- | --- | --- |
| tools-fs | `read`, `write`, `edit` | [README](server/tools-fs/README.md) |
| tools-search | `grep`, `grep_files` (RE2), `glob` | [README](server/tools-search/README.md) |
| tools-bash | `bash` (sync + background), `/restart-shell`, shell-state service, before-command hook point | [README](server/tools-bash/README.md) |
| tools-python | `python_exec`, `python_input`, `python_tasks`, `python_output`, `python_interrupt`, `python_restart`, `/python` (persistent per-session interpreter) | [README](server/tools-python/README.md) |
| tools-web | `web_fetch`, `web_search`, ruled per host | [README](server/tools-web/README.md) |
| mcp | `mcps.json` servers' tools (`mcp__<server>__<tool>`, ruled per server), `channels.json` signal channels, `/mcp` | [README](server/mcp/README.md) |
| tool-ask | `ask_user` (structured multiple-choice questions to the human, answered through the `ask-view` client plugin's modal) | [README](server/tool-ask/README.md) |
| ask-view | Client half of tool-ask: the `ask` question modal (prompt renderer) and the `ask` transcript row (display renderer) | [README](client/ask-view/README.md) |

## Providers

Registered under the kind string a providers.json entry's `backend` field
names. Configured in providers.json, not plugins.json
(`bundled/providers.example.json`).

| Plugin | Backend kind | README |
| --- | --- | --- |
| provider-openai | `openai` (any OpenAI-compatible endpoint, incl. llama.cpp / vLLM; model discovery) | [README](server/provider-openai/README.md) |
| provider-anthropic | `anthropic` (Messages API, prompt caching) | [README](server/provider-anthropic/README.md) |
| metadata-modelsdev | — (a fallback catalog for every kind) a metadata catalog: context windows, output caps and effort ladders from models.dev for models the config already addresses | [README](server/metadata-modelsdev/README.md) |
| metadata-huggingface | — (a fallback catalog, after metadata-modelsdev) a metadata catalog: a self-hosted model's effort ladder and thinking toggle from its upstream Hugging Face repository's chat template, for models whose listing names their weights | [README](server/metadata-huggingface/README.md) |

## Commands

| Plugin | Adds | README |
| --- | --- | --- |
| commands-core | `/help`, `/compact`, `/clear`, `/agent`, `/model`, `/sessions`, `/secret` | [README](server/commands-core/README.md) |
| commands-md | One `/command` per markdown file (global + project commands dirs) | [README](server/commands-md/README.md) |

## Observability & services

| Plugin | Adds | README |
| --- | --- | --- |
| checklist | `checklist_set`/`_update`/`_view` tools + `checklist.endpoint` (per-session task list; get/list + `changes` push stream) | [README](server/checklist/README.md) |
| checklist-view | `{todo}` status segment + `checklist.panel` view (focused tasklist / per-tab summary, `ctrl+k`) | [README](client/checklist-view/README.md) |
| tasks | `wait_tasks`, `wait_task`, `/tasks` + `tasks.endpoint` (every session's background tasks, any producer; list + `changes` push stream) | [README](server/tasks/README.md) |
| tasks-view | `{tasks}` status segment + `tasks.panel` view (focused tab's tasks / per-tab summary, `alt+r`) | [README](client/tasks-view/README.md) |
| config-view | `/config [plugin]`: every plugin's `plugins.d` settings as an editable form (live/restart, pending changes), over core's `plugins` endpoint | [README](client/config-view/README.md) |
| cost-tracker | `/cost`, startup auto-refresh + `minimal plugin call cost-tracker refresh_rates` (pricing snapshots), `cost-tracker.rpc` (token usage and cost) | [README](server/cost-tracker/README.md) |
| auto-naming | LLM-generated session titles after turn 1, and run-group display titles. **Ships disabled** — enable in plugins.json | [README](server/auto-naming/README.md) |
| sdk-tools | tools served by a connected SDK client: toolsets as tool source `sdk` (a preset's `sdk-tools: {options: {toolsets: [...]}}`) | [README](server/sdk-tools/README.md) |
| signals-message | `message_session` and `search_sessions` tools (cross-session talk) | [README](server/signals-message/README.md) |
| scheduler | `schedule_prompt_after`, `schedule_prompt_at`, `schedule_recurring_prompt`, `list_schedules`, `cancel_schedule` tools; `/schedules`, `/unschedule` (a prompt back to the session later) | [README](server/scheduler/README.md) |
| skills | `skill` tool + per-skill permission model (a preset's `skills: {permissions: ...}` entry), per-preset listing and preloads | [README](server/skills/README.md) |
| project-context | AGENTS.md / CLAUDE.md as the first context section of every session | [README](server/project-context/README.md) |
| compaction-structured | the `structured` compaction strategy (`record_summary` tool call → typed summary sections) | [README](server/compaction-structured/README.md) |
| node | pipeline nodes: a preset's `node: {options: ...}` JSON contracts -- an input gate on the prompt, and `submit_result` whose valid call is the turn's structured result | [README](server/node/README.md) |
| decision-advisor | Decision-model permission advisor: TypeSafe Jev, or Clef on a local llama-server (auto-allow/auto-deny with abstain-to-human). **Ships disabled** — enable in plugins.json + settings.json `permissions.advisor` | [README](server/decision-advisor/README.md) |
