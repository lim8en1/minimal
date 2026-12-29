# repetition-guard

Stops a model that is stuck repeating itself. That happens in two ways:

- **In a response:** a model writes "Let me run. Let me issue the call. Let me
  run. ..." for thousands of tokens. Without this plugin it streams until
  `max_tokens` and bills every token, and the turn ends as if nothing went
  wrong.
- **Across tool rounds:** the model makes the same tool call and gets the same
  result, round after round. Each response is short and looks fine, but every
  round is a full provider request. Without this plugin only a `steps` ceiling
  or a wall clock ends it.

The plugin registers a stream guard (`minimal_plugin_register_stream_guards`,
`agent/stream_guard.hpp`) and a round guard
(`minimal_plugin_register_round_guards`, `agent/round_guard.hpp`). The plugin
decides what counts as stuck; core does the stopping:

- no retry and no further provider call;
- a response that was cut off is stored with the text before the loop and one
  cycle of it, so the model does not read the loop back next turn. A tool
  round that tripped is stored as usual, results included;
- the client gets an error naming this plugin and what repeated;
- the turn ends `STOP_REASON_GUARDED`: `core.stop` `stop_reason: "guarded"`,
  and `minimal run` exits 8;
- the stop carries a stable code (docs/CONFIGURATION.md "Plugin stop codes"):
  `repeated_response` for a response cut off, `repeated_round` for rounds
  repeating the same calls and results. `minimal run` prints
  `[stopped repetition-guard.<code>]` on stderr, and jsonl's `error` and
  `turn_completed` lines carry `"stop_code": "repetition-guard.<code>"`.

Text and thinking are watched separately. A thinking block that is cut loses
its producer and its provider's record of it (a signature, say), so it is not
replayed to the model.

## Config (`plugins.d/repetition-guard.json`, all live)

| Field | Default | Notes |
| --- | --- | --- |
| `min_repeats` | `8` | how many cycles of one block before the response is cut off (2 to 32) |
| `min_bytes` | `2048` | how many bytes the repetition must cover, however many cycles (at most 65536). This keeps a short rule like `========` or a small refrain from tripping it |
| `max_period_bytes` | `1024` | the longest repeated block looked for (at most 16384) |
| `min_repeated_rounds` | `10` | how many tool rounds in a row making the same calls with the same results stop the turn (at least 2) |
| `min_repeated_failed_rounds` | `4` | the same, for rounds in which every result is an error, and the same error each time (at least 2) |

The stream guard needs exact repetition, so prose that merely repeats a phrase
never trips it. For the same reason, a loop that changes a word on each cycle
is not caught; `max_tokens` still bounds it.

The round guard compares whole rounds: every call's name and input, and every
result's text and error flag. The order of parallel calls doesn't matter, and
neither does a call's own id where a cut-off result names its saved full
output. The round thresholds a reconfigure sets apply from the next turn.
Polling that sees any change in its output never trips it, and neither does a
loop whose results differ each time (a timestamp in the output, say); `steps`
still bounds that.

A response's text blocks are watched as one stream, but the cut rewrites only
the newest block. If a loop started in an earlier text block (one before a tool
call in the same response), the cycles in that block stay in the stored
message.

## Degrade

Disable the plugin (in `plugins.json`) for a task whose answer legitimately
repeats a long block verbatim. Raise `min_repeated_rounds` for a task that
polls something which may stay unchanged for a long time. Responses then
stream to their end, and tool rounds run until the turn ends on its own.
