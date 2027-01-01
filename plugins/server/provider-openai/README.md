# provider-openai

The OpenAI chat-completions provider, registered under the kind string
`"openai"`, which providers.json references via a provider entry's `backend`
field. The registry is string-keyed precisely so a plugin can add a kind core
has never heard of.

## What it adds

- **Provider factory**: `backend: "openai"` — the OpenAI `/v1/chat/completions`
  shape.
- **Model catalog**: backends of this kind can list their own models, which
  powers `"discover": true` in providers.json (the last good list is kept in
  the data dir and served at once; the TUI's start refreshes a stale one in
  the background, the `/model` picker's ctrl+r re-fetches on demand, and a
  headless run never fetches; never written back to the file).
- **Variant params**: the `@effort` ladder a model's dialect reads from its
  catalog entry, and the wire word for its rungs (see below).
- **The dialect contract**: `include/minimal/ext/provider-openai/dialect.hpp`,
  which a platform plugin implements.
- **Token counter** `openai`: the entry's dialect counts the chat body this
  plugin would send (`Dialect::CountTokens`), by what its platform offers --
  llama-server's own template and tokenizer (openai-llamacpp). Opt-in: name
  it as the entry's or a model's `token_counter` (docs/CONFIGURATION.md,
  `tokens.*`). The plain protocol has no count: on an entry whose dialect
  does not count (`Dialect::CountsTokens`), it hands the count to the next
  counter, and the startup check warns.

It speaks the plain protocol to any OpenAI-compatible endpoint via `url`. What
a platform does beyond it is a **dialect**: another plugin, selected per entry
with `"dialect"`. The bundled ones:

| Dialect | Plugin | For |
| --- | --- | --- |
| `openrouter` | [openai-openrouter](../openai-openrouter/README.md) | OpenRouter |
| `litellm` | [openai-litellm](../openai-litellm/README.md) | a LiteLLM proxy |
| `vllm` | [openai-vllm](../openai-vllm/README.md) | vLLM's server |
| `llamacpp` | [openai-llamacpp](../openai-llamacpp/README.md) | llama.cpp's `llama-server` |
| `deepseek` | [openai-deepseek](../openai-deepseek/README.md) | DeepSeek's API |

## Configuration

The plugin itself has no config; it is configured through the provider entries
in providers.json (see `bundled/providers.example.json`):

```json
{
  "providers": {
    "local": {
      "backend": "openai",
      "url": "http://localhost:8000/v1",
      "dialect": "llamacpp",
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
| `discover` | `true` = list the backend's own models (`GET <url>/models`); no `models` object needed. Static entries beside it still work, and a model's own window wins over the provider default. The window and output cap come from the dialect: OpenAI's own listing has neither, so a vLLM or llama.cpp entry that discovers its models names its dialect (`"vllm"`, `"llamacpp"`) to get a window. Without one, a discovered model has a window only when metadata enrichment knows the model (or from a provider-level `context_window_tokens`), and compaction never fires on the rest; such an entry is a startup warning suggesting a `dialect`. |
| `dialect` | The platform behind the endpoint (the table above); leave it out for the plain protocol. A name no loaded plugin provides is a startup warning listing the loaded ones, and an error when the entry sends a request or lists its models; its `@effort` variants meanwhile fall back to the generic `reasoning_effort` mapping. |
| `options` | This backend's own settings, checked at startup: a key that neither the backend nor the selected `dialect` owns is an error naming the entry (and naming the dialect that owns it, if one is loaded). While the selected dialect's plugin is not loaded only the backend's own keys are checked; the entry fails when used anyway. The backend's own: `max_tokens_field`, the body key the output cap is sent under, `"max_tokens"` (default; llama.cpp, vLLM, older OpenAI models) or `"max_completion_tokens"` (newer OpenAI models); `reasoning_replay`, `false` to stop sending earlier reasoning back (below; default `true`). A dialect's options are in its README. |
| `max_tokens` | The output cap, sent under `options.max_tokens_field`. |
| `context_window_tokens` | The model's window, for compaction. Discovery fills it when the dialect reads one. |
| `parameters` | Body fields passed through verbatim (`temperature`, `reasoning_effort`, ...); keys the request owns (`model`, `messages`, `tools`, the cap) are dropped, and so are keys the dialect consumes or writes itself (the `openrouter` dialect consumes `cache_control`, `cache_ttl` and a boolean `session_id`, and writes `session_id`; see its README). On an entry whose dialect does not consume them, those three go on the wire as-is, and a startup warning names the entry and the keys. `n` above 1 is refused: only the first choice would be read. |
| `models.<key>` | The KEY is sent on the wire verbatim as the request's `model` field. |

Provider-level values (`max_tokens`, `parameters`, `context_window_tokens`)
are defaults for every model below; a model may override any of them.

**`@effort` variants.** A model listed through a dialect that reads an effort
ladder from the platform (the `openrouter` and `litellm` dialects do) gets
that ladder; a rung it advertises is sent verbatim (`reasoning_effort:
"xhigh"`), anything else gets the generic mapping, which folds `xhigh`/`max`
to `high` and `none` to `minimal`. When the dialect says nothing about a
model's reasoning, a metadata catalog's ladder (`metadata-modelsdev`) applies
as for any other backend.

### Reasoning replay

Reasoning a model returns (`reasoning_content` or `reasoning`, or the
dialect's field) is kept in the transcript, stamped with the model name the
request was sent under, and sent back on that assistant message in later
requests to the same model: `reasoning_content` by default, or the dialect's field plus what
the dialect kept beside it. Models with interleaved thinking (GLM, Kimi,
MiniMax, gpt-oss, Qwen3 and DeepSeek in tool loops) lose quality without it,
and DeepSeek's API refuses a tool round whose assistant turn lacks it. A
backend that has no use for it ignores the field; whether an older turn's
reasoning reaches the model is the chat template's choice.

Another model's reasoning (after a `/model` switch) is never sent, nor
reasoning stored before this was stamped, nor reasoning a stream guard
edited. Several thinking stretches in one reply go back joined by a blank
line. A reply that was only thinking is still skipped. Compaction keeps the
reasoning of the turns it retains. `"options": {"reasoning_replay": false}`
turns the replay off for the entry.

### Errors

A failure is classified from what the backend says: the HTTP status, and a
recognized `error.code` / `error.type` — OpenAI's words, the Anthropic-style
names gateways forward, llama.cpp's `exceed_context_size_error` and vLLM's
`BadRequestError` / `InternalServerError`. An exhausted quota
(`insufficient_quota`, `billing_hard_limit_reached`) is not retried though
sent as a 429, and neither is a model the backend does not serve (a 404,
`model_not_found`, `not_found_error`, vLLM's `NotFoundError`; a code naming
it refines a status that is final anyway, a 4xx or 501, never a retryable
one); both are a model-unavailable error. A
`rate_limit_exceeded` is a rate limit wherever it arrives, and a context
overflow (`context_length_exceeded`, `exceed_context_size_error`) is a
request error, not retried; the loop's compaction recovery acts on it when
the message says so (OpenAI's and llama-server's do). With no `message`, a
FastAPI `{"detail": ...}` is the message (a validation list on one line). A
backend that reports a failure after the response started — an `event:
error` frame, a stream chunk or 200 body carrying an `error` object, or
`finish_reason: "error"` — fails the turn with its message; with no status on
the wire it retries, unless a numeric `error.code` names the HTTP error
status it would have had (llama.cpp, vLLM and OpenRouter send one): then
that status decides as it would over HTTP — 408, 429 and 5xx other than 501
retry, any other 4xx and 501 do not. None of this needs a dialect: an entry
written before dialects existed classifies its server's errors as before. A
dialect may add detail to the message, such as the upstream a gateway routed
to; it is kept to one line and capped.

A failure below HTTP retries when resending can help — a refused or dropped
connection, an interrupted TLS handshake, a timeout, a transfer broken
mid-way — and does not when it cannot: a TLS certificate that fails
verification (expired, wrong host, unknown CA) or a request refused on this
side (a malformed URL, a CR or LF in a configured header, a response past its
64 MiB cap). Those fail the turn at once, the message ending "(not retried:
it fails the same way on every attempt)". `Retry-After` and `retry-after-ms`
are honored on any retryable status.

### Response shapes

Beyond `content` and `tool_calls`, the parser reads reasoning
(`reasoning_content`, else `reasoning` — the name newer vLLM, Ollama, Groq
and LM Studio send — or the dialect's field), OpenAI's refusal (a `refusal`
string on the message or stream delta, kept as the reply's text and reported
as a refusal), usage (`prompt_tokens_details.cached_tokens` is the cached
part of the prompt, plus whatever the dialect reads), and the legacy
single-call `function_call` shape some older backends still return (given a
made-up call id). A stream that ends with `[DONE]` but no `finish_reason`
ends as a tool round when it announced a call and as a normal end otherwise.

## Writing a dialect

Implement `minimal::ext::provider_openai::Dialect`
(`include/minimal/ext/provider-openai/dialect.hpp`) in a plugin built with
`minimal_add_plugin(<name> <sources>... USES provider-openai)`, and Provide it
from `minimal_plugin_register_services` under
`DialectServiceName("<dialect>")` (`provider-openai.dialect.<dialect>`). Every
hook defaults to the plain protocol, so a dialect overrides only what its
platform changes: its options, extra headers and body fields, consumed
`parameters`, prompt-cache markers, the reasoning field, usage extras, error
detail, the catalog's window and cap, a second catalog fetch, an effort
ladder, and a token count (`CountsTokens` and `CountTokens`, through a
`post` that carries the entry's auth and headers and stops at core's
deadline). The bundled dialects are the examples; docs/PLUGINS.md,
"Extending another plugin", has the rules.

## Notes

- Thread-safety contract: instances are shared across concurrent sessions, so
  the implementation holds no mutable state across calls — one CURL handle per
  call, stream-reassembly state local to the call. A dialect is one shared,
  stateless object for the same reason.
