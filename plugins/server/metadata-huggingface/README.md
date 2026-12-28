# metadata-huggingface

A metadata catalog (`minimal/llm/metadata_catalog.hpp`, docs/EXTENSIBILITY.md
§2.7) over [Hugging Face](https://huggingface.co): a self-hosted model's
`@effort` ladder, read from the chat template of the repository its weights
come from. A local server lists a model under whatever alias the operator
chose, and says nothing about which reasoning settings its template takes;
the upstream repository does. It never adds a model and gives no window or
cap: it only fills the ladder of a model the config already addresses.

Enabled by default; asked after `metadata-modelsdev`, for what that leaves
open. Disable it to stop asking Hugging Face; `"metadata": false` on a
providers.json entry turns all metadata catalogs off for that entry.

## Which models

Only a model whose listing names its weights -- the lookup hint core passes
as `MetadataQuery::artifact`. Today that is a `llamacpp` dialect entry's
(plugins/server/openai-llamacpp): a router's `--model` file
(`/models/Qwen3.5-4B-IQ4_XS.gguf` → `Qwen3.5-4B-IQ4_XS`), else its
`--hf-repo` (`unsloth/Qwen3.5-4B-GGUF`), or a single-model server's id when
it is the model file. A query without one is answered "no" at once, with no
request: a platform's model id (`gpt-4o`, a local alias) is no repository
name, and searching for every cloud model would be a guess per model.

## Finding the repository

1. The hint loses its directory, `.gguf`, and the quantization labels a GGUF
   name carries (`-IQ4_XS`, `-UD-Q6_K_XL`, `.Q4_K_M`, `-BF16`, `-mxfp4`,
   `-GGUF`, `.i1`, ...): `Qwen3.5-4B`.
2. `GET https://huggingface.co/api/models?search=<name>&sort=downloads&direction=-1&limit=100`
   lists the repositories whose id contains the name, most downloaded first.
   The upstream is the most downloaded one whose name **is** the name (case
   aside) -- never one that only contains it -- and whose tags do not say it
   is a quantization or adapter of another (`base_model:quantized:...`,
   `base_model:adapter:...`). A fine-tune of a base model may be it:
   `Qwen/Qwen3.5-4B` is one of `Qwen/Qwen3.5-4B-Base`.
3. When the copies sharing the name crowd the upstream off that page, the
   same search with `&base_model_relation=base` (only repositories declaring
   no base model) is read too.
4. None of that name: no answer, never a near name.

Then `GET https://huggingface.co/api/models/<repo>?expand[]=config` gives the
repository's chat template: `config.chat_template_jinja` (its
`chat_template.jinja`), else `config.tokenizer_config.chat_template` (a
string, or the template named `default` of a list). A gated repository's
config is public; no token is needed or sent.

## Reading the template

Only the template's code is read -- `{% %}` and `{{ }}`, not its text or
comments -- and it is never run:

| The template | becomes |
| --- | --- |
| reads `enable_thinking` (Qwen3, Qwen3.5, GLM, Nemotron, MiMo, ...) | `thinking_toggle`: the model gains `@none` (thinking off) |
| compares `reasoning_effort` with values (`== 'low'`, `!=`, `in ['low', 'high']`, `not in`) | those values, and its default beside them, as rungs, lowest first |
| only interpolates `reasoning_effort` (gpt-oss: `"Reasoning: " + reasoning_effort`) | nothing: it renders any word, so it does not say which the model takes |
| neither (Llama 3, Mistral, Gemma, ...) | nothing |

An attribute of the same name (`message.reasoning_effort`), a `for` or
macro variable and a `{% raw %}` section are not the variable, and a word
outside the effort vocabulary (`none`, `minimal`, `low`,
`medium`, `high`, `xhigh`, `max`) is dropped. Anything else is not
understood, which says nothing: no rung is guessed. A thinking switch under
another name (`thinking`, DeepSeek V3.1's) is not read: `enable_thinking` is
the one llama.cpp sets. Whether the template renders reasoning and tool calls
is logged beside the answer, for the operator.

The server log says what was found, once per model:
`metadata-huggingface: 'Qwen3.5-4B' is Qwen/Qwen3.5-4B: thinking can be
switched off, renders reasoning, renders tool calls`.

## Fetching

Nothing happens at server start, and starting a session never asks it (a
session starts on what is cached). A model is looked up at the first listing
fetch that wants its ladder -- the search and the model info, two or three
small requests, one model at a time -- and its answer (the repository and
what its template says, or that there is none) is kept in `answers.json` in
the plugin's data dir (`<data dir>/plugins/metadata-huggingface/`). Another
quantization of the same model reuses it. Once older than `refresh_hours`,
an answer is checked at its model's next lookup: the repository's model
info, conditional on its `ETag` (unchanged: a `304`, and the age restarts);
a repository gone, or none found before, is searched for again.

Offline, or answered with anything but a result -- rate-limited (`429`), a
server error, a refused or redirected search, a body that is not JSON -- a
lookup answers from its stored answer however old, or else "no data yet" --
a listing is never failed, and core asks again later instead of remembering
the miss. Only a search that answers with nothing of that name, or a
repository that answers "not there" (`401` -- what the API says of an
unknown or private one -- `403`, `404`, `410`), is a final miss. The server log says so once, and for ten minutes nothing asks the
network: a listing of tens of models costs one timeout, not tens.

## Config

`plugins.d/metadata-huggingface.json`, read at startup:

| Key | Type | Default | Meaning |
| --- | --- | --- | --- |
| `refresh_hours` | int | `168` | age at which a stored answer is checked again (at least 1) |
| `fetch_timeout_ms` | int | `10000` | bound on one request (at least 1) |

## Tests

`tests/metadata_huggingface_test.cpp`, against recorded Hugging Face
responses (`tests/data/metadata_huggingface/`: search pages trimmed to their
first results; model infos of Qwen3.5-4B, Qwen3-8B, gpt-oss-20b,
Llama-3.2-1B-Instruct, Hermes-3-Llama-3.1-8B and Hy-MT3-7B); no test touches
the network. `MINIMAL_LIVE_HUGGINGFACE=1` runs the one live check
(`"[metadata_huggingface][live]"`).
