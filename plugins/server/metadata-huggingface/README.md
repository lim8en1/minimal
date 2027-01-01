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

1. The hint loses its directory, `.gguf`, a split file's shard suffix
   (`-00001-of-00002`), and the quantization labels a GGUF name carries
   (`-IQ4_XS`, `-UD-Q6_K_XL`, `.Q4_K_M`, `-BF16`, `-mxfp4`, `-GGUF`, `.i1`,
   ...): `Qwen3.5-4B`.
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

### An upstream without a template

A repository in Mistral's format (`params.json`, `tekken.json`) has no chat
template: it lives only in the GGUF files made from it. Then the template
is read from a GGUF copy chosen among the same search's results -- the most
downloaded one that

- is tagged `gguf`;
- declares itself a quantization of the upstream and of nothing else
  (`base_model:quantized:<upstream>`, or cardData naming it as the only
  `base_model` with `base_model_relation: quantized`; a fine-tune, adapter,
  merge or quantization of another, even beside it, rules it out);
- and carries the upstream's own name once its quantization labels are off
  (`unsloth/NemoChonk-Nano-95B-A7B-Preview-GGUF`): a renamed variant
  (`...-Uncensored-GGUF`) is another model, whatever it declares.

`GET https://huggingface.co/api/models/<copy>?expand[]=gguf&expand[]=tags&expand[]=cardData`
gives `gguf.chat_template`, which Hugging Face extracted from the copy's
model file, and the relation, checked again there. This reads Hugging
Face's extracted metadata -- a few KB of JSON; it never downloads a model
file. No such copy, or one without a template: no answer.

## Reading the template

Only the template's code is read -- `{% %}` and `{{ }}`, not its text or
comments -- and it is never run:

| The template | becomes |
| --- | --- |
| reads `enable_thinking` (Qwen3, Qwen3.5, GLM, Nemotron, MiMo, ...) | `thinking_toggle`: the model gains `@none` (thinking off) |
| compares `reasoning_effort` with values (`== 'low'`, `!=`, `in ['low', 'high']`, `not in`) | those values, and its default beside them, as rungs, lowest first |
| tests it for membership in a list or dict it set once to a literal (`set m = {'low': 8, 'high': 256}` ... `reasoning_effort in m`) | the list's values or the dict's keys, likewise |
| compares a name it set once to `reasoning_effort` (`set effort = reasoning_effort \| default('high', true)` ... `effort not in [...]`) | the same, as if it compared `reasoning_effort` |
| only interpolates `reasoning_effort` (gpt-oss: `"Reasoning: " + reasoning_effort`) | nothing: it renders any word, so it does not say which the model takes |
| neither (Llama 3, Mistral, Gemma, ...) | nothing |

An attribute of the same name (`message.reasoning_effort`) and a `{% raw %}`
section are not the variable. Neither is `enable_thinking` where the
template binds it -- a `for` variable, a macro or call parameter, a `with`
name, an import under its own name (`import enable_thinking as x` binds
`x`), a `set` target -- nor a read of it inside that `for`, macro, call or
`with` block (or a `block` or `filter` it is set in), or after a `set` or
such an import of it (to the end of the block it is in). The values such a tag reads (a loop's iterable or
filter, a parameter's default, a `with` value) still count. A word
outside the effort vocabulary (`none`, `minimal`, `low`,
`medium`, `high`, `xhigh`, `max`) is dropped. A named list, dict or alias
counts only when it is set exactly once, to that literal or name, and bound
nowhere else -- no second `set`, loop variable or macro parameter, and no
method that changes it in place (`append`, `extend`, `insert`, `update`,
`setdefault`, `pop`, `popitem`, `clear`, `remove`); a dict key that is no string literal, a value changed on
the way (`m | reject(...)`, `m[1:]`, `'x' ~ reasoning_effort`) or a deeper
alias of a rebound one count for nothing. Anything else is not
understood, which says nothing: no rung is guessed.

What that gives, for templates read in December 2026:

| Model | Template | Ladder |
| --- | --- | --- |
| Qwen3, Qwen3.5 | `enable_thinking` | `none` (thinking off) |
| gpt-oss | interpolates the effort | nothing |
| Muse-Glimmer-1.5-30B | `reasoning_effort in reasoning_effort_map` (a dict), default `xhigh` | `low`, `medium`, `high`, `xhigh` |
| NemoChonk-Nano-95B-A7B-Preview | via its GGUF copy (unsloth's): `effort not in ['low', 'high', 'max']`, `effort` an alias defaulting to `high` | `low`, `high`, `max` |

The ladder belongs to the upstream's name: a fine-tune or variant with a
name of its own (an "Uncensored" GGUF) is looked up by that name, and finds
nothing unless a repository is named so. A thinking switch under
another name (`thinking`, DeepSeek V3.1's) is not read: `enable_thinking` is
the one llama.cpp sets. Whether the template renders reasoning and tool calls
is logged beside the answer, for the operator.

The server log says what was found, once per model:
`metadata-huggingface: 'Qwen3.5-4B' is Qwen/Qwen3.5-4B: thinking can be
switched off, renders reasoning, renders tool calls`.

## Fetching

Nothing happens at server start, and starting a session never asks it (a
session starts on what is cached). A model is looked up at the first listing
fetch that wants its ladder -- the search and the model info (and a GGUF
copy's, for an upstream without a template), two to four small requests,
one model at a time -- and its answer (the repository and
what its template says, or that there is none) is kept in `answers.json` in
the plugin's data dir (`<data dir>/plugins/metadata-huggingface/`). Another
quantization of the same model reuses it. Once older than `refresh_hours`,
an answer is checked at its model's next lookup: the repository's model
info, conditional on its `ETag` (unchanged: a `304`, and the age restarts);
for a template read from a GGUF copy, then the copy's, conditional on its
own; a repository gone, or none found before, is searched for again (an
upstream still without a template: the search, for a copy). Answers stored
by an older version of the plugin are looked up again. A lookup on the
network is a pending task (`core.pending_tasks`): the TUI shows it as model
metadata being fetched, and the server's exit abandons it rather than waiting
out `fetch_timeout_ms`.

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
Llama-3.2-1B-Instruct, Hermes-3-Llama-3.1-8B, Hy-MT3-7B, Muse-Glimmer-1.5-30B
and NemoChonk-Nano-95B-A7B-Preview, and the GGUF model info of
unsloth/NemoChonk-Nano-95B-A7B-Preview-GGUF; each test names its fixture's
request); no test touches the network. `MINIMAL_LIVE_HUGGINGFACE=1` runs the one live check
(`"[metadata_huggingface][live]"`).
