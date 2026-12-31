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

# --- tools, and their permissions ---------------------------------------------
# Fail-closed: no tools and no plugins means NO tools. Entries are permission
# keys (never aliases); ["*"] is every registered tool (discouraged, warned
# about at startup: list what the agent needs). An entry is a name, or
# {name: permissions} -- a slice in the owning plugin's shape that overrides
# its defaults (and plugins.d/<plugin>.json "permissions") for this preset.
# Each plugin's defaults and keys: its permission.hpp, its README.
tools:
  - ask_user
  - spawn_subagent
  - checklist_set
  - checklist_update
  - checklist_view: allow        # already the default; shown for the shape
# Every tool these plugins register, now and later -- with the same optional
# permissions, per plugin (and per tool inside it).
plugins:
  - tools-fs:
      out_of_workdir: deny       # paths outside the project
      read: {deny: ["**/.env", "**/.env.*", "**/secrets/**"]}  # replaces the dotenv default
  - tools-search
  - tools-bash:
      default: ask               # the mode when no pattern wins
      allow: ["git status*", "git log*"]  # a deny wins; else the most specific pattern
      deny: ["rm *"]
  - skills:                      # list form = all allow; map form per skill
      "*": allow
      house-style: preload       # body shipped in the system prompt
      deploy: ask                # loading prompts (grant key skill:deploy)
      secrets-rotation: deny     # hidden and refused
  - mcp:
      servers: {github: ask}     # per server: allow | ask | deny
  - tools-web:
      hosts: {"docs.python.org": allow, "*.example.com": deny}
# Dynamic tool members a plugin offers: here, mcps.json servers by name.
tool_sources:
  mcp: [github]
steps: 40                        # tool-round ceiling per turn, wherever it runs
# tool_choice: final             # auto | required | final (the turn ends only
#                                # through a tool call: a node's submit_result)

# --- sessions and prompt -----------------------------------------------------
# retention: runs                # the retention class its sessions are kept under
# context_contributors: {enable: [permissions-brief]}  # only these plugins' sections

# --- per-plugin tool configuration -------------------------------------------
# Each plugin's own slice, by the namespace its tools declare.
tool_config:
  python:
    packages: [numpy]            # ensured into the per-project venv
  subagents:
    # Who this preset may spawn with spawn_subagent (the subagents plugin;
    # preset keys = file stems). ["*"] = any, started without asking; absent
    # = any, but each start asks first; [] withholds the tool.
    allowed: [explore, general]
  memory:
    # What this preset's sessions do with each memory scope: off | read |
    # read_write (the default). A memory tool left with no scope is not
    # offered; `off` also keeps that scope's learned skills out of the list.
    scopes: {global: read, project: read_write}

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
