# openai-vllm

provider-openai's dialect for [vLLM](https://docs.vllm.ai)'s OpenAI-compatible
server: what it reports beyond the plain OpenAI protocol. It implements
`minimal/ext/provider-openai/dialect.hpp` and Provides it as
`provider-openai.dialect.vllm`. Inert until a provider entry selects it:

```json
"vllm": {
  "backend": "openai",
  "url": "http://localhost:8000/v1",
  "dialect": "vllm",
  "discover": true
}
```

It has no options.

## What it changes

- **Model catalog.** Discovery reads `max_model_len`, the window the server
  was started with, as each model's context window. A missing, non-positive
  or fractional value is absent, never guessed.
- **Reasoning** is read from `reasoning_content`, or from `reasoning`, the
  newer servers' name for it, and sent back to the model that wrote it as
  `reasoning_content`, the name chat templates read.
- **Errors.** vLLM names the exception class as `error.type`:
  `BadRequestError` is a request error (not retried) and
  `InternalServerError` a server error (retried). A numeric `error.code` is
  the HTTP status the failure would have had, so an error reported
  mid-stream retries on 429 and 5xx and not on 400. When an error carries no
  `message`, FastAPI's `{"detail": "..."}` is the message.
