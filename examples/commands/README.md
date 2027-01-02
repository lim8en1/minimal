# Example `/`-commands (for `commands-md`)

Markdown-defined `/`-commands: each `commands/*.md` file becomes a
`/command`. These files are **templates to copy** — this directory is not a
discovery path, so nothing here is loaded as-is.

To use one, copy it into a discovery directory (a global copy needs a server
restart; a project-local one is picked up as it is):

```sh
mkdir -p .minimal/commands
cp greet.md .minimal/commands/           # project-local: untrusted — an
                                         # invocation that runs a source or
                                         # borrows agent:/model: confirms first
# or, trusted, no per-run prompt:
cp greet.md ~/.config/minimal/commands/  # ($XDG_CONFIG_HOME/minimal if set)
```

Files (walked through step by step in
[docs/COMMANDS_HOWTO.md](../../docs/COMMANDS_HOWTO.md)):

| File | Demonstrates |
|---|---|
| `greet.md` | Minimal command: a body template (`{{ name }}`) + required/optional args, no sources |
| `branch-review.md` | `run:` argv sources, each entry a template; an entry left out when its optional is not given, `output_cap: fail` |
| `release-notes.md` | A shell pipeline as a source (`run: ["/bin/sh", "-c", ...]`), a required argument |
| `prompt-from-script.md` | No-body mode: a script whose stdout IS the whole prompt, `output_cap: confirm` |
| `agent-override.md` | Per-turn `agent:`/`model:` overrides: the borrowed preset/model run one turn, the session's sticky choices untouched |
| `extract-total.md` | A JSON body with `{{ json.doc }}` feeding a node preset (`examples/agents/node-extract.md`); headless: `minimal run "/extract-total invoice.txt" --output-format result` |

Notes:

- Frontmatter must be the first line of the file, and **everything after it
  is prompt body**: a template, where `{# ... #}` is a comment (a YAML `#`
  comment inside the frontmatter is fine too). (The
  `run:` examples assume a git repository; `release-notes.md` assumes
  tags exist, since `git describe --tags` fails without one.)
- `prompt-from-script.md` invokes `./scripts/compose-review-prompt.sh` from
  the session's project root — point it at any script that prints a
  prompt to stdout.
