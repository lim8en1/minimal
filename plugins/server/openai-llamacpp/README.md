# openai-llamacpp

provider-openai's dialect for [llama.cpp](https://github.com/ggml-org/llama.cpp)'s
`llama-server`: what it reports beyond the plain OpenAI protocol. It
implements `minimal/ext/provider-openai/dialect.hpp` and Provides it as
`provider-openai.dialect.llamacpp`. Inert until a provider entry selects it:

```json
"local": {
  "backend": "openai",
  "url": "http://localhost:8000/v1",
  "dialect": "llamacpp",
  "discover": true
}
```

It has no options.

## What it changes

- **Model catalog.** Discovery reads `meta.n_ctx_train`, the model's trained
  window, as its context window. A missing, non-positive or fractional value
  is absent, never guessed.

Its errors need no dialect: provider-openai reads `exceed_context_size_error`
(a request error, not retried; the loop's compaction recovery acts on
llama-server's message beside it, which names the context size) and the
numeric `error.code` on every entry. So an entry without `"dialect": "llamacpp"`
classifies them as before; what it does not get is the window above. An entry
written before dialects existed that discovers its models should add
`"dialect": "llamacpp"`, or compaction never fires on them.

Reasoning is the plain protocol's `reasoning_content`, which provider-openai
reads, and sends back to the model that wrote it, without a dialect. Whether
an older turn's reasoning reaches the model is the chat template's choice:
`POST /apply-template` with a request body shows the prompt it renders.
