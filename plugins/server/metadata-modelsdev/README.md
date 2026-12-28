# metadata-modelsdev

A metadata catalog (`minimal/llm/metadata_catalog.hpp`, docs/EXTENSIBILITY.md
§2.7) over [models.dev](https://models.dev): a model's context window, output
cap and `@effort` ladder, for any backend kind, when neither the model's
config nor its backend's listing says. It never adds a model: it only fills
fields of a model the config already addresses (a static model, or one a
`discover: true` listing named).

Enabled by default. Disable it to give models only what config and listings
say; `"metadata": false` on a providers.json entry turns it off for that
entry alone.

## What it answers

| models.dev | becomes |
| --- | --- |
| `limit.context` | the context window (compaction triggers resolve against it) |
| `limit.output` | the output cap (`max_tokens`) |
| `reasoning_options` `{"type": "effort", "values": [...]}` | the `@effort` ladder, in that order: with no `variants` declared, `claude-sonnet-5` gains `@low` ... `@max` |

A reasoning toggle or a token budget (`{"type": "toggle"}`,
`{"type": "budget_tokens"}`) is no ladder. A non-positive or fractional limit
is absent, never guessed.

What comes first, field by field: the model's own config, the entry's
provider-level config, the backend's listing (read by its plugin -- for the
ladder, a listing that says "no ladder" counts), then this catalog, then
`metadata-huggingface` for what this one leaves open. See
CONFIGURATION.md "Metadata enrichment".

## Which table

models.dev has one table per platform (`anthropic`, `openai`, `openrouter`,
`azure`, ...). For a model of a providers.json entry:

1. the entry's `metadata_provider`, when set: that table only (a name
   models.dev lacks is a warning, and no answer);
2. else the table whose API URL is the entry's `url` -- an entry on
   `https://openrouter.ai/api/v1` reads the `openrouter` table, that
   platform's own limits -- when it has the model;
3. else every table. A copy one platform resells (`azure`'s `gpt-4o`) names
   its original (`canonical_model_id`), and copies of one model count once,
   with the original's numbers. Different models under one id (an
   open-weights model each host serves with its own limits) answer nothing
   unless their numbers agree, and a warning names a few of them, once: set
   `metadata_provider` to pick.

`metadata_match: "substring"` also matches an id that contains, or is
contained in, the model's (`claude-sonnet-4-5` finds
`claude-sonnet-4-5-20250929`; `openai/gpt-5.5` finds `gpt-5.5`). An exact id
still wins; several different matches answer nothing.

## Fetching

Nothing happens at server start. The first lookup reads the copy kept in
`catalog.json` in the plugin's data dir (`<data dir>/plugins/metadata-modelsdev/`;
its translated index, ~1.3 MB), or, with none, downloads `https://models.dev/api.json`
right then, bounded by `fetch_timeout_ms`; concurrent lookups wait on that one
download. The document is ~7.5 MB of JSON but travels compressed (~0.9 MB of
gzip; the size bound counts the decoded bytes). A copy older than
`refresh_hours` answers at once while one background refresh replaces it; the
refresh is conditional -- the stored copy's `ETag` / `Last-Modified` go back
with it, and an unchanged catalog answers `304` with no body: nothing is
downloaded or parsed, and the copy's age restarts. That refresh holds the
server up while it runs (`core.pending_tasks`), and the server stopping
abandons it.

Offline, or on any failed download, the stored copy stays in force. With none,
lookups answer "no data yet" -- a listing is never failed, and core asks about
those models again later instead of leaving them without metadata -- the
server log says so once, and the next download is tried ten minutes later,
not once per model. Nothing warms it at server start, and starting a
session never asks it (a session starts on what is cached): the first lookup
is the first model listing refresh, or model check, that needs metadata, so
the very first download, on a machine with nothing stored, is paid there
once.

## Config

`plugins.d/metadata-modelsdev.json`, read at startup:

| Key | Type | Default | Meaning |
| --- | --- | --- | --- |
| `refresh_hours` | int | `24` | age at which the stored catalog is downloaded again (at least 1) |
| `fetch_timeout_ms` | int | `30000` | bound on one download (at least 1) |

```json
{ "refresh_hours": 72, "fetch_timeout_ms": 60000 }
```

## Tests

`tests/metadata_modelsdev_test.cpp`, against a few models in models.dev's
shape (`tests/data/metadata_modelsdev/api.json`); no test touches the
network. `MINIMAL_LIVE_MODELSDEV=1` runs the one live check
(`"[metadata_modelsdev][live]"`), which downloads the real catalog.
