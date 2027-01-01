# memory

Facts and workflows the model saves for later sessions. Nothing here is
specific to coding.

Every saved entry is in every session's context: pinned facts in full, every
other entry as its one-line description. A **token budget** bounds the total,
and a save that would exceed it fails. So the model never has to remember to
search for what it might have saved, and the memory cannot grow into a pile
nobody reads -- a full budget makes the model forget, shorten or merge first.

## Entries

Two types, each `project` or `global` scoped:

| | project | global |
|---|---|---|
| **fact** | `<worktree>/.minimal/memory/<name>.md` | `<config>/memory/<name>.md` |
| **skill** | `<worktree>/.minimal/skills/<name>/SKILL.md` | `<config>/skills/<name>/SKILL.md` |

`<worktree>` is the nearest directory above the session holding `.git` (the
session root without one). Project entries live in the project, so they can
be committed and reviewed with it.

A fact:

```markdown
---
name: deploy-target
description: the service deploys to fly.io app adr-prod; staging is adr-stg
pinned: true          # optional
---
Details and reasons.
```

The `description` is the line every session sees: for a fact, the fact itself;
for a skill, what it does and when to load it. A **pinned** fact shows its
whole body in every session instead of the description (still required:
`memory_read` and `/memory` show it as the summary) -- for standing rules and
preferences.

A **skill** is an ordinary SKILL.md with `learned: true` in its frontmatter;
the skills plugin loads it with the `skill` tool, and its `@learned` access
selector (allowed by the skills plugin's default) is what lets it through.
Deleting the `learned:` line hands the skill over to you: it leaves the
memory budget and the memory view. Memory only manages learned skills in the
two directories above.

Edit the files by hand freely; a file that does not parse is skipped (and
listed as unreadable in `/memory`).

## The budget

What an entry costs is the bytes it puts into context, at ~4 bytes a token:

- a pinned fact: its `### name` heading and body
- any other fact: its `- name: description` line
- a skill: its line in the skill tool's listing

One budget (`budget_tokens`, default 3000) covers everything a session sees:
this project's entries and the global ones, facts and skills. It gates saves,
not rendering: a global entry saved in a small project can leave a bigger one
over budget. That session still shows everything that fits and its Memory
section says it is over budget; the next save there fails until something is
forgotten.

The section has a byte cap too, core's `context_contributors.max_bytes_per_section`
(settings.json, 16 KiB by default). A budget above it, or entries added by
hand, can render more: the section then shows whole entries in its order
(pinned facts, fact lines, saved skills) up to the first that does not fit,
and ends with how many are not shown. An entry is never cut. `/memory` lists
them all.

Every session start and memory call reads the entry files, so a folder
(facts or skills, global or project) is read up to 512 entries, the first by
file name ([policy.hpp](policy.hpp)). The rest of a folder filled by hand is
not loaded: not shown, not counted against the budget, and not found by
`memory_read` or `memory_forget`. The section, `/memory` and the view say
how many. A description longer than `memory_save` allows is cut to that
length.

## How the model meets it

- **The Memory section** of each session's context (the core
  context-contributor seam): pinned facts, one line per fact, the names of
  saved skills (their descriptions are in the skill tool), and budget use.
  Rendered once per session, so the prompt cache stays stable; what is saved
  during a session shows from the next one. It points only at tools the
  session's preset offers: "read the full text with `memory_read`" needs
  `memory_read`, the skill names need the `skill` tool, the budget line needs
  `memory_save`. A preset with none of them still gets the facts. To keep the
  section out of a preset entirely: `context_contributors: {disable: [memory]}`
  in its frontmatter; to keep it out everywhere, disable the plugin.
- **Tools:**

| Tool | Purpose |
|---|---|
| `memory_save` | `type`, `scope`, `name`, `description`, `body`, `pinned` -- all required (`pinned` is false for every skill). Replaces an entry with the same name, type and scope; a name taken by another type or scope is refused (only visible entries count: an untrusted project's are not). Returns the entry's name, type, scope and token cost, and the budget used. Over budget nothing is saved, and the error says what to shorten or lists the costliest saved entries. |
| `memory_read` | An entry's full text, by `name`, `scope` and `type`, all required: a global and a project entry can share a name, so the name alone does not name one. Returns its name, type, scope, description and body (and `pinned` for a pinned fact). |
| `memory_forget` | Deletes an entry, named by the same three fields. Returns its name, type and scope, and the budget used. |

All three run without a prompt by default (see Permissions). The bundled `build`/`helper` presets take all three
(`memory: {}`); `general`/`plan`/`review`/`explore` take `memory_read`
(`memory: {enabled_tools: [memory_read]}`).
A preset can narrow each scope ([Scopes per preset](#scopes-per-preset)).

## Scopes per preset

A preset can narrow what its sessions do with each scope, in its `memory`
entry's `options`:

```yaml
plugins:
  memory:
    options:
      scopes:
        global: read        # off | read | read_write
        project: read_write
```

| Value | The scope's facts and learned skills |
|---|---|
| `off` | not in the session's memory: not shown, not read, saved or forgotten by the memory tools, not counted against the budget, and not in the skill tool's list or preloads |
| `read` | shown and read (`memory_read`, the skill tool), never saved or forgotten |
| `read_write` | the default for both: shown, read, saved and forgotten |

The model meets the result, never the setting. Each tool's `scope` takes only
the scopes it may use there: `memory_read` the ones read, `memory_save` and
`memory_forget` the ones written. A tool left with no scope is not offered at
all -- `read` everywhere drops `memory_save` and `memory_forget`, `off`
everywhere drops all three, and there is no Memory section. A call naming
another scope anyway (a direct call, a stale schema) is refused. The section
shows only the scopes read and, when the session saves to one scope only,
says that nothing new can be saved to the other ("Entries marked (global) are
read-only in this session, and nothing new can be saved for every project.");
`memory_save`'s description says the same. With only `global` writable, its
scope description keeps the rule that global holds nothing about the current
project.

An untrusted project's entries are not loaded and its saves fail (Trust,
below), so `global: off` there leaves a session no memory: the section says
so plainly, and points the user at `/trust-directory`.

Some things stay per project, not per preset:

- **Read roots** (Permissions, below) are asked for by project alone, so a
  scope a preset turns off stays readable by path to a file tool, without the
  outside-the-project ask. `off` hides the entries from the session's memory;
  it does not hide the files.
- **`/memory`** is the user's view of everything, whatever the preset.

A learned skill in an `off` scope is no skill of the session's at all: the
skill tool's list leaves it out, and a call naming it directly is refused
exactly as a name no skill has (the skills plugin asks memory, through
`memory.learned_visibility`). So is a skill there that fails to load: its
frontmatter cannot say it is not a learned one, so its load error is not
shown either. With both scopes `off`, the skill tool says nothing of skills
saved during a session.

`memory_save` checks a name against what the session sees. A learned skill
in an `off` scope does not take its name, so a skill of that name can be
saved in the other scope; the skills plugin then serves that one to the
session, as if the hidden one were not there. A curated skill anywhere the
skills plugin reads still takes its name.

The two scopes' directories can be one: the config directory is the
project's `.minimal/`, or a link to it. Then each file belongs to both
scopes. A save that would replace such a file is refused when the session
may not write the other scope, and so is a `memory_forget` of one. Where the
other scope is `read`, its entry is in the session's memory and the refusal
names it, as for any name two scopes share. Where it is `off`, the refusal
names neither that scope nor the file ("a fact named ... already exists",
"... cannot be forgotten in this session"). A new name saves as usual. A
learned skill in such a directory is judged as a global one by the skill
tool, so `global: off` hides it there.

The options are parsed once per preset, when it resolves: malformed ones (an
unknown key or scope, a value other than the three) fail that preset's
resolve with an error naming the preset and the key.

## Trust

A project's entries are instructions its author chose, so they load only for
a trusted project (`/trust-directory`, or `project_local.mode: "all"`), like
project skills. The trust prompt counts them; an untrusted project's Memory
section says how many are not loaded, and project-scope saves there fail.

## Operator: `/memory`

`/memory` opens the memory view (the `memory-view` client plugin): budget use,
every entry with its type, scope, pin, cost and a preview, the full entry,
and deletion. `/memory status` answers in text.

## Configuration

`plugins.d/memory.json`:

```json
{
  "budget_tokens": 3000,
  "max_body_bytes": 16384
}
```

Both apply live. `max_body_bytes` is at most 524288 (512 KiB): an entry is
read back under the 1 MiB cap every config file is read with.
An invalid config disables the plugin for that run, and `/memory` says why.

`writes_prompt` was removed: saving and forgetting are allowed by default now
(see Permissions). A file that still sets it is refused with an error naming
the key, and the plugin stays off on every start until the key is gone --
delete it, and set `memory_save`/`memory_forget` to `ask` under
`"permissions"` to keep them gated. `minimal-server --migrate-config` does
this for you: it drops the key and keeps both tools at `ask` on an old config
(a `permissions.json`, the key still set, or an earlier migration's
`*.pre-migrate` backups) unless the file said `"writes_prompt": false` or
`permissions.json` gave file writes another answer
([docs/CONFIGURATION.md](../../../docs/CONFIGURATION.md#the-memory-plugins-writes_prompt)).

## Permissions

| Key | Default |
|---|---|
| `default` | -- (each tool's own) |
| `memory_read` | `allow` |
| `memory_save` | `allow` |
| `memory_forget` | `allow` |

The memory is the agent's own: every entry is a file the user can read and
delete in `/memory`, so confirming each save or forget is a prompt nobody
reads. To gate them, a preset (or `plugins.d/memory.json`, changing the
default) sets `memory_save: ask` (and `memory_forget`). No tool takes patterns.

The directories entries are read from -- `<config>/memory`,
`<config>/skills`, and a trusted project's `.minimal/memory` and
`.minimal/skills` (its worktree root may lie above the session's project)
-- are registered with core as **read roots**: a rule that only reads
(`read`, `grep`, `grep_files`, `glob`, bash's `bash_read`) is not held to
`out_of_workdir`'s default there, in any preset, so an entry's file opens
without a prompt. Its patterns -- an `ask` or `deny` written for it -- still
apply, and writes are untouched. Disabled, the roots go too.

Set per preset
(`plugins: {memory: {permissions: {memory_save: allow}}}`). Defaults:
[permission.hpp](permission.hpp), which `plugins.d/memory.json` `"permissions"` can redefine (rarely needed); the slice shape: [docs/CONFIGURATION.md](../../../docs/CONFIGURATION.md#permissions).
