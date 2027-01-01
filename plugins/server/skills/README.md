# skills

`SKILL.md` instruction bundles the model loads on demand, or that ride in a
preset's system prompt.

## What it adds

- **`skill` tool** — `{name}` → the skill's `SKILL.md` body, prefixed with a
  `skill directory: <dir>` header. The header tells the model that, if it has
  a tool that reads files, it opens sibling files by absolute path. A skill
  saved during the session (the memory plugin's `memory_save`) is not listed
  until the next session, but loads by name. The `name` parameter says so
  only when the preset's `@learned` (or `*`) access lets such a skill load,
  and the preset sees learned skills at all (memory leaves it some scope).
- **Read roots** — the directories skills load from (`<config dir>/skills`,
  and a trusted project's overlay directories) are registered with core as
  read roots: a rule that only reads (`read`, `grep`, `grep_files`, `glob`,
  bash's `bash_read`) is not held to `out_of_workdir`'s default there, so
  opening a global skill's files does not ask, in any preset. Its patterns
  -- an `ask` or `deny` written for it -- still apply, and writes are
  untouched. Disabled, the roots go too.
- **Permission model `skills`** — the gate on that tool, per skill name
  (see Permissions below). Core's pipeline still applies around it: run
  modes, and the `skill:<name>` grant ("always" covers later loads of that
  skill only).
- **Preset extensions** — the tool's description lists the skills the preset
  may load (sorted). With none listed the tool is still offered when a skill
  saved during the session would load (`@learned` or `*` allows or asks: a
  session that starts with no skill may save one), and withheld otherwise,
  or when memory leaves the preset no scope at all;
  `preload` bodies join the preset's system prompt. A subagent's skills are
  its own preset's, never its parent's.
- **Trust prompt** — a project's `.minimal/skills/`, `.claude/skills/` and
  `.agents/skills/` are counted in what `/trust-directory` would enable. The
  count runs before trust, so it only stats the files and never reads one.
  It walks the directories in the same order as a session's scan, and a name
  counts once, when its nearest entry is a directory holding a `SKILL.md`
  within the size cap. Dot entries don't count, and neither does a farther
  skill hidden by a nearer entry that is no skill. A `SKILL.md` whose
  frontmatter would fail to load still counts.

## Where skills come from

`<config dir>/skills/<name>/SKILL.md`, plus — for a trusted project root —
the project's own `.minimal/skills/`, `.claude/skills/` and `.agents/skills/` along
the ProjectDirs walk (nearest wins; a project skill shadows a global one).
The names `*` and `@...` are the permission selectors', so a skill
directory named that way does not load.

## Permissions

Which skills a session may load, per skill name. The slice is this plugin's
own shape, not the standard one:

| Key | Default |
|---|---|
| `"<skill name>"` | none -- `allow` (listed; the tool loads it), `ask` (listed; loading prompts), `deny` (hidden; refused) or `preload` (the body ships in the system prompt; not tool-callable) |
| `"@learned"` | `allow` -- every learned skill (frontmatter `learned: true`, written by the memory plugin; honoured only in the global `skills/` and the worktree root's `.minimal/skills/`, where memory writes, so a skill a repository ships in `.claude/skills/` or `.agents/skills/` claiming it is not learned) |
| `"*"` | none -- every other skill |

A skill's mode is its own entry, else `@learned` when it is a learned skill,
else `*`, else **deny**. Learned skills are the agent's own notes, so it may
load them by default; every other skill is denied until a slice names it. A
list (`["a", "b"]`) is shorthand for each entry = `allow`.

A preset that turns a memory scope `off` (the memory plugin's
`scopes` option) gets no learned skill of that scope in its
listing or preloads, and named directly it is refused exactly as a name no
skill has: the gate rules on it as on such a name (a deny, unless a `*`
rule lets the call through), and the tool answers "unknown skill". A skill
that fails to load in the global `skills/` or the worktree root's `.minimal/skills/`
is judged the same way, since its frontmatter cannot say it is not learned:
in an `off` scope its load error is not shown. A hidden skill shadows
nothing: where it would hide another skill of its name (a global one, or one
a project ships farther along the walk), that skill is the preset's instead,
listed, preloaded and loaded as if the hidden one were not there. Memory's
`memory_save` asks this plugin's `skills.names` the same way, so a hidden
skill does not take a name. Memory answers which learned skills a preset sees
(`minimal/ext/skills/learned_visibility.hpp`, from the state memory bound
for the preset). To refuse learned skills in every scope, deny `@learned`.

```yaml
# agents/<name>.md
plugins:
  skills:
    permissions: ["*"]              # every loaded skill, on demand
    # or per name:
    # permissions: {"*": allow, house-style: preload, deploy: ask, secret: deny}
```

A preset's entry for a name replaces the default for it, and other names
keep theirs. The default can be redefined, rarely, in the `"permissions"`
member of `plugins.d/skills.json` (same shape). A project-local preset can
only narrow what the defaults give: its entry is clamped to the default for
that name, its `preload` counts as `allow`, and it cannot open a skill the
defaults never let load.
Because the tool's rule is per skill, the slice takes no rule per tool
(`permissions: {skill: ...}` names a skill called `skill`). Default:
[permission.hpp](permission.hpp); the slice: [skill_access.hpp](skill_access.hpp);
how presets and defaults combine: [docs/CONFIGURATION.md](../../../docs/CONFIGURATION.md#permissions).

## Rescans

Every scan records the mtimes of the `skills/` directories and `SKILL.md`
files it read; a lookup re-stats them and rescans on a change. A skill saved
mid-session is loadable at once, though the tool's listing (frozen in the
session's cached prefix) shows it only from the next session, or after
`/reload` in this one. The reloadable `skills` names, at `/reload`, every
skill that does not load and why.

## Disabled

No `skill` tool, no listing, no preloads; a preset's `skills` entry
draws a startup warning (it names no loaded plugin).
