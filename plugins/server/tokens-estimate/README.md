# tokens-estimate

The token counter `estimate`: a request's size as its serialized bytes over a
fixed ratio. It is what settings.json `tokens.counter` names out of the box,
so a model counts with it unless its providers.json entry or model names a
counter of its own (`token_counter`).

It is a guess, not a tokenizer. English prose runs near 4 bytes a token; code,
JSON and non-Latin scripts run denser (2 to 3), so the guess undercounts them.
A backend with a count of its own is better served by its provider plugin's
counter.

What it counts: the system prompt, each tool definition (name, description and
schema, sized as compact JSON), and each message's text, thinking (and the
provider data sent back with it), tool inputs and results. Counts are
additive: core counts each message once and keeps the figure.

The plugin registers through `minimal_plugin_register_token_counters`
(`minimal/llm/token_counter.hpp`); core does the rest -- when a size is
needed, the fallback to the next counter, what happens with none
(docs/CONFIGURATION.md `tokens.*`).

## Config (`plugins.d/tokens-estimate.json`, read at startup)

| Field | Default | Notes |
| --- | --- | --- |
| `bytes_per_token` | `4` | the bytes counted as one token (1 to 16). Lower counts more tokens for the same request: `3` suits a code-heavy workload |

Read at startup only: a session keeps the counts it took, and a ratio changed
under it would mix two bases in one figure.

## Disabled

A model with no counter of its own is sized only by what its backend reports
after each request: auto-compaction waits for a report, the output cap is sent
as configured, and a round the backend reports no usage for stays at zero.
settings.json still naming `estimate` is a startup warning; set
`tokens.counter` to `""` (or to another counter) to say so on purpose.
