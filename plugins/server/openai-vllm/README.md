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
- **Structured outputs without tools.** vLLM decodes the whole reply under a
  `response_format` schema, which leaves its tool parser no call syntax, so
  a response schema (a node's `result: structured_output`) goes only on a
  request with no callable tool: the tool-less yank past the last round of
  `steps`, or the result round that follows a free final reply that is not a result.

Its errors need no dialect: provider-openai reads vLLM's exception classes
(`BadRequestError`, `InternalServerError`), the numeric `error.code` and
FastAPI's `{"detail": ...}` on every entry. So an entry without
`"dialect": "vllm"` classifies them as before; what it does not get is the
window above. An entry written before dialects existed that discovers its
models should add `"dialect": "vllm"`, or compaction never fires on them.

Reasoning needs no dialect: provider-openai reads both `reasoning_content`
and `reasoning`, the newer servers' name for it, and sends it back to the
model that wrote it as `reasoning_content`, the name chat templates read.
