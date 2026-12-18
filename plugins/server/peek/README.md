# peek

Watch a session someone else runs -- a `minimal -p` in another shell, a TUI
tab -- from a shell, without taking part.

```sh
minimal plugin subscribe peek watch '{"session_id": "<id>"}'                    # JSON, this turn
minimal plugin subscribe peek watch '{"session_id": "<id>", "format": "text"}'  # the words
minimal plugin subscribe peek watch '{"session_id": "<id>", "follow": true}'    # until it ends
```

- **`session_id`** (required): a live session's id (`minimal --list-sessions`,
  or the `session_created` line of `-p --output-format jsonl`).
- **`follow`** (default `false`): keep watching until the session ends instead
  of stopping at the end of its next turn.
- **`format`** (default `"json"`): `"json"` prints each event as one JSON object
  -- the wire `ServerEvent` in protobuf's JSON encoding, proto field names
  (`{"stream_event": {"text_delta": {"text": "..."}}}`); `"text"` prints the
  assistant's words in whole lines, with a bracketed note for a late join, a
  subagent or an error.

The first event says the watch joined mid-run (`resync_required`,
`late_attach`): earlier output is in the transcript. A watch is read-only -- it
starts no turn, answers no prompt, cancels nothing, and does not keep the
session alive; Ctrl-C only drops it. A session that is not running is refused
with the reason. There is no `call`: every method is a subscription.

Reads core's `core.session_events`. Ships enabled; disabled, nothing watches.

## Configuration

None.
