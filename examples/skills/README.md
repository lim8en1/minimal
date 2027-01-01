# Example skills (`skills/<name>/SKILL.md`)

A skill is a directory containing one `SKILL.md`: YAML frontmatter with a
required `description:` (folded to one line in the listing; an optional
`name:` must match the directory; `learned: true` marks a skill the `memory`
plugin wrote), and a markdown body the `skill` tool returns verbatim on
invocation. The directory name is the skill's identity.

Skills are **templates to copy** — this directory is not a discovery path.
Each example dir (`repo-etiquette/`, `eda-checklist/`, `ctf-triage/`) is the
unit to copy — the whole directory, not just the file:

```sh
mkdir -p ~/.config/minimal/skills
cp -R eda-checklist ~/.config/minimal/skills/     # global

# or project-local (loaded only once the project is trusted) — one library
# for every harness that reads it:
mkdir -p .minimal/skills
cp -R eda-checklist .minimal/skills/              # also read: .claude/skills/, .agents/skills/
```

Project-local skills shadow global ones of the same name; the nearest
directory wins. Discovery reads only frontmatter; the body is lazy-loaded on
invocation, so a large skill library is cheap to have.

Skills come from the `skills` plugin and only surface where a preset opts in —
`plugins: {skills: {permissions: ["*"]}}` in its frontmatter (or per-name entries; the
`"permissions"` member of `plugins.d/skills.json` sets the operator's rules).
Learned skills (written by the `memory` plugin) are allowed by default; every
other skill is denied until a slice names it. Access modes, per skill name:

| Mode | Behavior |
|---|---|
| `allow` | listed; the tool loads it outright |
| `ask` | listed; each load prompts (grant key `skill:<name>`) |
| `deny` | hidden; the tool refuses |
| `preload` | body ships in the system prompt at session start; not tool-callable |

Example: `plugins: {skills: {permissions: {repo-etiquette: preload, "*": allow}}}` — the
conventions ride in every prompt, the rest load on demand. A subagent's
skills are its own preset's, never its parent's.

| Directory | Demonstrates |
|---|---|
| `repo-etiquette/` | A project-conventions skill — the `preload` case: short, always-on, per-project |
| `eda-checklist/` | A checklist skill — on-demand procedure, pairs with `agents/data-analyst.md` |
| `ctf-triage/` | A methodology skill — pairs with `agents/ctf.md` |

Reference: `plugins/server/skills/README.md`.
