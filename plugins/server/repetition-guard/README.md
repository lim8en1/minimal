# repetition-guard

Cuts off a response that is stuck repeating itself, such as "Let me run. Let me
issue the call. Let me run. ..." for thousands of tokens. Without it, a looping
model streams until `max_tokens` and bills every token, and the turn ends as
if nothing went wrong.

It is a stream guard (`minimal_plugin_register_stream_guards`,
`agent/stream_guard.hpp`). The plugin decides what counts as stuck; core does
the cutting:

- core aborts the request and does not retry it;
- the stored message keeps the text before the loop and one cycle of it, so
  the model does not read the loop back next turn;
- the client gets an error naming this plugin and the repeated block's size;
- the turn ends `STOP_REASON_GUARDED`: `core.stop` `stop_reason: "guarded"`,
  and `minimal -p` exits 3.

Text and thinking are watched separately. A thinking block that is cut loses
its signature and is not replayed to the model.

## Config (`plugins.d/repetition-guard.json`, all live)

| Field | Default | Notes |
| --- | --- | --- |
| `min_repeats` | `8` | how many cycles of one block before the response is cut off (2 to 32) |
| `min_bytes` | `2048` | how many bytes the repetition must cover, however many cycles (at most 65536). This keeps a short rule like `========` or a small refrain from tripping it |
| `max_period_bytes` | `1024` | the longest repeated block looked for (at most 16384) |

The guard needs exact repetition, so prose that merely repeats a phrase never
trips it. For the same reason, a loop that changes a word on each cycle is not
caught; `max_tokens` still bounds it.

A response's text blocks are watched as one stream, but the cut rewrites only
the newest block. If a loop started in an earlier text block (one before a tool
call in the same response), the cycles in that block stay in the stored
message.

## Degrade

Disable the plugin (in `plugins.json`) for a task whose answer legitimately
repeats a long block verbatim. Responses then stream to their end as before.
