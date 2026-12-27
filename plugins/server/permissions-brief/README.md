# permissions-brief

A session's permission rules, stated in its system context, so the model
does not find the edges by being denied -- a bare denial sent it probing
variations of the call instead of working.

## What it adds

A context contributor (default priority) that adds a **Permissions** section
rendered from the rules the session's tool calls will meet.

For a session starting in the `allow-only` run mode (every `minimal -p` run
without `--dangerously-bypass`), where nobody can answer a prompt, all of
them:

- one line per tool the preset offers, with `ask` counted as denied, its
  allow and deny patterns, and its rule outside the project for path tools;
- one line per permission model (tools-web, mcp, skills, sdk-tools), its own
  summary in the names the model calls (`` `mcp__gh__*`=deny ``, a host glob,
  a skill name) -- never a config key, preset or plugin name;
- where a shell tool is offered, how commands are matched: every part of a
  pipeline or list and every substitution must match an allow, a redirect
  into a file must also pass the shell's redirect rule (`bash_redirect`, its
  own line), and a command that cannot be read in full is denied.

In any other run mode an ask reaches the user (or `bypass` approves it), so
only what no prompt can approve:

- a tool whose mode is `deny`, with the patterns that except inputs from it;
- the deny patterns of a tool that otherwise runs or asks;
- the same for paths outside the project;
- the line of each permission model that denies something;
- where a shell tool is listed, that a deny on any part of a command denies
  all of it.

Nothing denied, no section.

Rendered once per session (creation, resume, subagent spawn) and frozen with
the session's context, like every context section: a run mode changed later
in the session does not re-render it.

## Configuration

None.

## Disabled

No section is added; `context_contributors.disabled: ["permissions-brief"]`
in `settings.json` does the same without disabling the plugin.
