# provider-anthropic

The Anthropic Messages API provider, registered under the kind string
`"anthropic"`, which providers.json references via a provider entry's `backend`
field — no core change, no enum to keep in sync.

## What it adds

- **Provider factory**: `backend: "anthropic"` — the Anthropic `/v1/messages`
  API, with prompt-caching support (`cache_ttl` parameter).
- **Model catalog**: under the same kind, `"discover": true` lists
  `GET /v1/models` (paginated). Every model arrives with its context window
  (`max_input_tokens`), its output cap (`max_tokens`) and its `capabilities`,
  so a discover entry needs no per-model config, and each model gets the
  `@effort` variants the API says it accepts.
- **Variant-params provider**: under the same kind, derives the wire shape
  for one `@effort` variant from the model's reported capabilities (see
  ARCHITECTURE.md, "Core vs. plugin surface"):
  - adaptive thinking → `thinking: {type: "adaptive", display: "summarized"}`
    plus `output_config: {effort: <word>}`, an unsupported word stepping
    down to the nearest lower one the model takes;
  - budget-only thinking (Haiku 4.5 and older) → `thinking: {type:
    "enabled", budget_tokens: N}`, refit to each request's `max_tokens`; such
    a model's ladder is the budget rungs (`@low` … `@max`), since it takes no
    effort word;
  - `@none` → no thinking field.
  - A request that forces a tool call (`tool_choice` required or a named tool)
    goes without `thinking`: the API refuses the pair. A `tool_choice: final`
    preset forces only its reminder request and, at a `steps` limit, the
    yank that follows a last round that did not end the turn.
  - Thinking wins over sampling: with thinking on, the API takes
    `temperature` only at 1, `top_p` only from 0.95 to 1, and no `top_k`.
    A request with thinking on leaves any other value of those out, and the
    server log warns once per endpoint and model, naming the keys left out.

  The plugin also reads the ladder itself from the capability report (core
  reads no metadata shape; a model the report says nothing about falls back
  to a metadata catalog's ladder).

  A model discovery never saw is treated as current (adaptive), and the
  server says once how to declare otherwise. A static (`discover: false`)
  entry declares its thinking instead:

  ```json
  "models": { "claude-haiku-4-5": { "thinking": "budget", "variants": ["high"] } }
  ```

  `"thinking"`: `"adaptive"` | `"budget"` | `"none"` — the plugin's entry
  translator turns it into the capability report discovery would have
  stored (the entry's `metadata`), so its variants get the right shape.
- **Token counter** `anthropic`: the API's own count of a request,
  `POST /v1/messages/count_tokens`, over the body the chat path would send
  (the same serializer, without `max_tokens`, `stream` and the sampling
  parameters). Opt-in: name it as the entry's or a model's `token_counter`
  (docs/CONFIGURATION.md, `tokens.*`). A whole-request count -- a call,
  free and rate-limited apart from messages -- so core asks it only with no
  report to anchor the size to, or near the compaction trigger or the
  window. It counts only for an `anthropic` entry: on another backend it is
  a startup warning and hands the count to the next counter.

  ```json
  "anthropic": { "backend": "anthropic", "url": "https://api.anthropic.com",
                 "api_key": "secret:anthropic", "discover": true,
                 "token_counter": "anthropic" }
  ```

## Configuration

The plugin itself has no config; it is configured through the provider entries
in providers.json (see `bundled/providers.example.json`):

```json
{
  "providers": {
    "anthropic": {
      "backend": "anthropic",
      "url": "https://api.anthropic.com",
      "api_key": "secret:anthropic",
      "discover": true,
      "parameters": { "cache_ttl": "5m" }
    }
  }
}
```

That is the whole entry: every model the key can use appears in `/model`
(`anthropic/claude-opus-5-5`, `anthropic/claude-opus-5-5@high`, ...). Static
`models` still work beside it, and their missing window or cap is filled from
the listing.

| Field | Meaning |
| --- | --- |
| `url` | WITHOUT a `/v1` suffix (unlike provider-openai's convention): the canonical value is `https://api.anthropic.com`, and the provider appends `/v1/messages` itself. |
| `api_key` | A key reference: `"secret:NAME"` (stored with `/secret set`, read per request — no restart), `"env:NAME"` (read at startup; unset is an error), or a literal. See docs/CONFIGURATION.md § Secrets. |
| `discover` | `true` = list `/v1/models` for every model's window, output cap and effort ladder. |
| `max_tokens` | The API requires one on every request. With `discover` it comes from the listing; otherwise set it at provider or model level, or every request fails. |
| `parameters.cache_ttl` | `"5m"` (the default; omit it) or `"1h"`, applied to both breakpoints (system and conversation tail) — see ARCHITECTURE.md's prompt-caching notes on when the 1h write premium pays for itself. |
| `parameters.session_id` | Default on: the harness session id rides every request as the `x-session-id` header (OpenRouter's sticky-routing key; the real Anthropic API ignores custom headers and rejects unknown body fields, so the header is the only safe channel). `false` opts out; a string value passes through on the body verbatim as a static routing key. |
| `models.<key>` | The KEY is sent on the wire verbatim as the request's `model` field — it must be the backend's real model id, not your own label. |

## Notes

- Thinking replay: a `thinking` block's signature and a `redacted_thinking`
  block's data blob are kept in the block's opaque `provider_data`, as a JSON
  object of the wire field (`{"signature": "..."}` or `{"data": "..."}`;
  `anthropic_thinking.hpp`). Core stores it and never interprets it. The request
  builder sends a block back only when it has one of the two and the block's
  `producer` is the request's model. A block with no producer (stored before
  blocks were stamped) cannot show it is this model's and is not sent, nor is
  an unsigned block or one a stream guard edited (which clears `producer` and
  `provider_data`); all of them stay in the transcript. Sessions stored
  before schema v15 kept these as named fields; the store migrates them to
  this shape once, leaving `producer` as it was -- so a block from before
  blocks were stamped stays unsent. The API needs only the thinking of a tool
  loop in progress, which is always stamped, so such a session resumes
  without its older reasoning rather than being refused.
- Errors: an `error.type` in the body classifies the failure (an
  `overloaded_error` retries, an `invalid_request_error` does not; a 404, or
  a `not_found_error` on a status that is final anyway, is a
  model-unavailable error, not retried). Below
  HTTP, the rule is provider-openai's: a dropped connection, interrupted TLS
  handshake or timeout retries; a TLS certificate that fails verification or
  a request refused on this side (a malformed URL or header, a response past
  its cap) fails the turn at once, saying it was not retried.
- Thread-safety contract: same as provider-openai — instances are shared
  across concurrent sessions, so the implementation holds no mutable state
  across calls.
