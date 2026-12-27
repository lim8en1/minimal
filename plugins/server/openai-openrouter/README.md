# openai-openrouter

provider-openai's dialect for [OpenRouter](https://openrouter.ai): what its
chat-completions endpoint reads and reports beyond the plain OpenAI protocol.
It implements `minimal/ext/provider-openai/dialect.hpp` and Provides it as
`provider-openai.dialect.openrouter`. Inert until a provider entry selects it:

```json
"openrouter": {
  "backend": "openai",
  "url": "https://openrouter.ai/api/v1",
  "api_key": "env:OPENROUTER_API_KEY",
  "dialect": "openrouter",
  "options": { "app_id": true },
  "discover": true
}
```

## What it changes

- **Session routing.** Every request (turns, subagents, the compaction
  summarizer) carries the harness session id as a top-level `session_id`
  body field. OpenRouter uses it as its provider-sticky-routing key: the
  whole session lands on the endpoint whose prompt cache is warm, and the
  requests group in its Logs "Sessions" view. `"parameters": {"session_id":
  false}` opts out; a string value passes through verbatim as a static
  routing key instead of the per-session one.
- **Prompt caching.** `"parameters": {"cache_control": true}` (at provider or
  model level) marks the system prompt and the conversation's last message
  with Anthropic-style `cache_control` breakpoints, which is how
  Anthropic-model caching is reached through OpenRouter. `cache_ttl` is
  `"5m"` (the default) or `"1h"`; with `cache_control` on, any other value,
  of any type, fails the request naming it (with it off, `cache_ttl` is not
  read). Both keys are consumed, never sent as body fields. Off by default:
  OpenRouter's other upstreams cache on their own.
- **Reasoning** is read from OpenRouter's `reasoning` field (or
  `reasoning_content`, as on any entry), and its
  `reasoning_details` (the upstream's own reasoning record: text with a
  signature, a summary, or an encrypted blob) are kept with it, the streamed
  parts of one detail joined. Both go back to the model that wrote them as
  `reasoning` and `reasoning_details`, so a model can continue from its own
  thinking across a tool loop, including one whose reasoning is only
  encrypted. provider-openai's `options.reasoning_replay: false` turns that
  off.
- **Errors.** OpenRouter's own message is often only "Provider returned
  error"; the upstream it routed to and that upstream's words
  (`error.metadata.provider_name`, `error.metadata.raw`) are appended,
  the raw part capped at 1000 bytes and the whole on one line. (Its numeric
  `error.code`, the HTTP status the failure would have had, is read by
  provider-openai on every entry.)
- **Model catalog.** Discovery reads `context_length` as the window and
  `top_provider.max_completion_tokens` as the output cap. A missing,
  non-positive or fractional value is absent, never guessed.
- **Effort ladder.** A listed model's `reasoning.supported_efforts` (e.g.
  `["max", "high", "low"]`) is its `@effort` ladder, in that order: with no
  `variants` in the entry, `openrouter/z-ai/glm-5.3-flash` gains `@max`,
  `@high` and `@low`, and an advertised rung is sent verbatim as
  `reasoning_effort`. A `reasoning` object without `supported_efforts` is a
  reasoning toggle: no ladder. Either way OpenRouter's answer stands; only a
  row with no `reasoning` object leaves the ladder to a metadata catalog
  (such as `metadata-modelsdev`). Without this plugin, or on an entry
  without `"dialect": "openrouter"`, nothing reads the field.

## Options

| Option | Meaning |
| --- | --- |
| `app_id` | `true` sends OpenRouter's app-attribution headers on every request, chat and discovery, so usage is credited to minimal on OpenRouter's app rankings: `HTTP-Referer: https://lim8en1.github.io/minimal/`, `X-OpenRouter-Title: minimal`, `X-OpenRouter-Categories: cli-agent,personal-agent`. A `headers` entry of the same name (case-insensitive) wins per name, and the legacy `X-Title` counts as the title. Default `false`. Any other value is a startup error. |
