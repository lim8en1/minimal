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
| `reference.md` | **Every structural field, annotated**: `tools:` and `plugins:` entries with their permission slices (tools-fs patterns and `out_of_workdir`, tools-bash command patterns, skills, mcp, tools-web), `tool_sources` (MCP servers), `steps`, `tool_choice`, `retention`, `context_contributors`, `compaction_strategy`, `tool_config` (the subagents allow-list and the memory scopes among it), `parameters:`. Start here |
| `web-research.md` | Tool selection for non-coding work: `plugins: - tools-web: {default: allow}` (any host, no prompt); no write tools listed, so none exist |
| `data-analyst.md` | `tool_config.python` (`packages:` ensured into the shared per-project venv), python tools alongside read-only fs tools |
| `writer.md` | **Fail-closed zero tools**: no `tools:` and no `plugins:` means no tools; `parameters: {temperature: ...}` is a provider request parameter |
| `ctf.md` | The full arsenal (`bash`/`write`/`edit`/python), each a `tools:` entry carrying `allow` (`write`/`edit` and bash's redirects keep the dotenv deny; what a program or python writes by itself is not judged), per-plugin `tool_config` |
| `reviewer.md` | `mode: subagent` (spawnable, hidden from the picker), `steps:` round ceiling, read-only by listing only read tools |
| `orchestrator.md` | `spawn_subagent` (the `subagents` plugin's tool) with a `tool_config.subagents.allowed` named allow-list (a present list is the exact set; `[]` would withhold `spawn_subagent` entirely) |
| `node-extract.md` | **A pipeline node** (node plugin): `tool_config.node` `input_schema`/`output_schema` contracts, `tool_choice: final`, no `tools:` (the output schema brings `submit_result` and `report_failure`). Run: `echo '{"text":"Total 12.50 EUR"}' \| minimal run --agent node-extract - --output-format result` |

Notes:

- `tools:` and `plugins:` are **fail-closed**: with neither, the preset has
  NO tools. An entry is a name, or `{name: slice}` -- a slice sets the
  permission rules for the tools that entry exposes (a `tools:` entry's is
  allow/ask/deny; a `plugins:` entry's is the plugin's own shape, such as
  tools-web's hosts or skills' names); it never exposes another.
  `tools: ["*"]` (all registered tools) must be written explicitly, and is
  discouraged (a startup warning says so): name the tools an agent needs. Each
  plugin's slice keys and defaults are in its README's "Permissions" section.
- An unknown frontmatter key is a load error (the preset is skipped with a
  warning naming the field: at startup for a global preset, when it is
  resolved for a project-local one). Provider request parameters go under
  `parameters:`. MCP servers are
  `tool_sources: {mcp: [...]}` and skills are `plugins: - skills: [...]`
  (see `reference.md`). The recognized keys are in `docs/CONFIGURATION.md`
  under "agents/ and prompts/".
- A preset's `model: <provider>/<model>` applies only when it runs as a
  subagent; a primary session runs the user's pick, else `default_model`.
  None of these set one — see `../commands/agent-override.md` for the per-turn
  variant.
- `orchestrator.md` names `reviewer` — preset keys must exist when used, so
  copy that pair together (and `explore`/`general` come from the seeded
  bundled presets).
