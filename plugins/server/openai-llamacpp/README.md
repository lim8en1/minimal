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

- **The weights.** A router-mode `llama-server` lists the command line each
  model runs with (`status.args`). Its `--model` file, without the
  directory, `.gguf` and a shard label (`-00001-of-00003`), is the model's
  artifact (`Llama-3.2-1B-Instruct-UD-Q6_K_XL`), else its `--hf-repo`
  without the `:quant` tag. A single-model server's id is its model file
  when it has no `--alias`. A metadata catalog that knows models by their
  weights looks the model up by it (`metadata-huggingface`: its effort
  ladder from the upstream chat template); the id, an alias, names nothing.
- **The operator's reasoning settings.** A command line that settles
  reasoning -- `--reasoning off` (`-rea`), `--reasoning-effort <level>`
  (not `default`), or the same through `--chat-template-kwargs`
  (`{"enable_thinking": false}`, `{"reasoning_effort": ...}`) -- gives the
  model no ladder, which stands over any metadata catalog's: the server's
  setting applies to every request. So does a chat template of the
  operator's own (`--chat-template`, `--chat-template-file`), which is not
  the one a catalog read upstream, and `--no-jinja`, under which the
  template reads no kwargs. Only the listed command line is read; a setting
  in the server's environment (`LLAMA_ARG_REASONING`) is not seen.
- **The rungs.** The chat template reads the effort word as given, so every
  `@effort` rung is sent verbatim as `reasoning_effort` (`@max` is not
  folded into `high`). `@none` is thinking off:
  `chat_template_kwargs: {"enable_thinking": false}`, which every
  `llama-server` with template kwargs passes to the template, and
  `reasoning_effort: "none"`, which a newer one reads the same way. That
  `chat_template_kwargs` replaces the entry's own on the `@none` variant.
  The same goes for a static model's declared `variants` and for a rung
  taken on trust before the server was ever listed: the rungs follow the
  entry's dialect, not the listing.
- **The token count.** With `"token_counter": "openai"` on the entry (or a
  model), provider-openai's counter asks this dialect, which has the server
  count the request itself: `POST /apply-template` with the chat body as it
  would be sent renders the model's chat template (tools included), and
  `POST /tokenize` of that prompt, tokenized as the server tokenizes a chat
  prompt (`add_special: true`, `parse_special: true`; a router picks the
  model by the body's `model`), gives its tokens. Both sit at the server's root, beside `/v1`. The figure
  is the `prompt_tokens` the server then reports for that request -- two
  calls instead of the bytes/4 guess, which core makes only when no report
  anchors the size or it nears the compaction trigger or the window.

  ```json
  "local": { "backend": "openai", "url": "http://localhost:8000/v1",
             "dialect": "llamacpp", "discover": true, "token_counter": "openai" }
  ```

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
