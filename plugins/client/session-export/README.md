# session-export

`/export` saves the focused session's transcript to a file.

## What it provides

- **`/export`** opens the **export session** modal:
  - **File:** defaults to `minimal-<session id>-<YYYYmmdd-HHMMSS>.md` in the
    directory the client was started from. A relative path lands there too,
    and `~/` means your home directory. A `.txt` extension writes plain text;
    anything else writes markdown. An existing file is only replaced on a
    second Enter.
  - **Export thinking** (off by default; reasoning the model's platform
    kept but showed no text of reads `(redacted)`) and **export tool calls**
    (on by default). Turning tool calls off also drops their results, and a turn that
    had nothing else in it disappears with them. **One line per call** (off by
    default; shown while tool calls are on) writes each call as the chat's
    collapsed row reads -- `✓ bash $ make test  4.2s`, `✓ edit src/a.cpp  +2
    -1`, `✗` for a failed one, `○` for one with no result yet -- instead of its
    input and output. The line stands at the call, so a turn of tool results
    alone disappears; a subagent's report is kept whole. A result whose call
    is not in the export (`last` began after it) is named by its tool when
    the result says it, else `(call outside the export)`.
  - **Start from:** the first message, or any compaction. The compaction row
    shows its time, whether it was `auto` or `manual`, how many messages it
    folded, and the start of its summary. Starting there writes that summary,
    then every message after the ones it replaced.
- Enter exports. The outcome (the path and message count, or why it failed)
  shows in the modal; once the file is written, any key closes it (a failure
  stays, to fix the path and retry). A path longer than its field shows `…`
  where it is cut off.

`/export` opens at once, even while a turn runs.

## From a shell

```sh
minimal plugin call session-export export '{"session_id": "…"}' > session.md
minimal plugin call session-export export \
  '{"session_id": "…", "format": "text", "tools": "brief", "last": 50}' | grep '✗'
```

The same document, printed: the redirect is the file. The arguments:

| Field | Default | |
|---|---|---|
| `session_id` | required | the session to export |
| `format` | `"markdown"` | or `"text"`: the same layout, no markdown |
| `include_thinking` | `false` | the modal's **export thinking** |
| `tools` | `"full"` | `"brief"`: one line per call (the modal's **one line per call**); `"none"`: no tool calls or results |
| `from_compaction` | `false` | `true` starts at the latest compaction: its summary, then what followed. A session with none exports from the start. With `last`, only a compaction among the messages read counts: an older one leaves the export starting at the first message read |
| `last` | all | only the newest N messages, and only those are read from the server: a session's tail costs the tail, not the session. A tool result is a message of its own. The title line says when earlier messages were left out |

A missing, wrong or unknown argument, or a session the server cannot read (a
run record whose transcript retention purged among them), is refused
with the reason on stderr and exit 1. The call runs in the `minimal` process
(a client plugin's method; docs/PLUGINS.md, "Calling a plugin from a shell"),
over the server it starts if none runs.

## Data path

When the modal opens, the plugin's own worker reads the whole session through
`ClientApi::GetMessages`, newest page first, along with the compactions each
page carries. The file is rendered and written on that same worker, atomically
(`common::write_file`), so the UI thread never waits on the server or the disk.
If a page fails, the modal says so; reopening `/export` retries.

`/clear` is not offered as a start point. It leaves no record in the
transcript, so there is nothing for a plugin to read.
