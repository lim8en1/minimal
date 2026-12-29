# peek

Watch a session someone else runs -- a `minimal run` in another shell, a TUI
tab -- from a shell, without taking part.

```sh
minimal plugin subscribe peek watch '{"session_id": "<id>"}'                    # JSON, this turn
minimal plugin subscribe peek watch '{"session_id": "<id>", "format": "text"}'  # the words
minimal plugin subscribe peek watch '{"session_id": "<id>", "follow": true}'    # until it ends
```

- **`session_id`** (required): a live session's id (`minimal sessions list`,
  or the `session_created` line of `minimal run --output-format jsonl`).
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
session alive; Ctrl-C only drops it. A session that is not running -- one
already ending included -- is refused as not running, and an unknown key is
refused naming it. There is no `call`: every method is a subscription.

The transcript so far is session-export's: here its newest 30 messages, as
plain text, one line per tool call (see its README):

```sh
minimal plugin call session-export export \
  '{"session_id": "<id>", "format": "text", "tools": "brief", "last": 30}'
```

`minimal plugin subscribe` exits 0 when the watch ends normally and 1 when it is
refused; the watched turn's outcome is in the stream, not the exit code. A
script reads it from the `turn_completed` event:

```sh
minimal plugin subscribe peek watch '{"session_id": "<id>"}' \
  | jq -e 'select(.turn_completed) | .turn_completed.stop_reason == "STOP_REASON_END_TURN"'
```

`minimal watch <id>` is the client's own read-only follow (an observer
attach, text or jsonl, until the session ends; the top-level README and
`minimal watch --help`). peek is the plugin-channel form, for a caller
that speaks `minimal plugin` or the plugin RPC: by default the wire events as
JSON and a watch that stops at the end of the next turn (`format` and
`follow` above change both).

Reads core's `core.session_events`. Ships enabled; disabled, nothing watches.

## Configuration

None.
