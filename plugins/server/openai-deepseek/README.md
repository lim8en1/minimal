# openai-deepseek

provider-openai's dialect for [DeepSeek's API](https://api-docs.deepseek.com):
what it reports beyond the plain OpenAI protocol. It implements
`minimal/ext/provider-openai/dialect.hpp` and Provides it as
`provider-openai.dialect.deepseek`. Inert until a provider entry selects it:

```json
"deepseek": {
  "backend": "openai",
  "url": "https://api.deepseek.com/v1",
  "api_key": "env:DEEPSEEK_API_KEY",
  "dialect": "deepseek",
  "models": { "deepseek-chat": { "context_window_tokens": 131072 } }
}
```

It has no options.

## What it changes

- **Usage.** DeepSeek reports cached prompt tokens as a flat
  `prompt_cache_hit_tokens` where OpenAI nests them under
  `prompt_tokens_details.cached_tokens` (which wins when it is sent at all).
  They are billed at the cache-read rate and taken out of the input count,
  and never count for more than the prompt.
- **No structured outputs.** DeepSeek's `response_format` is `json_object`
  only, with no schema to enforce, so a preset whose replies need one (a
  node's `result: structured_output`) refuses a deepseek entry, naming it.

Reasoning is the plain protocol's `reasoning_content`, which provider-openai
reads, and sends back to the model that wrote it, without a dialect.
DeepSeek's API needs that: in tool use it refuses an assistant turn whose
reasoning was left out. So leave provider-openai's `options.reasoning_replay`
at its default, `true`, on a DeepSeek entry: set to `false`, every tool round
after the first fails.
