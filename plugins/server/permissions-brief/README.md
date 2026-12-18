# permissions-brief

An allow-only session's permission rules, stated in its system context.
Nobody can answer a permission prompt in an allow-only session (every
`minimal -p` run without `--dangerously-bypass`), so without this the model
finds the edges by being denied.

## What it adds

A context contributor (default priority) that, for a session starting in the
`allow-only` run mode, adds a **Permissions** section rendered from the rules
the session's tool calls will meet:

- one line per tool the preset offers, with `ask` counted as denied, its
  allow and deny patterns, and its rule outside the project for path tools;
- one line per permission model (tools-web, mcp, skills), its own summary;
- where a shell tool is offered, how commands are matched: every part of a
  pipeline or list and every substitution must match an allow, and a
  redirect into a file or a command that cannot be read in full is denied.

Rendered once per session (creation, resume, subagent spawn) and frozen with
the session's context, like every context section: a run mode changed later
in the session does not re-render it. Other run modes get nothing.

## Configuration

None.

## Disabled

No section is added; `context_contributors.disabled: ["permissions-brief"]`
in `settings.json` does the same without disabling the plugin.
