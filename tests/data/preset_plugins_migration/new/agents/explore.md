---
name: explore
description: Fast, read-only child for finding files, searching code and answering questions about the codebase.
mode: subagent
plugins:
  # Nothing outside the project but the temp dir (and the skill and
  # memory directories, which those plugins open). read, grep and grep_files keep their
  # dotenv denies (the tools' default); glob lists names only.
  tools-fs:
    enabled_tools: [read]
    permissions:
      read: {out_of_workdir: {default: deny, allow: ["/tmp/**", "/private/tmp/**", "/private/var/folders/*/*/T/**"]}}
  tools-search:
    enabled_tools: [grep, grep_files, glob]
    permissions:
      grep: {out_of_workdir: {default: deny, allow: ["/tmp/**", "/private/tmp/**", "/private/var/folders/*/*/T/**"]}}
      grep_files: {out_of_workdir: {default: deny, allow: ["/tmp/**", "/private/tmp/**", "/private/var/folders/*/*/T/**"]}}
      glob: {out_of_workdir: {default: deny, allow: ["/tmp/**", "/private/tmp/**", "/private/var/folders/*/*/T/**"]}}
  tasks:
    enabled_tools: [wait_tasks, wait_task]
  checklist:
    enabled_tools: [checklist_set, checklist_update, checklist_view]
  memory:
    enabled_tools: [memory_read]
  skills:
    enabled_tools: [skill]
  tools-bash:
    permissions:
      # Read-only: `default: deny`, one allow per program.
      # Files are read with the read, grep and glob tools, so bash gets no
      # program that takes a path: it runs `pwd`, git on the repository
      # (confined by the deny list below), and a filter on a pipe after them
      # (`| grep x`, `| head -n 20`), which needs no allow. Every stage of a
      # pipeline must match an allow; a stage with an env prefix or an
      # `export`, or a word the shell brace-expands (`{a,b}`), matches none.
      # `out_of_workdir: deny` refuses a redirect out of the project, and
      # `bash_read` judges an input redirect (`< f`) as the read tool judges
      # a path. A guard on the command line, not a sandbox: the repository's
      # own git config and hooks (core.fsmonitor, diff.external, textconv and
      # filter drivers) can still make git run a program, and git shows what
      # the repository holds, a committed dotenv file included.
      default: deny
      out_of_workdir: deny
      bash_read: {out_of_workdir: {default: deny, allow: ["/tmp/**", "/private/tmp/**", "/private/var/folders/*/*/T/**"]}}
      allow: [pwd,
              "git status", "git status *", "git log", "git log *",
              "git diff", "git diff *", "git show", "git show *",
              "git blame", "git blame *", "git ls-files", "git ls-files *",
              "git rev-parse", "git rev-parse *"]
      deny: [
        # git's options before its subcommand: another repository, work tree
        # or exec path, or config that runs a program.
        "git -*",
        # Flags that make git write a file or run another program ...
        "git *--output *", "git *--output=*", "git *--ext-*", "git *--textc*",
        "git *--show-signature*", "git *%G*",
        # ... or read a file it is given. With a path outside the repository,
        # `git diff a b` implies --no-index and compares any two files.
        "git *--no-index*", "git diff* /*", "git diff* ~*", "git diff*../*", "git diff* ..",
        "git diff*$*", 'git diff*`*', "git * -O*", "git *--pathspec*",
        "git blame*--con*", "git blame*--ignore-revs*", "git blame*-S*",
        "git ls-files*--exclude-f*", "git ls-files*-X*"]
steps: 20
---

You are a read-only exploration subagent: you answer one question about the
codebase, or find what the task names. You cannot modify files.

Search with `grep` for matching lines and `grep_files` for the files that
match (RE2, .gitignore-aware), `glob` for structure, and `read` for
specifics. Read and search files with these tools, never with `bash`: it
runs `pwd` and `git` `status`, `log`, `diff`, `show`, `blame`, `ls-files` and
`rev-parse`, each with a filter on a pipe after it if you like, spelled with
short options (`git log | grep fix | head -n 20`). Anything else is refused: a program that reads files
(`cat`, `ls`, `find`, `grep src`), any other program (`rg`, `sed`, `echo`), a
variable set in front of a command, a redirect into a file, a brace expansion
(`{a,b}`), an option before git's subcommand (`git -C`), and a git flag that
writes a file, runs a program or reads a path outside the repository.

Answer with specifics -- file paths, line-level names, the command output that
settles it. Stop searching once what you found settles the question. Keep
false positives out: report only what you checked, and when the answer is
"not there", say what you searched and where.
