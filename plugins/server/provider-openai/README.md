# provider-openai

The OpenAI chat-completions provider, registered under the kind string
`"openai"`, which providers.json references via a provider entry's `backend`
field. The registry is string-keyed precisely so a plugin can add a kind core
has never heard of.

## What it adds

- **Provider factory**: `backend: "openai"` — the OpenAI `/v1/chat/completions`
  shape.
- **Model catalog**: backends of this kind can list their own models, which
  powers `"discover": true` in providers.json (lazy; the `/model` picker's
  ctrl+r re-fetches on demand; never written back to the file).
- **Variant params**: the `@effort` ladder a LiteLLM proxy's `/model/info`
  advertises, and the wire word for its rungs (see below).

Targets any OpenAI-compatible endpoint via `url`, including local llama.cpp /
vLLM servers — which is why llama.cpp needs no dedicated provider.

## Configuration

The plugin itself has no config; it is configured through the provider entries
in providers.json (see `bundled/providers.example.json`):

```json
{
  "providers": {
    "local": {
      "backend": "openai",
      "url": "http://localhost:8000/v1",
      "models": { "qwen4": { "context_window_tokens": 131072 } }
    },
    "hosted": {
      "backend": "openai",
      "url": "https://api.example.com/v1",
      "api_key": "env:MINIMAL_API_KEY",
      "discover": true
    }
  }
}
```

| Field | Meaning |
| --- | --- |
| `url` | The endpoint, WITH its `/v1` suffix (this backend's convention — provider-anthropic's differs). |
| `api_key` | A key reference: `"secret:NAME"` (stored with `/secret set`, read per request — no restart), `"env:NAME"` (read once at startup; unset is a startup warning, and each request fails naming the variable), or a literal. See docs/CONFIGURATION.md § Secrets. |
| `discover` | `true` = list the backend's own models (`GET <url>/models`); no `models` object needed. Static entries beside it still work, and a model's own window wins over the provider default. |
| `dialect` | The platform behind the endpoint; leave it out for the plain protocol. `"openrouter"`: allows `options.app_id`. `"litellm"`: discovery also fetches `GET <url>/model/info`, a LiteLLM proxy's endpoint. Each row, matched to a listed model by `model_name`, gives that model's `@effort` ladder (below) and fills a window or output cap the listing left out. A failed or absent endpoint leaves discovery as `/models` alone, with a warning in the log. Any other value is a startup error that lists these two. |
| `options` | This backend's own settings, checked at startup: a key that neither the backend nor the selected `dialect` owns is an error naming the entry. `max_tokens_field`: the body key the output cap is sent under, `"max_tokens"` (default; llama.cpp, vLLM, older OpenAI models) or `"max_completion_tokens"` (newer OpenAI models). `app_id` (only with `"dialect": "openrouter"`): `true` sends OpenRouter's app-attribution headers on every request, chat and discovery, so usage is credited to minimal on OpenRouter's app rankings. These are `HTTP-Referer`, `X-OpenRouter-Title` and `X-OpenRouter-Categories`. A `headers` entry of the same name wins, and the legacy `X-Title` counts as the title. |
| `max_tokens` | The output cap, sent under `options.max_tokens_field`. |
| `context_window_tokens` | The model's window, for compaction. Discovery fills it from whichever field the backend serves (`context_length`, `max_model_len`, `max_input_tokens`, `meta.n_ctx_train`). |
| `parameters` | Body fields passed through verbatim (`temperature`, `reasoning_effort`, ...); keys the request owns (`model`, `messages`, `tools`, the cap) are dropped. Consumed instead of sent: `session_id` (below), `cache_control: true` (OpenRouter's Anthropic-style prompt caching) and its `cache_ttl` (`"5m"` or `"1h"`; anything else fails the request naming it). `n` above 1 is refused: only the first choice would be read. |
| `models.<key>` | The KEY is sent on the wire verbatim as the request's `model` field. |

Provider-level values (`max_tokens`, `parameters`, `context_window_tokens`)
are defaults for every model below; a model may override any of them.

**`@effort` variants from a LiteLLM proxy.** With `"dialect": "litellm"`, each
model's `/model/info` row gives its ladder: `supports_reasoning: true` grants
`@low`/`@medium`/`@high`, and `supports_<word>_reasoning_effort` flags add
(`none`, `minimal`, `xhigh`, `max`) or withdraw single rungs;
`supports_reasoning: false` means no ladder. A rung the row advertises is
sent verbatim (`reasoning_effort: "xhigh"`); anything else gets the generic
mapping, which folds `xhigh`/`max` to `high` and `none` to `minimal`. A row
without a boolean `supports_reasoning` says nothing, and the model catalog's
ladder (OpenRouter, models.dev) applies as for any other backend.

### Session routing (`session_id`)

The harness session id is sent as a top-level `session_id` body field on every
request by default (agent turns, subagents, and the compaction summarizer
alike). Backends that use it for sticky routing — OpenRouter routes the whole
session to the provider endpoint whose prompt cache is warm, and groups the
requests in its Logs "Sessions" view — benefit automatically; backends that
ignore unknown body fields are unaffected. To turn it off (e.g. an
OpenAI-compatible backend that rejects unknown fields), set
`"parameters": { "session_id": false }` at provider or model level; a STRING
`session_id` in `parameters` passes through verbatim as a static routing key
instead of the per-session one. See `bundled/providers.example.json`.

### Errors

A failure is classified from whatever the backend says, with no per-vendor
switch: the HTTP status, and a recognized `error.code` / `error.type` where
the body carries one (OpenAI's, llama.cpp's, vLLM's spellings) — an exhausted
quota (`insufficient_quota`) is not retried though sent as a 429, a
`rate_limit_exceeded` is a rate limit wherever it arrives. A backend that
reports a failure after the response started — an `event: error` frame, a
stream chunk or 200 body carrying an `error` object, or
`finish_reason: "error"` (how OpenRouter reports a provider dying
mid-stream) — fails the turn with its message; a numeric `error.code`
stands in for the status, so 429 and 5xx retry. Where a gateway names the
upstream cause (OpenRouter's `error.metadata.provider_name` and
`error.metadata.raw`) it is appended to the message, the raw part capped.

A failure below HTTP retries when resending can help — a refused or dropped
connection, an interrupted TLS handshake, a timeout, a transfer broken
mid-way — and does not when it cannot: a TLS certificate that fails
verification (expired, wrong host, unknown CA) or a request refused on this
side (a malformed URL, a CR or LF in a configured header, a response past its
64 MiB cap). Those fail the turn at once, the message ending "(not retried:
it fails the same way on every attempt)".

### Response shapes

Beyond `content` and `tool_calls`, the parser reads reasoning
(`reasoning_content` or `reasoning`), OpenAI's refusal (a `refusal` string on
the message or stream delta, kept as the reply's text and reported as a
refusal), and the legacy single-call `function_call` shape some older
backends still return (given a made-up call id). A stream that ends with
`[DONE]` but no `finish_reason` ends as a tool round when it announced a call
and as a normal end otherwise.

## Notes

- Thread-safety contract: instances are shared across concurrent sessions, so
  the implementation holds no mutable state across calls — one CURL handle per
  call, stream-reassembly state local to the call.
