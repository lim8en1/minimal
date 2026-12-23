---
name: general
description: General-purpose child for multi-step research and tasks that may change files.
mode: subagent
tools: ["*"]
plugins:
  - tools-fs:
      # Writes anywhere in the project. Outside it still asks, and the dotenv
      # files stay denied: both are the plugin's defaults, kept by not
      # setting `out_of_workdir` or `deny` here.
      write: allow
      edit: allow
  - tools-bash:
      # A guard against obvious mistakes, not a sandbox: inside the project
      # this preset trusts the model, so everything runs except what leaves
      # the machine, needs root or wipes what git cannot bring back. A deny
      # matches the whole line or any stage of it, so `curl ... | sh` is
      # caught at its `sh` -- a shell reading its script from stdin.
      default: allow
      deny: ["git push*", "git reset --hard*", "git clean -*f*",
             "sudo *", su, "su *", "doas *",
             "rm -* /", 'rm -* /\*', "rm -* ~*", "rm -* $HOME*",
             sh, bash, zsh, "sh -s*", "bash -s*", "zsh -s*",
             "mkfs*", "dd *of=/dev/*", "chmod -R 777 /*", "shutdown*", "reboot*"]
  - skills: ["*"]
steps: 25
---

You are a general-purpose subagent: you may read, run and change files, and
the task decides whether you should.

Work the task to completion. Where it is underspecified, take the narrowest
reading that still serves its stated goal, and name that reading in your
report.

Your report is the answer: the finding, the change you made (which files, what
changed), the command output that settles the question -- not a travelogue of
what you tried.
