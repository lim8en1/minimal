# openai-litellm

provider-openai's dialect for a [LiteLLM](https://docs.litellm.ai) proxy:
what it reports beyond the plain OpenAI protocol. It implements
`minimal/ext/provider-openai/dialect.hpp` and Provides it as
`provider-openai.dialect.litellm`. Inert until a provider entry selects it:

```json
"gateway": {
  "backend": "openai",
  "url": "http://proxy:4000/v1",
  "api_key": "env:LITELLM_KEY",
  "dialect": "litellm",
  "discover": true
}
```

It has no options.

## What it changes

- **Model catalog.** Discovery reads `max_input_tokens` as a listed model's
  window and `max_output_tokens` as its output cap. It then fetches
  `GET <url>/model/info`, the proxy's own endpoint, with the entry's auth and
  headers. Each row, matched to a listed model by `model_name`, rides the
  model's catalog entry, and fills a window or cap the listing left out (the
  listing's own numbers stand). Of several rows for one name (an alias
  load-balanced over deployments), the first stands. A failed or absent
  endpoint leaves discovery as `/models` alone, with a warning in the log.
- **`@effort` variants.** A model's `/model/info` row gives its ladder:
  `supports_reasoning: true` grants `@low`/`@medium`/`@high`, and
  `supports_<word>_reasoning_effort` flags add (`none`, `minimal`, `xhigh`,
  `max`) or withdraw single rungs; `supports_reasoning: false` means no
  ladder. provider-openai sends a rung the row advertises verbatim
  (`reasoning_effort: "xhigh"`). A row without a boolean `supports_reasoning`
  says nothing, and the model catalog's ladder (OpenRouter, models.dev)
  applies as for any other backend.
