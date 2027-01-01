# Example agent presets (`agents/*.md`)

Agent presets: markdown with YAML frontmatter, addressed by file stem
(`--agent web-research`, `/agent web-research`, or a spawn request's
`agent_preset`). These files are **templates to copy** — this directory is
not a discovery path, so nothing here is loaded as-is.

To use one, copy it into a discovery directory; a running server lists
and resolves a new preset there without a restart:

```sh
mkdir -p ~/.config/minimal/agents
cp web-research.md ~/.config/minimal/agents/   # global, listed in the picker

# or project-local (loaded in a trusted project, by default) — resolved
# BEFORE the config dir, nearest wins:
mkdir -p .minimal/agents && cp web-research.md .minimal/agents/
```

A project-local copy is not the same preset: it may only narrow the
operator's rules, never loosen them, so what an example allows there asks
instead (`web-research`'s `default: allow` hosts, `ctf`'s `bash`/`write`/
`edit`/python allows), and a skill its `"*"` opens stays closed. Copy into the config dir for the permissions the table
below describes.

Project presets shadow global ones of the same stem (the shadowing is
logged). The bundled presets (`build`, `helper`, `plan`, `explore`,
`general`, `review`, `review-lead`, `review-node`, `research`) are seeded
into the config dir at install time and never overwritten; these examples
live beside them once copied, under names of their own.

| File | Demonstrates |
|---|---|
| `reference.md` | **Every structural field, annotated**: `plugins:` entries with their `enabled_tools`, permission slices (tools-fs patterns and `out_of_workdir`, tools-bash command patterns, skills, mcp, tools-web, the subagents list of presets it may start) and `options` (MCP servers, the memory scopes, python packages), `steps`, `tool_choice`, `retention`, `context_contributors`, `compaction_strategy`, `parameters:`. Start here |
| `web-research.md` | Tool selection for non-coding work: `tools-web: {permissions: {default: allow}}` (any host, no prompt); `tools-fs` offers only `read`, so no write tool exists |
| `data-analyst.md` | `tools-python` `options` (`packages:` ensured into the shared per-project venv), python tools alongside read-only fs tools |
| `writer.md` | **Fail-closed zero tools**: no `plugins:` means no tools; `parameters: {temperature: ...}` is a provider request parameter |
| `ctf.md` | The full arsenal (`bash`/`write`/`edit`/python), each set to `allow` in its plugin's `permissions` (`write`/`edit` and bash's redirects keep the dotenv deny; what a program or python writes by itself is not judged), `tools-python` `options` |
| `reviewer.md` | `mode: subagent` (spawnable, hidden from the picker), `steps:` round ceiling, read-only by listing only read tools |
| `orchestrator.md` | `spawn_subagent` (the `subagents` plugin's tool) with the presets it may start listed in its `permissions` (the listed ones start without asking, every other is denied; `[]` would withhold `spawn_subagent` entirely) |
| `node-extract.md` | **A pipeline node** (node plugin): `node` `options` with `input_schema`/`output_schema` contracts, `tool_choice: final`, no other entry (the output schema brings `submit_result` and `report_failure`). Run: `echo '{"text":"Total 12.50 EUR"}' \| minimal run --agent node-extract - --output-format result` |

Notes:

- `plugins:` is **fail-closed**: without it the preset has NO tools, and a
  plugin with no entry gives none. An entry is keyed by plugin and takes
  `enabled_tools` (absent: all the plugin's tools; `[]`: none),
  `permissions` (the plugin's own shape, such as tools-web's hosts or
  skills' names, a rule for one tool under its name) and `options` (the
  plugin's per-preset settings); an empty entry (`tool-ask: {}`) is every
  tool with its defaults. There is no "every plugin" spelling: name the
  plugins an agent needs. Each plugin's slice keys and defaults are in its
  README's "Permissions" section.
- An unknown frontmatter key is a load error (the preset is skipped with a
  warning naming the field: at startup for a global preset, when it is
  resolved for a project-local one). Provider request parameters go under
  `parameters:`. MCP servers are
  `mcp: {options: {servers: [...]}}` and skills are `skills: {permissions:
  [...]}` (see `reference.md`). The 1.2 keys `tools:`, `tool_config:`,
  `tool_sources:` and a `plugins:` list fail to load:
  `minimal-server --migrate-config` converts a config dir's presets. The recognized keys are in `docs/CONFIGURATION.md`
  under "agents/ and prompts/".
- A preset's `model: <provider>/<model>` applies only when it runs as a
  subagent; a primary session runs the user's pick, else `default_model`.
  None of these set one — see `../commands/agent-override.md` for the per-turn
  variant.
- `orchestrator.md` names `reviewer` — preset keys must exist when used, so
  copy that pair together (and `explore`/`general` come from the seeded
  bundled presets).
