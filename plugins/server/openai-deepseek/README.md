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
  `prompt_tokens_details.cached_tokens` (which wins when both are sent).
  They are billed at the cache-read rate and taken out of the input count.

Reasoning is the plain protocol's `reasoning_content`, which provider-openai
reads without a dialect.
