# compaction-structured

The `structured` compaction strategy: when the context is compacted, the
summarizer answers through a `record_summary` tool call. The call is
validated against a schema and rendered through a template into the
summary text. Both are the operator's, in the prompt file's frontmatter;
without one, they are the built-in: eight fields (`current_task`,
`user_instructions`, `done`, `next_steps`, `topics`, `important` as
`{name, why, how}`, `lessons`, `future_tasks`) rendered as `## Section`
headers under core's framing line.

## What it adds

- `minimal_plugin_register_compaction_strategies` → `"structured"`: core's
  cut selection, this summarizer, and `record_summary` as the strategy's
  request tool. Core keeps that tool on every main request of a session
  compacting with `structured` (the summarizer request is the main request
  plus one instruction, so it stays a prompt-cache hit) and answers a stray
  call outside a compaction with a no-op error. A session on another
  strategy does not carry it.
- `minimal_plugin_register_preset_extensions`: the preset state binder (each
  preset's prompt file, read when it resolves) and `record_summary`'s
  per-preset definition, built from that file.
- `minimal_plugin_register_reloadables` → `compaction`: the prompt files,
  re-read at every session start and `/reload`.

## The prompt file

`prompts/compression-structured.md` (seeded from `bundled/prompts/`, never
overwritten). Its body is the instruction sent as the summarizer request's
last message. Its frontmatter, every key optional:

| Key | What it is | Left out |
|---|---|---|
| `description` | `record_summary`'s tool description | the built-in one line |
| `schema` | `record_summary`'s input schema: JSON Schema draft-7, written as YAML, `type: object` at its root | the built-in eight fields |
| `render` | a template over the call's input that produces the summary text | the built-in rendering (needs the built-in schema) |

A file without frontmatter is the built-in with its body, so an edited copy
of an older default keeps working. The seeded file spells the built-in out
as an editable starting point. A `schema` of your own needs a `render` of
its own: the built-in template reads the built-in fields.

The tool rides every request of a session compacting with `structured`, so
keep `description` and `schema` to names and types; the guidance for each
field belongs in the body, which is sent only at compaction time.

A small example, three fields, one a list of objects:

```markdown
---
description: Record the summary. Only call this when the harness asks for one.
schema:
  type: object
  additionalProperties: false
  required: [goal, state, files]
  properties:
    goal: {type: string}
    state: {type: string, enum: [working, blocked, done]}
    files:
      type: array
      items:
        type: object
        additionalProperties: false
        required: [path, note]
        properties:
          path: {type: string}
          note: {type: string}
render: |
  This conversation was compacted; the summary below covers it up to now.

  Goal ({{ state }}): {{ goal }}
  {% if files -%}
  Files:
  {% for file in files -%}
  - {{ file.path }}: {{ file.note }}
  {% endfor -%}
  {% endif -%}
---
Call record_summary once with the goal, whether the work is working, blocked
or done, and each file that matters with one line on why.
```

### The template

Jinja syntax as [inja](https://pantor.github.io/inja/) 3.5 implements it:
`{{ goal }}`, `{{ file.path }}`, `{% if %}` / `{% else if %}` / `{% else %}`
/ `{% endif %}`, `{% for item in list %}` (with `loop.index`,
`loop.is_last`), `{# comments #}`, `{%- -%}` to strip the whitespace
beside a tag, and inja's functions (`length`, `join`, `upper`, `lower`,
`first`, `last`, `sort`, `exists`, `default`, ...). What differs from
Jinja, and matters here:

- **An empty string is true** in a condition; an empty list, `false`, `0`
  and `null` are false. Test a string with `{% if goal != "" %}`.
- **A variable the input does not have is an error**, not an empty string.
  The call's input is the schema's shape (a call that does not match is not
  rendered, below), so a field the schema does not require needs
  `{% if exists("field") %}` or `{{ default(field, "") }}`.
- A line starting `##` is text (a Markdown heading), not a statement.
- No `include` or `extends`: a template reads no file.

Before the template sees the input, a blank string becomes `""` and a list
drops its blank entries (a blank string, an object or list with nothing in
it): a blank entry is no entry. Values are inserted as text, never
evaluated again.

### Strict, validation and fallbacks

- The schema is sent `strict` when providers' strict mode can take it:
  every object `additionalProperties: false` and requiring every property it
  declares, only the keywords strict mode knows. Otherwise it is sent
  non-strict, logged, and enforced by the validation below alone.
- Each call is validated against the schema. A call that does not match,
  or that the template cannot render (or renders only whitespace), becomes
  a free-text summary of the call's input, as JSON under core's framing
  line, logged: a compaction never fails because of the schema or the
  template.
- A call whose input carries nothing (every string blank, every list empty,
  no number or boolean) is refused, and the compaction is retried next turn.
- A model that answers in text instead gets a framed free-text summary
  (logged). A custom compression prompt (preset `compression_prompt:` or
  `/compact <name>`) is sent in place of the body, with the session's tools
  unchanged: its text reply is the summary, and a `record_summary` call in
  reply is still taken and rendered. A blank custom prompt is refused, as
  core refuses it. Text beside a call to another tool is
  the model carrying on with its task: the compaction is skipped.

### Reloading

The file is re-read, frontmatter and body together, at every session start
and `/reload`. A changed schema or description changes the declared tool:
`/reload` reports `record_summary schema changed` (or `description
changed`), and the next request is a prompt-cache miss once. A session's own reading is frozen with its preset,
so another session's start does not change the schema under it.

A file that no longer loads (a schema that does not compile, a root that is
not an object, a template with a syntax error, broken YAML) keeps the last
good reading, logged and listed by `/reload` until it is fixed. One that
never loaded, like a missing or blank one, makes the strategy summarize as
free text, with `record_summary` still declared. `minimal-server --check`
reports a default file that does not load; an unknown frontmatter key is
reported and ignored.

## Per preset

A preset picks another prompt file for its sessions:

```yaml
compaction_strategy: structured
plugins:
  compaction-structured:
    options: {prompt: compression-terse}   # prompts/compression-terse.md
```

The file has the same shape, frontmatter and all. The session declares
`record_summary` from it and its compactions validate and render with it.
A name that is not a bare file name, or has no file, or another key under
`options` fails the preset's resolve. No options: the default file.

## Configuration

- `settings.json` `compaction.compaction_strategy: "structured"` (what the
  seeded `settings.json` sets; the built-in default is `summarize`) or a
  preset's `compaction_strategy: structured`. The setting is live from
  `/config`: new sessions use it at once, a running one after its `/reload`
  (which lists `record_summary` as added or removed). Setting it to
  `summarize` is the off switch.

## Disabled

A setting or preset naming `structured` warns at startup and compacts with
core's `summarize`.
