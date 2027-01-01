---
# A reference preset: every structural frontmatter field, annotated. Copy it,
# then delete what you do not need -- most presets use a handful of these.
# Field-by-field semantics: docs/CONFIGURATION.md, "agents/ and prompts/".
# Names like `github`, `deploy` or `house-style` are placeholders: the startup
# check warns about any server or skill your config does not define.

# --- identity and listing -----------------------------------------------------
name: reference                  # display name; the preset KEY is the file stem
description: Every preset field in one place, annotated.
mode: primary                    # all | primary | subagent (subagent = hidden from the picker)
color: "#7aa2f7"                 # agent picker colour
# hidden: true                   # not listed, still spawnable
# disable: true                  # refuses to resolve, not listed

# --- model ----------------------------------------------------------------------
# A <provider>/<model> ref from providers.json, applied only when this preset
# runs as a SUBAGENT; a primary session runs the user's pick, else
# settings.default_model. A reasoning variant is addressed with @<name>.
# model: anthropic/claude-opus-4-5@high
compaction_strategy: structured  # summarize | a plugin's strategy (compaction-structured)
# compression_prompt: terse-compression   # prompts/<name>.md for summaries

# --- plugins: tools, permissions, options --------------------------------------
# One entry per plugin the agent uses. Fail-closed: a plugin with no entry
# gives NO tools, so no entries means no tools. Each entry takes:
#   enabled_tools  the plugin's tools this preset is offered, by the names the
#                  plugin registers (never aliases); absent = every tool it
#                  registers, now and later; [] = none (the entry only
#                  configures)
#   permissions    a slice in the plugin's own shape that overrides its
#                  defaults (and plugins.d/<plugin>.json "permissions") for
#                  this preset; a project-local preset's only narrows
#   options        the plugin's per-preset settings, in its own schema
# An empty entry (`name: {}`) is every tool, with the defaults. Each plugin's
# defaults, keys and options: its README.
plugins:
  tool-ask: {}
  subagents:
    # Who this preset may spawn with spawn_subagent (the subagents plugin;
    # preset keys = file stems): a list starts those without asking and
    # denies every other. ["*"] = any, without asking where the operator's
    # plugins.d rules do not say otherwise; absent = any, each
    # start asks first; [] (or deny) withholds the tool. The map form sets
    # a mode per target: {default: ask, targets: {explore: allow}}.
    permissions: [explore, general]
  checklist:
    enabled_tools: [checklist_set, checklist_update, checklist_view]
    permissions:
      checklist_view: allow        # already the default; shown for the shape
  tools-fs:
    permissions:
      out_of_workdir: deny         # paths outside the project
      read: {deny: ["**/.env", "**/.env.*", "**/secrets/**"]}  # replaces the dotenv default
  tools-search: {}
  tools-bash:
    permissions:
      default: ask                 # the mode when no pattern wins
      allow: ["git status*", "git log*"]  # a deny wins; else the most specific pattern
      deny: ["rm *"]
  skills:
    permissions:                   # list form = all allow; map form per skill
      "*": allow
      house-style: preload         # body shipped in the system prompt
      deploy: ask                  # loading prompts (grant key skill:deploy)
      secrets-rotation: deny       # hidden and refused
  # Dynamic tool members a plugin offers: here, mcps.json servers by name.
  mcp:
    permissions:
      servers: {github: ask}       # per server: allow | ask | deny
    options:
      servers: [github]            # the servers its sessions bring up; absent = none
  tools-web:
    permissions:
      hosts: {"docs.python.org": allow, "*.example.com": deny}
  tools-python:
    enabled_tools: [python_exec, python_interrupt, python_restart]
    options:
      packages: [numpy]            # ensured into the per-project venv
  memory:
    enabled_tools: [memory_read]
    options:
      # What this preset's sessions do with each memory scope: off | read |
      # read_write (the default). A memory tool left with no scope is not
      # offered; `off` also keeps that scope's learned skills out of the list.
      scopes: {global: read, project: read_write}
steps: 40                        # tool-round ceiling per turn, wherever it runs
# tool_choice: final             # auto | required | final (the turn ends only
#                                # through a tool call: a node's submit_result)

# --- sessions and prompt -----------------------------------------------------
# retention: runs                # the retention class its sessions are kept under
# context_contributors: {enable: [permissions-brief]}  # only these plugins' sections

# --- provider request parameters -------------------------------------------
# Sent verbatim, overriding the model's providers.json parameters. Any other
# unknown frontmatter key is a load error.
parameters:
  temperature: 0.3
---

You are a general assistant configured from the reference preset. This body is
the system prompt, sent as-is; project context (AGENTS.md / CLAUDE.md) is
appended after it.

Prefer reading before changing anything, ask before destructive steps, and say
plainly when a tool you need is not available to you.
