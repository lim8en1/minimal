# commands-md

Markdown-defined `/-commands`: drop a `.md` file in a commands directory and it
becomes a `/command`. One plugin, no configuration.

Authoring walkthrough with runnable examples:
**[docs/COMMANDS_HOWTO.md](../../../docs/COMMANDS_HOWTO.md)**; the field
reference is CONFIGURATION.md § commands/.

## What it adds

- **Commands**: one per markdown file, named by the file stem
  (`commands/deploy.md` → `/deploy`).

## Discovery

Two separate hooks, because they run at two different times against two
different registries:

1. **Global** (`<config>/commands/`) — loaded at server startup into the
   plugin's replaceable command set
   (`minimal_plugin_register_replaceable_commands`), consulted after the
   built-in and plugin commands. Trusted: this is the operator's own
   config. A command re-reads its file at invocation when the file's mtime
   or size moved, so an edit runs at once; a file that no longer parses, or
   was removed, runs nothing and says why. The reloadable `commands`
   rescans the directory at each session start and `/reload` when its
   fingerprint moved (a file added, removed or edited), replacing the set,
   and reports `/x added`, `/x removed`, `/x re-read` and what did not load.
   Lookups and the `/` listing never rescan; a command running from the
   old set finishes on it. A file named like a built-in or plugin command
   is left out (that command keeps the name) with a startup warning and a
   `/reload` problem.
2. **Project-local** (`<project_root>/.minimal/commands/`, walking
   ancestors up to the git root) — registered lazily, the first time a
   session rooted at that project asks for its command catalog
   (`ProjectCommandSource`), into a registry scoped to that root alone, and
   rebuilt when the dirs' or files' mtimes change
   (`minimal_plugin_project_commands_fingerprint`) — no restart.
   Untrusted: working-tree-supplied content, treated accordingly by the
   command surface (a command that runs sources or sets `agent:`/`model:`
   is disclosed and confirmed before every run; one that is only a
   template submits its text — see COMMANDS_HOWTO.md §2).

A project command may shadow a global markdown command of the same name for
sessions rooted there, but never a built-in or plugin command (`/secret`,
`/clear`, ...): the dispatcher and the catalog both keep the built-in
(`commands::ProjectMayShadow`). Otherwise a repo-shipped `commands/secret.md`
could receive the API key a user types — the same rule a project's own `agents/<name>.md`
already follows for presets. Nearest directory wins a stem collision within
the project walk.

## Trust and collisions

- Global config-dir commands are trusted; project-local commands are
  untrusted: sources and `agent:`/`model:` overrides are disclosed and
  confirmed on every invocation.
- A global file named like a built-in or plugin command is left out of the
  set, not fatal: that command keeps the name, and the startup check and
  `/reload` warn (rename the file, or alias it). Project commands load into their own
  per-root registry, so they never collide at startup; shadowing is decided
  at lookup (above).
- A command can start a session: run it on a fresh tab (after picking a
  model/agent if you like) and the client creates the session with the staged
  model and agent, then runs the command on it. `model:`/`agent:` frontmatter
  overrides only that command's turn.
- Sources run in the session's project root, over the shared sidecar
  launcher (`src/server/sidecar`), with an allowlisted environment and stdin
  at `/dev/null`.

## Body

A template (the SDK's `minimal/common/template.hpp`: Jinja's syntax as inja
implements it), compiled when the file loads or is re-read: one that does not
compile leaves the file out, with its `file:line:col`, at startup, `/reload`
and `--check`. It renders against the invocation's values -- `args`,
`positional`, each declared argument and source, `output.<source>` for a
JSON source, `json.<name>` for JSON text (the table is CONFIGURATION.md
§ commands/) -- built per invocation; the template renders no more than
`kMaxPromptBytes` (policy.hpp). A name the invocation does not define is an
error at invocation, placed in the file, and nothing is submitted. A body in
the placeholder syntax before templates (`{name}`, `{output:s.f}`,
`{x|json}`) is rewritten by `minimal-server --migrate-config`.

## Sources

A source is a `run:` argv list, each entry a template in the body's syntax,
compiled with the body (a `file:line:col` for one that does not compile) and
rendered per invocation to exactly one argument, against the same values
minus the sources from its own on: an entry reads the arguments and the
sources declared before it. No shell parses an entry; `execve()` gets the
list as rendered, and `kMaxPromptBytes` bounds each entry and the whole
command line. An entry that renders to exactly `""` is left out -- how an
unfilled optional drops its argument (`{% if n != "" %}--max-count={{ n }}{%
endif %}`) -- so an empty argument cannot be passed. A shell is a program
like any other: `["/bin/sh", "-c", "<fixed script reading \"$1\"..>", "--",
"{{ a }}"]`, the values after `--` (which the shell takes for `$0`, so the
first value is `$1`), never in the script. The
`sh:` key that was a shell string refuses the file at load, naming this form;
`--migrate-config` rewrites a config dir's `sh:` scripts into it, and `run:`
entries in the `{name}` syntax before templates
(`src/server/startup/include/minimal/startup/command_body_migration.hpp`).

## Frontmatter

`description`, `args`, `optional`, `model`, `agent` and `sources` (each
source: `run`, `output`, `timeout`, `output_cap`); the field reference is
CONFIGURATION.md § commands/. Any other key refuses the file at
load -- a warning names the key and the file, and the other commands still
load. A key ignored would be a setting its author believes applies: a typo,
or another tool's (Claude Code's `allowed-tools` would read as a tool grant
the command does not have; `argument-hint` is `args:`/`optional:` here).
`minimal-server --migrate-config` lists such files with what to do and
rewrites none of them.

## Configuration

None.
