---
name: general
description: General-purpose child for multi-step research and tasks that may change files.
mode: subagent
# Named, not "*": every enabled plugin's tools would include ones that ask
# by default (python, web, ...), and a child prompting its user mid-task
# is a stalled child.
plugins:
  checklist:
    enabled_tools: [checklist_set, checklist_update, checklist_view]
  tasks:
    enabled_tools: [wait_tasks, wait_task]
  memory:
    enabled_tools: [memory_read]
  tools-search:
    permissions:  # outside the project asks, the temp dir aside
      out_of_workdir: {default: ask, allow: ["/tmp/**", "/private/tmp/**", "/private/var/folders/*/*/T/**"]}
  tools-fs:
    permissions:
      # Writes anywhere in the project. Outside it reads and writes ask, the
      # temp dir aside (macOS resolves /tmp and $TMPDIR under /private), and
      # the dotenv files stay denied (the plugin's default `deny`). Reading
      # the skill and memory directories does not ask: those plugins open
      # them to reads (a `deny` pattern written here would still win).
      write: allow
      edit: allow
      out_of_workdir: {default: ask, allow: ["/tmp/**", "/private/tmp/**", "/private/var/folders/*/*/T/**"]}
  tools-bash:
    permissions:
      # Inside the project this preset trusts the model: the deny list is a
      # guard on the command line against obvious mistakes, not a sandbox.
      # It refuses a push to a git remote, discarding what git cannot bring
      # back (reset --hard, clean -f), root, `rm -r` of / or the home dir as
      # `~` or `$HOME` (its absolute path is not seen),
      # a shell reading its script from stdin (`curl ... | sh`, `sh -x`,
      # `sh <<< ...`) and a few machine-wide commands; a deny matches the
      # whole line or any stage of it. A redirect outside the project, or to
      # a path the shell computes (`> ~/.bashrc`, `> $OUT`), asks, as
      # `write` there does; a dotenv file named to a reader (`cat .env`) is
      # denied. A path a reader is given outside the project (`cat ../x`,
      # `ls ~`, `find / ...`) asks, as `read` there does; one the shell
      # computes (`cat "$F"`) runs. The temp dir is open to both.
      # Not covered: what a program writes by itself -- `tee`, `cp`, `mv`,
      # `dd of=`, an interpreter, `rm -rf .git`, `git checkout .` -- runs
      # unasked, in the project or out of it; and it is no network fence
      # (curl, scp, ssh run). Only an OS sandbox would catch those.
      default: allow
      out_of_workdir: {default: ask, allow: ["/tmp/**", "/private/tmp/**", "/private/var/folders/*/*/T/**"]}
      deny: ["git push*", "git reset --hard*", "git clean -*f*",
             "sudo *", su, "su *", "doas *",
             "rm -* /", "rm -* / *", "rm / *", "rm -* //*", 'rm -* /\*', 'rm -* /\* *',
             # The home dir itself, not a project under it (`rm -rf ~/src/x/build`):
             # `~`, `~/`, `~/*`, `~/*/`, `~//`, and its dot entries (`~/.`, `~/.*`),
             # with all under them (`~/.ssh`, `~/.config/x`).
             "rm -* ~", "rm -* ~ *", "rm -* ~/", "rm -* ~/ *", 'rm -* ~/\*', 'rm -* ~/\* *',
             'rm -* ~/\*/*', "rm -* ~//*", "rm -* ~/.*",
             "rm -* $HOME", "rm -* $HOME *", "rm -* $HOME/", "rm -* $HOME/ *",
             'rm -* $HOME/\*', 'rm -* $HOME/\* *',
             'rm -* $HOME/\*/*', "rm -* $HOME//*", "rm -* $HOME/.*",
             "rm -* ${HOME}", "rm -* ${HOME} *", "rm -* ${HOME}/", "rm -* ${HOME}/ *",
             'rm -* ${HOME}/\*', 'rm -* ${HOME}/\* *',
             'rm -* ${HOME}/\*/*', "rm -* ${HOME}//*", "rm -* ${HOME}/.*",
             sh, bash, zsh, dash, ksh,
             "mkfs*", "dd *of=/dev/*", "chmod -R 777 /*", "shutdown*", "reboot*"]
  # Named, not "*": a "*" here would replace the default for every skill
  # it does not name. A name listed here wins over the default for that
  # name, as in helper and build.
  skills:
    permissions: [prompt-writing-and-qa, minimal-headless, minimal-headless-node]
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
