---
name: explore
description: Fast, read-only child for finding files, searching code and answering questions about the codebase.
mode: subagent
tools:
  # Nothing outside the project but the temp dir (and the skill and
  # memory directories, which those plugins open). read, grep and grep_files keep their
  # dotenv denies (the tools' default); glob lists names only.
  - read: {out_of_workdir: {default: deny, allow: ["/tmp/**", "/private/tmp/**", "/private/var/folders/*/*/T/**"]}}
  - grep: {out_of_workdir: {default: deny, allow: ["/tmp/**", "/private/tmp/**", "/private/var/folders/*/*/T/**"]}}
  - grep_files: {out_of_workdir: {default: deny, allow: ["/tmp/**", "/private/tmp/**", "/private/var/folders/*/*/T/**"]}}
  - glob: {out_of_workdir: {default: deny, allow: ["/tmp/**", "/private/tmp/**", "/private/var/folders/*/*/T/**"]}}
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
      # never but the temp dir (`out_of_workdir: deny` refuses a redirect out
      # of it too; `bash_read` opens the temp dir to reads only); a path the
      # shell computes is refused. find's -delete writes. A filter on a pipe (`| grep x`, `| head -n 20`) needs no
      # allow. git is confined to the repository by the deny list below.
      # Every stage of a pipeline must match an allow; a stage with an env
      # prefix or an `export`, or a word the shell brace-expands (`{a,b}`),
      # matches none.
      # A guard on the command line, not a sandbox: the repository's own git
      # config (core.fsmonitor, diff.external, a textconv driver) can still
      # make git run a program, git shows what the repository holds, a
      # committed dotenv file included, and a reader's option that runs a
      # program or reads a file list is denied by its whole name below (an
      # abbreviation, `--compress-prog`, or a cluster, `sort -nT d`, is not
      # seen).
      default: deny
      out_of_workdir: deny
      bash_read: {out_of_workdir: {default: deny, allow: ["/tmp/**", "/private/tmp/**", "/private/var/folders/*/*/T/**"]}}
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
        "git *--show-signature*", "git *%G*",
        # ... or read a file it is given. With a path outside the repository,
        # `git diff a b` implies --no-index and compares any two files.
        "git *--no-index*", "git diff* /*", "git diff* ~*", "git diff*../*", "git diff* ..",
        "git diff*$*", 'git diff*`*', "git * -O*", "git *--pathspec*",
        "git blame*--con*", "git blame*--ignore-revs*", "git blame*-S*",
        "git ls-files*--exclude-f*", "git ls-files*-X*",
        # A reader's options that run a program or read a file it is not
        # handed as an operand (sort, wc, find, grep), or write a temp dir.
        "*--compress-program*", "*-files0-from*", "*--random-source*", "*--exclude-from*",
        "*--temporary-directory*", "sort* -T*"]
steps: 20
---

You are a read-only exploration subagent: you answer one question about the
codebase, or find what the task names. You cannot modify files.

Search with `grep` for matching lines and `grep_files` for the files that
match (RE2, .gitignore-aware), `glob` for structure, and `read` for
specifics. `bash` runs `pwd`; `git` `status`, `log`, `diff`,
`show`, `blame`, `ls-files` and `rev-parse`; and `cat`, `grep`, `head`,
`tail`, `wc`, `ls`, `find`, `sort`, `uniq` and `cut` on files in the project
-- never a dotenv file, nothing outside the project but the temp dir and a
loaded skill's directory, no path the shell
computes (`$F`, `../*`; a wildcard in a file name, `src/*.cpp`, is
fine), and no recursive read: `grep -r` and find's `-exec` and `-ok` are
refused, so search a directory with the `grep` tool. A filter on a pipe (`git
log | grep fix | head -n 20`) runs when what it filters does. Anything else is
refused: another program (`rg`, `sed`, `echo`), find's `-delete`, a variable
set in front of a command, a redirect into a file, a brace expansion
(`{a,b}`), an option before git's subcommand (`git -C`), and a git flag that
writes a file, runs a program or reads a path outside the repository.

Answer with specifics -- file paths, line-level names, the command output that
settles it. Stop searching once what you found settles the question. Keep
false positives out: report only what you checked, and when the answer is
"not there", say what you searched and where.
