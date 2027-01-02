# How-to: custom dynamic `/`-commands

Drop a markdown file into a commands directory and type its name in the
session — `/do-something X`. The file can run scripts, collect their output,
and compose the prompt that is submitted as the turn. No configuration, no
code: one plugin (`commands-md`) loads every `commands/*.md` -- the global
ones at server startup, a project's (once the project is trusted) when a
session there first asks.

This is a walkthrough. The terse field-by-field reference lives in
[CONFIGURATION.md](CONFIGURATION.md) § commands/. Ready-to-copy files are in
[`examples/commands/`](../examples/commands/).

---

## 1. The one rule that shapes everything

**The body never executes anything.** It is an inert template (Jinja's
syntax, as [inja](https://pantor.github.io/inja/) implements it), rendered
from already-evaluated values. All execution lives in the frontmatter's
`sources`, which run in declaration order, flat and independent. Values
inserted into the prompt are never re-evaluated — nothing a generator
printed is ever interpreted as more template, more shell, or more config. A
template cannot read a file, another template or the environment.

That one ruling buys the rest: a command file can only do what its author
wrote in `sources`, and the operator can read that block and know exactly
what will run.

## 2. Where files go

Nearest directory wins a stem collision; project shadows global:

| Directory | Trust |
|---|---|
| `<project_root>/.minimal/commands/` — the session's own project root and ancestors up to the git root | untrusted (project-local) |
| `<config>/commands/` (your own config dir) | trusted |

The two rows register at different times, because there is no session (and so
no project root) until one exists:

- **Global** (`<config>/commands/`) loads at **server startup**. An **edit**
  to a file there needs no restart: the command re-reads its file whenever
  it changed, so the next invocation runs the new version (a file that no
  longer parses runs nothing and says why; `/reload` lists it). A file
  **added or removed** is picked up at the next **session start or
  `/reload`** in any tab; a `/reload` that picked it up lists it
  (`/deploy added`). A file named like a built-in or plugin command
  (`help.md`) is not loaded; that command keeps the name, and `/reload`
  says so.
- **Project-local** registers lazily, the **first time a session rooted at
  that project** asks for its command catalog, and is cached for that root —
  **rebuilt automatically** when a file there is added, edited or removed
  (the next invocation runs the new version; no restart). The TUI re-pulls
  its autocomplete list for the focused tab's project in the background
  whenever autocomplete or `/help` is open (at most every 2 s), so a new
  command shows up within a moment of typing `/`.

A project command may shadow a global **markdown** command of the same name
for sessions rooted there. It never shadows a built-in or plugin command
(`/secret`, `/clear`, `/model`, ...): the built-in keeps the name, and the
project file with that name is neither listed nor run.

Untrusted means: an invocation that runs a source or borrows an
`agent:`/`model:` discloses each source's argv as written (its templates
not yet rendered) and the override, and asks run/cancel before anything executes (a plain template
runs as is). Trusted commands run without that prompt, like
every other command in the harness.

Sources run in the **session's project root**, with a filtered environment
and stdin at `/dev/null`.

## 3. A minimal command: template + arguments

```markdown
---
description: Greet someone in the session        # autocomplete text
args: [name]                                     # required, positional order
optional: [tone]
---
Greet {{ name }} in a sentence or two. Tone (warm when blank): {{ tone }}
```

`args` bind to positionals in order, `optional` after them:

```
/greet Ada formally
```

Only `{{ … }}`, `{% … %}` and `{# … #}` are template syntax; a single brace
is text, so JSON, awk and `${var}` in the prose reach the model as written,
and so does a line starting `##` (a Markdown heading); `{{ "{{" }}` writes
a literal `{{`. A body that does not
compile refuses the file at load, with its `file:line:col`. A name the
invocation does not define (`{{ nane }}`) is an error when the command runs,
naming where it is; nothing is submitted. So are an empty composed prompt, a
missing required argument, and a failed source.

A template can branch and loop, so the body can say more than fill in values:

```markdown
Greet {{ name }}{% if tone != "" %}, {{ tone }}{% endif %}.
{# a comment: not part of the prompt #}
```

An empty string is true in a template: test an optional with `!= ""`.

## 4. Running scripts: `sources`

Each source runs a program at invocation time; its stdout becomes a value.

```markdown
---
description: Review the working tree's current branch
args: [focus]
optional: [count]
sources:
  branch:
    run: ["/usr/bin/git", "branch", "--show-current"]
  changes:
    run: ["/usr/bin/git", "diff", "--stat", "{% if count != \"\" %}HEAD~{{ count }}{% endif %}"]
    output_cap: {max: 4000, on_exceed: fail}
---
The current branch is {{ branch }}.
Review the uncommitted work with a focus on {{ focus }}:

{{ changes }}
```

- **`run:` is an argv list, and each entry is a template** -- the body's
  syntax and values (§5), compiled when the file loads, so an entry that
  does not compile refuses the file with its `file:line:col`. Each entry
  renders to exactly one argument and reaches `execve()` as it is: no shell
  ever parses it, so a value's spaces, quotes and `$` are just text.
- An entry reads the arguments and the sources declared **before** it
  (`{{ branch }}` in a later source), never its own or a later one's: those
  have not run, and a name that is not defined is an error when the command
  runs, as in the body.
- **An entry that renders to exactly nothing is left out** (§6).
- Sources run **in declaration order**, in the session's project root.

### A shell, explicitly

A pipeline, a redirect or a `||` needs a shell: run one, with the script as
one fixed entry and each value an entry after `--`:

```yaml
sources:
  log:
    run: ["/bin/sh", "-c", "git log --oneline -n 20 -- \"$1\" | head -n 5", "--", "{{ path }}"]
```

The shell takes `--` for `$0`, so the first value is `"$1"`, the next
`"$2"`. **Values go after `--`, never into the `-c` script**: the shell
parses the script, so a value written into it would run as code. Quote each
`"$1"` in the script as you would any shell variable.

## 5. Using outputs in the prompt

Every value the invocation has, by the time the body renders (a `run:`
entry reads the same, up to the sources before its own):

| In the body | Filled from |
|---|---|
| `{{ args }}` | all positionals joined with spaces |
| `{{ positional.0 }}` … | the positionals, in order, from 0 (`length(positional)` of them; one not typed is undefined: `{{ default(positional.2, "") }}`) |
| `{{ argname }}` | a required `args:` entry |
| `{{ optname }}` | an `optional:` entry (unfilled: `""`) |
| `{{ sourcename }}` | that source's stdout (trailing newlines stripped) |
| `{{ output.src }}`, `{{ output.src.field }}` | a JSON source's parsed stdout, and its fields |
| `{{ json.name }}` | any of the above as JSON text (below) |

A value that is not a string (a JSON field holding a number or a list)
renders as its JSON; `null` renders as nothing. A declared name must be one a template reads: a letter
or `_`, then letters, digits, `_` and `-`; `args`, `positional`, `output` and
`json` are taken, and so are `true`, `false`, `null`, `and`, `or`, `in` and
`not`.

JSON sources declare their expected fields, which are then addressable
individually:

```yaml
sources:
  summary:
    run: ["make", "summary"]
    output: {type: json, fields: [plan]}
```

A missing field, or stdout that is not valid JSON, is a hard error — nothing
is submitted.

### A JSON prompt: `json.<name>`

`{{ name }}` inserts a value as raw text, so a body that is itself JSON breaks
as soon as a value holds a quote or a newline. `{{ json.name }}` inserts its
**JSON text** instead: a JSON source as its own JSON, anything else as a
quoted, escaped JSON string (`json.args`, `json.positional.0`,
`json.output.src.field` too). That is how a command feeds a
[node preset](PLUGINS.md), whose input must be JSON matching its schema:

```markdown
---
description: Invoice file -> its grand total, via the node-extract preset
args: [file]
agent: node-extract                    # this command's turn runs as the node
sources:
  doc:
    run: ["cat", "{{ file }}"]
---
{"text": {{ json.doc }}}
```

```sh
minimal run "/extract-total invoice.txt" --output-format result
# {"currency":"EUR","total":12.5}
```

(`examples/commands/extract-total.md` is this file.)

## 6. Optional arguments and the command line

An unfilled optional is **empty** (`""`, which renders nothing), and one
rule carries it onto a command line: a `run:` **argv entry that renders to
exactly `""` is left out**. So `"{{ count }}"` alone drops out when `count`
was not given, and a flag goes with its value when the entry tests for it:
with the §4 example saved as `branch-review.md`, `/branch-review x` runs
`git diff --stat`; `/branch-review x 2` runs `git diff --stat HEAD~2`.

Keep a flag and its value in ONE entry, or test both: `["git", "log", "-n",
"{{ count }}"]` with `count` unfilled runs `git log -n`, which git refuses
for its missing count; write `"{% if count != \"\" %}--max-count={{ count }}{% endif %}"`.

The rule has two costs:

- **An empty argument cannot be passed.** An entry that renders nothing --
  an optional not given, a source that printed nothing, `""` itself -- is
  gone, not an empty string.
- **In `sh -c` form an empty value moves the ones after it.** `"$2"` is the
  second value that is there: with `{{ a }}` empty, it is what `{{ b }}`
  gave. Give an optional a value that is never empty,
  `"{% if a != \"\" %}{{ a }}{% else %}-{% endif %}"` (an empty string
  is defined, so `default()` does not replace it), or branch in the script
  on `$#`.

## 7. A shell pipeline as a source

When the data comes from a pipeline, run it through a shell (§4) and place
it in the body like any other value:

```markdown
---
description: Draft release notes from recent commits (pass the version)
args: [version]
sources:
  commits:
    run: ["/bin/sh", "-c", "tag=$(git describe --tags --abbrev=0) || exit 1; log=$(git log --oneline \"$tag\"..HEAD) || exit 1; printf '%s\\n' \"$log\" | head -n 40"]
---
Draft release notes for {{ version }}.

Commits since the last tag:
{{ commits }}
```

A pipeline's status is its last command's: a failing first stage would pass
as success and submit a prompt built on nothing, so run each step that can
fail on its own first (`|| exit 1`), as above. A `$` or a backticked `!` in
the body is prose.
(Command files written in opencode's syntax -- `$ARGUMENTS`, `$1`,
`` !`cmd` `` -- are converted by `minimal-server --migrate-config`: see
CONFIGURATION.md, "Coming from opencode". A `$ARGUMENTS` left in a file
fails to load, naming `{{ args }}`. So are bodies in the placeholder syntax
before templates, `{name}` and `{x|json}`, and a source's `sh:` script or
`{name}` in a `run:` entry: see CONFIGURATION.md, "Upgrading from 1.2".)

`@file` expansion is not implemented.

## 8. No-body mode: a script that writes the whole prompt

Omit the body and the **sole text source's stdout IS the prompt** — useful
when a CLI utility computes the entire thing (zero or more than one text
source with no body is a load/invocation error):

```markdown
---
description: Compose a review prompt from the repository's own state
sources:
  composed:
    run: ["/bin/sh", "-c", "./scripts/compose-review-prompt.sh"]
    output_cap: {max: 20000, on_exceed: confirm}
---
```

## 9. Guardrails

- **`timeout:`** (seconds per source, default 600, `0` = infinite): at the
  deadline the process group is SIGKILLed and the run fails.
- **`output_cap:`** (token estimate, default ~50000): there is no truncation
  — half a prompt costs the same as a whole one and does half the job. On
  exceed, `on_exceed: confirm` asks submit/cancel and, if you submit, ships
  the already-capped first run's output (a re-run would repeat the
  generator's side effects); `on_exceed: fail` aborts.
- **Failures are status lines, never turns.** Nonzero exit, timeout, missing
  JSON field, declined cap → an error status line; nothing is submitted,
  nothing reaches the model, nothing enters the transcript.
- **Generators run with a filtered environment** (`PATH`, `HOME`, `LC_*`,
  …) — never the server's own, so a command file cannot silently read a
  provider API key through an env-var leak. The server adds
  `MINIMAL_SESSION_ID`, `MINIMAL_GROUP_ID` (when the session is in a run
  group) and `MINIMAL_SERVER`, so a `minimal run` a source starts is filed
  under the invoking session.
- **Untrusted (project-local) commands disclose and confirm** their sources
  before every run — a repo-shipped `commands/*.md` never executes anything
  the first time you type its name without asking.

## 10. Per-turn model and agent

```yaml
---
model: anthropic/claude-sonnet-4-5
agent: plan
---
```

The turn this command submits runs on the given model and/or agent preset;
the session's sticky choices are untouched. A malformed `model:` refuses to
load (shape is checked at parse time).

## 11. Trying the examples

[`examples/commands/`](../examples/commands/) holds the files used in this
walkthrough. Copy one into a discovery directory: a project's
`.minimal/commands/` is picked up on the next invocation (§2); a copy in the
global `commands/` at the next `/reload` or new session.

```sh
mkdir -p .minimal/commands
cp examples/commands/greet.md .minimal/commands/   # project-local (untrusted)
# or, to make it trusted:
cp examples/commands/greet.md ~/.config/minimal/commands/
```
