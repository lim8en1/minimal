# tools-search

Search tools: `grep`, `grep_files` and `glob`. Bundled and enabled by default — searching a
tree through `bash` round-trips results through the context window with no
structure and no ignore rules; a dedicated search tool is the token-efficiency
point of the harness.

## What it adds

- **Tools**: `grep` (the matching lines, with optional context) and
  `grep_files` (the files that match, `path:N` each with N its matching
  lines), both RE2, linear time — a pathological model-authored pattern
  cannot wedge the session worker; `glob` (full tree listing, bounded the
  same way). Two grep tools, not one with an output mode: the context fields
  apply to lines only, and `head_limit`/`offset` count one unit per tool —
  output lines for `grep` (matching and context lines; a page may end inside
  a block and the next one goes on from there), files for `grep_files`.
- **Glob patterns anchor as in gitignore**, in `glob`'s `pattern` and the
  grep tools' `glob` alike: without `/` a pattern matches names at any depth
  (`*.md` is every .md file); with `/` it is anchored at the search root,
  and a leading `./` only anchors (`./*.md` is the top level). A trailing
  `/` names directories and does not anchor: `glob` lists only directories
  (`src/` is every directory named src), and the grep tools' `glob` takes
  the files under them (`build/`).
- **Paths are project-root-relative** whatever the `path` argument searched
  (absolute and canonical when `path` is outside the project, so the spelling
  can differ from the `path` given): read/write/edit resolve
  against the project root, so a returned path is a literal tool argument
  rather than one the model must re-anchor. The walker
  itself keeps matching gitignore rules and glob patterns against
  walk-root-relative paths; the prefix joins at emission only.
- Path safety is centralized in ToolExecutor, exactly as for tools-fs.
- The grep timeout bounds the directory WALK; RE2 already guarantees the
  regex itself cannot hang. Partial results are reported on expiry.
- `.gitignore` files are honored from the project root down, also when `path`
  names a subdirectory: an ancestor's rules keep their anchoring (a root
  `/build` does not ignore `src/build`). A `path` that is itself inside an
  ignored directory is searched as asked; its own `.gitignore` still applies.
  `.git`/`.hg` are skipped below the search root, so a `path` naming one is
  searched as asked too.
- Permission path rules apply to every file a walk reaches, not only to the
  `path` argument (core supplies `ToolContext::path_permitted`). A file the
  rules deny, or would ask about, is withheld and counted in the footer; the
  default dotenv deny reaches walked `.env` files the same way. Files too large
  for `grep.max_file_bytes` are skipped whole, never searched as a truncated
  prefix.
- `grep` prints `--` between separate blocks only when it shows context, as
  ripgrep does.
- A walk never follows a symlink it meets, and a file (or `.gitignore`) is
  opened without following one in its last component. A directory above it
  that another process swaps for a symlink while the walk runs is followed:
  the same window `read` has between resolving a path and opening it.
- `glob` walks the whole tree (within its timeout) and returns the newest
  matches (files and directories alike, by their own mtime) with the total
  match count; `glob.max_results` caps the rows returned, not
  the walk. A walk that timed out or was cancelled reports the total as
  "at least" and its newest are the newest of what it saw; entries it could
  not read, skipped by a walk cap, or withheld by permission rules are
  counted in their own notes. `glob` has no offset: past the cap, the footer tells the model to
  narrow the pattern or path instead. A literal pattern (no metacharacters)
  descends only the directories on the way to the path it names, under the
  same ignore, `.git`/`.hg`, symlink and permission rules as any other walk.

## Permissions

All three take path patterns (matched against the canonical absolute path)
and an `out_of_workdir` rule. The rules also apply to every file a walk
reaches: a file a pattern treats more strictly than the call is withheld
(see above).

| Key | Default |
|---|---|
| `default` | -- (each tool's own) |
| `allow` / `ask` / `deny` | glob lists; `grep` and `grep_files` deny `**/.env`, `**/.env.*` |
| `out_of_workdir` | `ask` -- a mode, or `{default, allow, ask, deny}` with absolute-path globs |
| `grep` | `allow` |
| `grep_files` | `allow` |
| `glob` | `allow`; no dotenv deny, since it lists names and reads no content |

All three only read: under a read root another plugin registers (the skills
and memory directories) the `out_of_workdir` default does not apply, the
patterns do (docs/CONFIGURATION.md).

A preset (or `plugins.d`) that sets `deny` replaces the dotenv default whole. Plugin-level keys
apply to every tool; `grep: {...}`, `grep_files: {...}`, `glob: {...}` set one.

Set per
preset (`plugins: {tools-search: {permissions: {...}}}`, a rule for one tool
under its name: `permissions: {grep: {...}}`).
Defaults: [permission.hpp](permission.hpp), which `plugins.d/tools-search.json` `"permissions"` can redefine (rarely needed); the slice shape:
[docs/CONFIGURATION.md](../../../docs/CONFIGURATION.md#permissions).

## Configuration

The plugin's own file, `plugins.d/<name>.json` (one per plugin, beside `plugins.json`), one sub-object
per tool. Every field is optional; a non-positive value is a config error.

`plugins.d/tools-search.json`:

```json
{
  "grep": {
    "default_head_limit": 250,
    "max_results": 1000,
    "max_file_bytes": 1048576,
    "timeout_ms": 10000,
    "max_context_lines": 10,
    "max_line_length": 2000
  },
  "glob": {
    "default_limit": 200,
    "max_results": 2000,
    "timeout_ms": 10000
  }
}
```

| Key | Default | Meaning |
| --- | --- | --- |
| `grep.default_head_limit` | `250` | Output lines (`grep`) or files (`grep_files`) the model gets when it supplies no `head_limit`. |
| `grep.max_results` | `1000` | Absolute ceiling on the lines or files one call returns. |
| `grep.max_file_bytes` | `1048576` (1 MiB) | Files larger than this are skipped (whole, and disclosed). |
| `grep.timeout_ms` | `10000` | Hard wall-clock bound on one invocation. |
| `grep.max_context_lines` | `10` | Ceiling on context lines per side of a match (a larger `context_before`/`context_after` is clipped and disclosed). |
| `grep.max_line_length` | `2000` | Per-line truncation length. |
| `glob.default_limit` | `200` | Result count the model sees when it supplies no limit. |
| `glob.max_results` | `2000` | Ceiling on paths one call returns (a larger `head_limit` is clipped and disclosed); the walk itself and the total are not capped. |
| `glob.timeout_ms` | `10000` | Hard wall-clock bound on one invocation. |
