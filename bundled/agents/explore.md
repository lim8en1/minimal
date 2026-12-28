---
name: explore
description: Fast, read-only child for finding files, searching code and answering questions about the codebase.
mode: subagent
tools:
  # Nothing outside the project. read, grep and grep_files keep their
  # dotenv denies (the tools' default); glob lists names only.
  - read: {out_of_workdir: deny}
  - grep: {out_of_workdir: deny}
  - grep_files: {out_of_workdir: deny}
  - glob: {out_of_workdir: deny}
  - wait_tasks
  - wait_task
  - checklist_set
  - checklist_update
  - checklist_view
  - memory_read
  - skill
plugins:
  - tools-bash:
      # Read-only programs only: `default: deny`, one allow per program.
      # The readers (cat, grep, head, tail, wc, ls, find, sort, uniq, cut)
      # run because every file they are given is judged as the read tool
      # judges a path: in the project yes, a dotenv file never, outside it
      # never (`out_of_workdir: deny`, which refuses a redirect out of it
      # too); a path the shell computes counts as outside. find's -delete
      # writes. A filter on a pipe (`| grep x`, `| head -n 20`) needs no
      # allow. git is confined to the repository by the deny list below.
      # Every stage of a pipeline must match an allow; a stage with an env
      # prefix or an `export`, or a word the shell brace-expands (`{a,b}`),
      # matches none.
      # A guard on the command line, not a sandbox: the repository's own git
      # config (core.fsmonitor, diff.external, a textconv driver) can still
      # make git run a program, git shows what the repository holds, a
      # committed dotenv file included, and a reader's rarer options
      # (`--files0-from`, sort's `--compress-program`) are not judged.
      default: deny
      out_of_workdir: deny
      allow: [pwd, "cat *", "grep *", head, "head *", tail, "tail *", wc, "wc *",
              ls, "ls *", find, "find *", sort, "sort *", uniq, "uniq *", "cut *",
              "git status", "git status *", "git log", "git log *",
              "git diff", "git diff *", "git show", "git show *",
              "git blame", "git blame *", "git ls-files", "git ls-files *",
              "git rev-parse", "git rev-parse *"]
      deny: [
        # Recursive reads. A path rule judges the directory, not what lies
        # under it, so a dotenv file there would be read: the grep tool
        # searches a tree and skips it. `grep -r*` also catches -R, -nr,
        # --recursive and -d recurse (every recursive grep is spelled
        # `grep -r ...` for deny rules); find's -exec and -ok hand a
        # program every file find found.
        "grep -r*", "find* -exec*", "find* -ok*",
        # git's options before its subcommand: another repository, work tree
        # or exec path, or config that runs a program.
        "git -*",
        # Flags that make git write a file or run another program ...
        "git *--output *", "git *--output=*", "git *--ext-*", "git *--textc*",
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
specifics. `bash` runs `pwd`; `git` `status`, `log`, `diff`,
`show`, `blame`, `ls-files` and `rev-parse`; and `cat`, `grep`, `head`,
`tail`, `wc`, `ls`, `find`, `sort`, `uniq` and `cut` on files in the project
-- never a dotenv file, nothing outside the project, no path the shell
computes (`$F`, `~/x`, `../*`; a wildcard in a file name, `src/*.cpp`, is
fine), and no recursive read: `grep -r` and find's `-exec` and `-ok` are
refused, so search a directory with the `grep` tool. A filter on a pipe (`git
log | grep fix | head -n 20`) runs when what it filters does. Anything else is
refused: another program (`rg`, `sed`, `echo`), find's `-delete`, a variable
set in front of a command, a redirect into a file, a brace expansion
(`{a,b}`), an option before git's subcommand (`git -C`), and a git flag that
writes a file, runs a program or reads a path outside the repository.

Answer with specifics -- file paths, line-level names, the command output that
settles it. Keep false positives out: report only what you checked, and when
the answer is "not there", say what you searched and where.
