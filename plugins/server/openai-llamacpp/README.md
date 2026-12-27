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

- **Model catalog.** Discovery reads each model's context window from the
  first of these that is a positive integer:
  1. `context_length`: a router-mode `llama-server` lists it for every model,
     loaded or not, from the model's `--ctx-size`, already divided among its
     `--parallel` slots (`--ctx-size 524288 --parallel 4` lists `131072`).
     It is what one request may use.
  2. `meta.n_ctx`: the context a loaded model was started with. A
     single-model `llama-server` lists only `meta`, so this is its window.
     Like `--ctx-size` it can be the total across `--parallel` slots, so
     with more than one slot it may overstate what one request gets; the
     row does not say how many slots there are. Declare
     `context_window_tokens` on such an entry.
  3. `meta.n_ctx_train`: what the model was trained on. Only a last resort:
     a model trained on 131072 tokens and run with `--ctx-size 8192` still
     reports 131072 here, and a window 16 times too large makes compaction
     fire too late and requests overflow.

  A missing or non-positive value, or one that is not a JSON integer (any
  float, `8192.0` included, or a string), is skipped for the next; with
  none left the window is absent, never guessed. An unloaded model on a
  router has no `meta`, so `context_length` is all it has.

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
