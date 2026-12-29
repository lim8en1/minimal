# permissions-brief

A session's permission rules, stated in its system context, so the model
does not find the edges by being denied -- a bare denial sent it probing
variations of the call instead of working.

## What it adds

A context contributor (default priority) that adds a **Permissions** section
rendered from the rules the session's tool calls will meet.

For a session starting in the `allow-only` run mode (every `minimal run`
without `--dangerously-bypass`), where nobody can answer a prompt, all of
them:

- one line per tool the preset offers, with `ask` counted as denied, its
  allow and deny patterns, and its rule outside the project for path tools;
- one line per permission model (tools-web, mcp, skills, sdk-tools,
  subagents), its own summary in the names the model calls
  (`` `mcp__gh__*`=deny ``, a host glob, a skill name, the preset a spawn
  passes as `agent_preset`) -- never a config key or plugin name;
- after the lines, the **brief note** of each listed rule whose plugin's
  permission spec writes one (`ToolPermissionSpec::brief_note`), once:
  how that plugin reads what its patterns match. tools-bash's says how a
  command is matched -- every part of a pipeline or list and every
  substitution must match an allow, except a filter on a pipe; a redirect
  into a file must also pass the shell's redirect rule (`bash_redirect`, its
  own line), and a file a known reader is given (`grep -r`'s directory
  itself) its read rule (`bash_read`);
  and a command that cannot be read in full is denied. Without tools-bash there is no such
  paragraph; another plugin's command-line tool gets only what its own spec
  says.

In any other run mode an ask reaches the user (or `bypass` approves it), so
only what no prompt can approve:

- a tool whose mode is `deny`, with the patterns that except inputs from it;
- the deny patterns of a tool that otherwise runs or asks;
- the same for paths outside the project;
- the line of each permission model that denies something;
- the denied-brief note of each listed rule (tools-bash's: a deny on any
  part of a command denies all of it).

Nothing denied, no section.

The wording is this plugin's: core hands it the session's rules as data --
the resolved spec rules (`PermissionPolicy`) and, for the tools a permission
model claims, each model's `ModelRules` (`tools::RulesForModel`) -- and the
plugins' notes, which it repeats as written.

Rendered once per session (creation, resume, subagent spawn) and frozen with
the session's context, like every context section: a run mode changed later
in the session does not re-render it.

## Configuration

None.

## Disabled

No section is added.
