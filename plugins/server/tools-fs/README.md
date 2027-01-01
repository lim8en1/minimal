# tools-fs

File tools: `read`, `write`, `edit`. Bundled and enabled by default — losing them
leaves a useless harness, not a degraded one. Uses exactly the seams a
third-party plugin uses; the tools are not structurally privileged.

## What it adds

- **Tools**: `read`, `write`, `edit`.
- Path safety is centralized: the tools declare path-confinement support and
  ToolExecutor classifies out-of-workdir access, so the rule cannot drift per tool.
- `read` windows are clamped to a hard ceiling (the result footer says when the ceiling cut lines off);
  `limit: 0` means the ceiling, not "the whole file".
- Each tool does one operation with one fixed schema: `read` reads a window,
  `write` creates or overwrites a whole file, `edit` replaces `old_str` with
  `new_str` (`replace_all` for every occurrence; an insert is a replace
  anchored on the neighbouring text). Unknown, missing and mistyped
  arguments are all named in one error.
- `write` creates missing parent directories, only where the permission
  check judged the file to be (the confined path: in the project, or at an
  outside path the operator approved). Its permission prompt says
  "overwrites" for an existing file, "creates" for a new one, and "creates
  or overwrites" when it cannot tell which.
- In a file whose every line ends in CRLF, `edit` writes CRLF (the model
  writes LF and never sees the `\r`), and an LF `old_str` that only matches
  once translated to CRLF is replaced as such. LF and mixed files are edited
  byte-exact.
- A file that grows past `edit.max_editable_file_bytes` while being read is
  refused whole, never edited as a truncated prefix.
- `edit` reads the file, replaces and writes it back in one call, matching
  `old_str` against the file as it is then, not as the model last read it.
  A change another process makes to the file during that call is lost (the
  last writer wins); the write is a rename, so the file is never left
  half-written.

## Configuration

The plugin's own file, `plugins.d/<name>.json` (one per plugin, beside `plugins.json`), one sub-object per
tool. Every field is optional; missing values keep the defaults, and an absent
or partial config object is normal rather than an error.

`plugins.d/tools-fs.json`:

```json
{
  "read": {
    "default_limit_lines": 2000,
    "max_line_length": 2000,
    "max_lines": 2000,
    "max_bytes": 65536
  },
  "edit": {
    "max_editable_file_bytes": 5242880
  }
}
```

| Key | Default | Meaning |
| --- | --- | --- |
| `read.default_limit_lines` | `2000` | Window size the model sees when it supplies no `limit` (capped at `read.max_lines`). |
| `read.max_line_length` | `2000` | Per-line truncation length. |
| `read.max_lines` | `2000` | The hard ceiling on any read window, whatever the model asked for. Bounds memory proportionally to the configured limit, not the file size. |
| `read.max_bytes` | `65536` (64 KiB) | Bytes one read returns at most, whatever the line limits allow (2000 lines of 2000 characters is ~4 MB). Stops at a whole line — at least one — and the footer gives the offset to continue. |
| `edit.max_editable_file_bytes` | `5242880` (5 MiB) | Worst-case memory bound for `write`/`edit`, which must hold the whole file to rewrite it; it bounds the file `write`/`edit` write, and `edit` also refuses an existing file over it. Past this the model is told to use a different approach. |

A non-positive value, or a `read.default_limit_lines` above `read.max_lines`,
is a config error that fails the plugin's load rather than silently
producing empty or always-clipped windows.

## Permissions

Each tool's rule takes path patterns, matched against the call's canonical
absolute path (so `**/.env` matches wherever the file is), and an
`out_of_workdir` rule for paths that resolve outside the project:

| Key | Default |
|---|---|
| `default` | -- (each tool's own) |
| `allow` / `ask` / `deny` | glob lists; `deny: ["**/.env", "**/.env.*"]` on every tool |
| `out_of_workdir` | `ask` -- a mode, or `{default, allow, ask, deny}` with absolute-path globs |
| `read` | `allow` |
| `write` | `ask` |
| `edit` | `ask` |

A key a preset sets replaces the default's value whole: a `deny` list of
your own replaces the dotenv default, so repeat those globs if you still want
them. `out_of_workdir` is folded over the tool's rule, never in place of it --
`out_of_workdir: allow` does not make a `write: deny` writable outside the
project. `read` only reads: under a read root another plugin registers (the
skills and memory directories) its `out_of_workdir` default does not apply,
its patterns do (docs/CONFIGURATION.md). Plugin-level keys apply to all three tools; `read: {...}`,
`write: {...}`, `edit: {...}` set one.

Set per
preset (`plugins: {tools-fs: {permissions: {...}}}`, or for one tool
`tools-fs: {permissions: {write: allow}}`). Defaults:
[permission.hpp](permission.hpp), which `plugins.d/tools-fs.json` `"permissions"` can redefine (rarely needed); the slice shape: [docs/CONFIGURATION.md](../../../docs/CONFIGURATION.md#permissions).
