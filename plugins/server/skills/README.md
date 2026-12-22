# skills

`SKILL.md` instruction bundles the model loads on demand, or that ride in a
preset's system prompt.

## What it adds

- **`skill` tool** — `{name}` → the skill's `SKILL.md` body, prefixed with a
  `skill directory: <dir>` header telling the model to open sibling files by
  absolute path (a global skill's directory is outside the project, so the
  `out_of_workdir` policy decides that access). Besides the listed skills, a
  skill saved during the session (the memory plugin's `memory_save`) loads
  by name.
- **Permission model `skills`** — the gate on that tool, per skill name
  (see Permissions below). Core's pipeline still applies around it: the
  subagent ceiling, run modes, and the `skill:<name>` grant ("always" covers
  later loads of that skill only).
- **Preset extensions** — the tool's description lists the skills the preset
  may load (sorted; the tool is withheld when it may load none), and
  `preload` bodies join the preset's system prompt. A subagent is clamped to
  its parent's skills (`allow < ask < deny`, most restrictive wins). A
  preload is never tool-loadable, and a child's loads pass its parent's gate
  too, so a `preload` on either side stays `preload` against `allow` and
  becomes `deny` against `ask`.
- **Trust prompt** — a project's `.minimal/skills/`, `.claude/skills/` and
  `.agents/skills/` are counted in what `/trust-directory` would enable: the
  loadable skills trust would add, by the same scan sessions use (a shadowed
  duplicate counts once; a broken candidate or a dot-entry does not count).

## Where skills come from

`<config dir>/skills/<name>/SKILL.md`, plus — for a trusted project root —
the project's own `.minimal/skills/`, `.claude/skills/` and `.agents/skills/` along
the ProjectDirs walk (nearest wins; a project skill shadows a global one).

## Permissions

Which skills a session may load, per skill name. The slice is this plugin's
own shape, not the standard one:

| Key | Default |
|---|---|
| `"<skill name>"` | none -- `allow` (listed; the tool loads it), `ask` (listed; loading prompts), `deny` (hidden; refused) or `preload` (the body ships in the system prompt; not tool-callable) |
| `"@learned"` | `allow` -- every learned skill (frontmatter `learned: true`, written by the memory plugin) |
| `"*"` | none -- every other skill |

A skill's mode is its own entry, else `@learned` when it is a learned skill,
else `*`, else **deny**. Learned skills are the agent's own notes, so it may
load them by default; every other skill is denied until a slice names it. A
list (`["a", "b"]`) is shorthand for each entry = `allow`.

```yaml
# agents/<name>.md
plugins:
  - skills: ["*"]                   # every loaded skill, on demand
  # or per name:
  # - skills: {"*": allow, house-style: preload, deploy: ask, secret: deny}
```

The operator's slice is the `"permissions"` member of `plugins.d/skills.json`
(same shape); a layer's entry for a name replaces the lower layer's entry for
it, and other names keep theirs. Unlike tool rules, a project-local preset's
skills stand as written: a skill is prompt content, not an action.
Because the tool's rule is per skill, it is set on the plugin entry only
(`tools: - skill: ...` is an error). Default:
[permission.hpp](permission.hpp); the slice: [skill_access.hpp](skill_access.hpp);
layering: [docs/CONFIGURATION.md](../../../docs/CONFIGURATION.md#permissions).

## Rescans

Every scan records the mtimes of the `skills/` directories and `SKILL.md`
files it read; a lookup re-stats them and rescans on a change. A skill saved
mid-session is loadable at once, though the tool's listing (frozen in the
session's cached prefix) shows it only from the next session.

## Disabled

No `skill` tool, no listing, no preloads; a preset's `plugins: - skills`
entry draws a startup warning (it names no loaded plugin).
