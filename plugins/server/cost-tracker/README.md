# cost-tracker

Per-session token usage and estimated cost. COST IS DERIVED, NOT REQUESTED —
nothing in the agent loop or the provider changes; a SessionObserver records
every completed turn, and every billed call outside a turn's rounds (the
only writer).

## What it adds

- **SessionObserver**: records every completed turn that sent a request
  (model, the provider that served it, usage) per session -- one a gate refused before its first request
  billed nothing and is not recorded; a turn a fallback model took over
  mid-turn (settings.json or a preset's `fallback_models`) is one record per model that
  served it, each priced at its own rate and counted as a turn of that model,
  so an unpriced fallback leaves the priced share priced --
  and each compaction's summarizer call as its own record (`OnBilledCall`) at
  its model's rate -- `compaction.compaction_model`'s when one serves compaction. A rewind
  keeps compaction records: the call happened.
- **Command**: `/cost [all]` — renders this session's (or every
  session's) totals as text; `/cost by hour|day|week|month [N]` renders
  every session's spend by period (below); `/cost project` (all time, by
  model) and `/cost project by hour|day|week|month [N]` report only this
  session's project tree (below); `/cost group` totals this session's
  run group, split by member (below). Read-only. The session's own report
  includes its running turn's finished rounds, as `totals` does (noted
  under the table), so it moves during a long turn -- a headless `minimal run`
  is one.
- **Startup auto-refresh**: when any cached pricing snapshot is older than
  `rates_refresh_days` (default 7), the plugin fetches fresh prices from every
  `rate_sources` entry on a bounded background thread as the server boots --
  a pending task (`core.pending_tasks`), so the server stays up until the
  fetch is done, and abandons it when the server stops. No
  network during a turn; a failed refresh keeps the previous prices. A start
  that skips the fetch says so: `pricing snapshots are fresh (oldest fetched
  …, refreshed every N day(s)); not refreshing at startup`.
  A source added to `rate_sources` has no snapshot yet, so the next start
  fetches; one removed or renamed has its cached snapshot deleted at that
  start (`dropped the cached prices of …`) -- its prices no longer count.
- **RPC service**: `cost-tracker.rpc` — serves the same state as JSON over the
  generic PluginCall channel: `totals {"session_id"}` or `{"group"}`,
  `totals_many {"session_ids": [...]}` (below),
  `list {"project"?}`,
  `spend {"by", "last"?, "format"?, "project"?}` (below), and `refresh_rates {}` (fetch every pricing snapshot now, bypassing the
  staleness gate; there is no TUI command for refreshing prices; one at a
  time -- a call while one runs is refused). On a host
  without plugin storage every method refuses ("cost history is
  unavailable", or for `refresh_rates` "rates cannot be cached") rather than
  answering empty or zero figures.
- **Endpoint**: `cost-tracker.endpoint` — the UI data path
  ([cost-view](../../client/cost-view/)). `PluginCall` answers the `.rpc`
  methods; `PluginSubscribe("totals")` streams `{"type":"totals", ...}` for
  every session whose totals change (and for each of its ancestors, since a
  subagent's spend rolls up), plus a `{"type":"heartbeat"}` every 500 ms
  while idle. `totals` loads only the requested subagent subtree: an
  in-memory parent index, built once, replaces a scan of every stored
  session.
- **Seed file**: `cost-rates.json` in the config dir, each entry naming the
  platform whose own API it prices ("Pricing"), user-editable text —
  never overwritten, never compiled into the plugin.
- The model has no tool here: cost is the operator's business.

## From a shell

`minimal plugin call|subscribe` reach the endpoint through the running server
(spawned if none runs), so they work beside a live session -- a headless
`minimal run` included:

```sh
# live: a line per change (each provider round, each turn), subagents rolled up
minimal plugin subscribe cost-tracker totals | jq -c --arg id "$id" 'select(.session_id == $id)'
# now, or after the run: the session's totals
minimal plugin call cost-tracker totals '{"session_id": "<id>"}'
# a run group's total, split by member
minimal plugin call cost-tracker totals '{"group": "<group id>"}'
# fetch fresh prices now
minimal plugin call cost-tracker refresh_rates
# the last 30 days' spend, as /cost by's table
minimal plugin call cost-tracker spend '{"by":"day","last":30,"format":"text"}'
# the same, only for sessions started in this directory or under it
minimal plugin call cost-tracker spend "{\"by\":\"day\",\"format\":\"text\",\"project\":\"$PWD\"}"
```

`totals` merges the running turn's finished provider rounds (`"in_flight":
true`), so it moves during a turn; a round still streaming has no usage yet.
A subtree member whose history cannot be read is left out and counted
(`"skipped_sessions"`), and the total is then a floor (`"total_cost_known":
false`); with nothing readable left, `totals` refuses as unreadable rather
than answering "no recorded cost", and the stream pushes the session without
`"turns"`.

`totals_many` answers `totals` for a list of sessions in one call --
`{"totals": {"<id>": <the totals body>, ...}}`, each with its subagents and
its running rounds; an id with nothing recorded is left out. It is for a view
listing sessions a page at a time (session-view's member tree, its cost
column) and takes at most 1000 ids a call. It refuses the call whole -- no
answer for any id -- when `session_ids` is not an array, holds more than 1000
ids or an entry that is not a non-empty string (the refusal names its index),
or when the host gives the plugin no storage:

```sh
minimal plugin call cost-tracker totals_many '{"session_ids": ["<id>", "<id>"]}'
```
`$id` is the `session_id` of `minimal run --output-format jsonl`'s first line (or the
`[session ...]` line text mode prints on stderr).

## Spend by period

`/cost by hour|day|week|month [N]` and the endpoint's `spend` method answer
the same report: every stored turn, whichever session recorded it, in the
last N buckets of the period by LOCAL time (the server's zone, DST included)
-- hours, days from local midnight, ISO weeks from Monday (`2026-W51`),
calendar months. Oldest first, the current bucket last, empty buckets kept.
A subagent's turns are stored under its own session, so each turn counts
once; its history records its launcher as the session it rolls up into
(a child session's launch link -- a `minimal run` its launcher's process
started rolls up into nothing, a run of its own). A turn joins when it completes: a running turn's rounds are not in it
yet (the `totals` figures are).

N defaults to 24 hours, 30 days, 12 weeks or 12 months, and is at most 366.
A turn that could not be priced is counted and flagged as in `/cost`: the
bucket's cost renders `>= $X` (a floor) or `?`, never `$0`. An unreadable
session history is skipped and counted.

`spend` payload: `{"by": "hour"|"day"|"week"|"month", "last": N, "format":
"json"|"text", "project": dir}` (`last`, `format` and `project` optional).
`"text"` answers the command's table. The JSON:

```json
{"by": "day", "currency": "USD",
 "buckets": [{"start": 1797552000000, "end": 1797638400000, "label": "2026-12-18 Fri",
              "turns": 3, "unpriced_turns": 1, "partial_turns": 0, "cost": 2.0, "cost_known": false,
              "input_tokens": 1000005, "output_tokens": 5,
              "cache_read_tokens": 0, "cache_write_tokens": 0,
              "models": [{"model": "...", "turns": 2, "cost": 2.0, "cost_known": true, "...": "..."}]}],
 "total": {"turns": 3, "cost": 2.0, "cost_known": false, "...": "..."},
 "current": {"hour": {...}, "day": {...}, "week": {...}, "month": {...}},
 "skipped_sessions": 0, "project": "", "unplaced_sessions": 0}
```

`start`/`end` are unix ms (end exclusive); `models` rows are the `totals`
method's; `total` is the whole window; `current` holds the bucket containing
now for each period, whatever `by` asked -- a "today / this week / this
month" line without three more calls. `project` echoes the scope (`""`:
every session). `unplaced_sessions` counts older histories a project scope
could not place because the session list failed: they are not counted, so the
figures are low (see "Per project"). `list` carries the same count under a
scope.

## Per project

A session belongs to the directory its client was started in -- its project
root, which a subagent shares with its parent. A project scope holds every
session whose root is the given directory **or lies under it**, so a
monorepo's root sums its sub-projects too; `/a/foo` is not under `/a/fo`.

- `/cost project` -- this session's project tree, all time, by model, with
  the number of sessions counted.
- `/cost project by hour|day|week|month [N]` -- the spend report above,
  narrowed to it.
- `"project": "<absolute dir>"` on `spend` and `list` -- any tree. A
  relative or empty directory is refused; `null` is the same as absent.

Each history records its session's root on the first turn. Histories
written before that come from the session database (core's
`core.session_support` service), listed at most once per report, the first
time a report meets such a history the server has not placed before; the
server keeps only the answers for those older histories (that set never
grows), never the listing. A listing that fails or comes back empty places
nothing: the report counts those histories as `unplaced_sessions` (not in its
figures) and the listing is tried again on a later report (the spend panel's
cached report after 30 s). A server without that service places them in no
project. A
history whose session is gone from the database too belongs to no project -- it still counts in the unscoped reports, as does a session
whose recorded root is relative. Both the queried
directory and each session's root are compared with symlinks resolved, as
far as the directory still exists (`/tmp/x` is `/private/tmp/x` on macOS),
so `"project": "$PWD"` matches from a symlinked shell too. The report's
`project` echoes the resolved directory.

## Pricing

A turn is priced by WHO SERVED IT, not by its model id alone: a server on your
own machine may serve a model under the very id a cloud catalog prices
(`qwen/qwen3.5-9b`, `deepseek-chat`, `glm-4.5`), and the catalog's price is a
guess about a provider it does not describe. Each recorded turn keeps its
provider -- the providers.json entry's name, its url's host and port (never
the url itself), and the price its listing reported -- and ONE RateTable
resolves every report, so a report can never disagree with itself. First hit
wins:

1. **Your `rates`** in `plugins.d/cost-tracker.json` (below):
   `"<provider>/<model>"` first, then the bare `"<model>"`.
2. **The provider's own listed price** for the model, from its discovered
   listing (`discover: true`) as it stood when the call was made. Two shapes
   carry one: OpenRouter's `/models` `pricing` (prompt and completion
   required; a `-1` is no price) and the `model_info` a LiteLLM gateway
   reports at `/model/info` (the openai-litellm dialect merges it into the
   listing; input cost required). Whatever the backend or dialect, a listing
   that carries a price in one of these shapes is trusted -- a self-hosted
   vLLM that reports one included; one that reports none (llama.cpp, plain
   vLLM) gives nothing here.
3. **A catalog that describes this provider**: the `rate_sources` snapshots in
   list order, then the seeded `cost-rates.json`. The provider's platform is
   named by its url's host:

   | Host | Platform |
   | --- | --- |
   | `openrouter.ai` and its subdomains | `openrouter` |
   | `api.openai.com` | `openai` |
   | `api.anthropic.com` | `anthropic` |
   | `generativelanguage.googleapis.com` | `gemini` |
   | `api.deepseek.com` | `deepseek` |
   | `api.mistral.ai` | `mistral` |
   | `api.x.ai` | `xai` |
   | `api.groq.com` | `groq` |
   | `api.z.ai` | `zai` |
   | `api.moonshot.ai` | `moonshot` |

   - an `openrouter` snapshot prices only the `openrouter` platform -- its
     keys ARE the wire ids an OpenRouter provider sends;
   - a `litellm` snapshot prices an entry only when the entry's
     `litellm_provider` is the provider's platform, under the model id or
     LiteLLM's `<platform>/<model>` spelling (`gemini/gemini-2.5-pro` for a
     Gemini entry sending `gemini-2.5-pro`; the bare key there is Vertex's);
   - a `litellm-proxy` snapshot prices only the providers on its own gateway:
     the same host and port as its `url` (a gateway on `localhost:4000`
     prices the entry at `http://localhost:4000/v1`, not one at
     `localhost:8080`);
   - `cost-rates.json` prices an entry for its `"platform"` only, like LiteLLM.
     An entry with none -- every entry of a copy seeded before entries had
     one, or one you added without it -- prices only older histories (below):
     add `"platform"`, or take the new file (`update-config` replaces a copy
     you never edited; an edited one gets `cost-rates.json.bundled-new`
     beside it).

   The names are LiteLLM's `litellm_provider` spellings, so the two match
   without a mapping. A host on no platform -- a self-hosted server, a gateway
   of your own -- has no catalog speaking for it.
4. **Otherwise unpriced.** A local or self-hosted provider that reports no
   price stays unknown, whatever catalog its model id collides with: add it
   under `rates` (`"lmstudio/qwen/qwen3.5-9b": {"input": 0}` prices it as
   free).

Turns recorded before providers were (an older history) are priced by model id
alone, as they always were: `rates`, then any snapshot, then any bundled entry.
A snapshot cached before its entries kept their platform counts as stale, so
the next start refetches it.

Source formats:

| `format` | Shape | Model id | Kept rows |
| --- | --- | --- | --- |
| `litellm` | LiteLLM's `model_prices_and_context_window.json`: an object of `*_cost_per_token` entries | the key | input and output priced |
| `openrouter` | OpenRouter's `/api/v1/models`: `data[].pricing` with decimal-string prices | `id` | input and output priced |
| `litellm-proxy` | A LiteLLM proxy's `/model/info`: `data[].model_info` with the `litellm` fields | `model_name` | input priced (output/cache default to 0 — internal gateways serve free models) |

A model with no rate anywhere — and a turn whose usage the backend reported as
all zeros (the known proxy gap) — renders as "unknown", never as $0.00.

A turn whose count is real but incomplete is priced as a **lower bound**: a
turn that failed (rate limit, quota, any provider error) after billing rounds,
or one where some rounds reported usage and others came back all zeros. Its
reported rounds are priced, the turn is counted in `partial_turns`, and the
total is a floor (`cost_known: false`) — real dollars, never claimed exact. It
renders `>= $X` once any dollar is priced; a floor of $0 (a free-rate model)
renders `?`.

## Configuration

The plugin's own file, `plugins.d/<name>.json` (one per plugin, beside `plugins.json`). Every field is
optional; an absent or partial config object is normal rather than an error.

`plugins.d/cost-tracker.json`:

```json
{
  "rates": {
    "claude-opus-5": { "input": 15.0, "output": 75.0, "cache_read": 1.5 },
    "lmstudio/qwen/qwen3.5-9b": { "input": 0, "output": 0 }
  },
  "rate_sources": [
    { "format": "litellm-proxy", "url": "https://gw.example/model/info", "api_key": "secret:gateway" },
    { "format": "openrouter", "url": "https://openrouter.ai/api/v1/models" },
    { "format": "litellm", "url": "https://raw.githubusercontent.com/BerriAI/litellm/main/model_prices_and_context_window.json" }
  ],
  "rates_fetch_timeout_ms": 30000,
  "rates_refresh_days": 7
}
```

| Key | Default | Meaning |
| --- | --- | --- |
| `rates` | *(none)* | Per-model rate overrides, the RateTable's config tier. A key is a model id -- the name the provider sends -- or `<provider>/<model>` (the providers.json entry's name, then that id) for that provider's calls alone, which wins over the bare id; no other matching. Each entry takes `input`, `output`, `cache_read`, `cache_write` in $ per million tokens; `input` or `output` is required, the rest optional. A negative or non-number price, or an entry with neither `input` nor `output`, is refused, naming the entry. Applied live. In `/config` each model is its own row; its id is picked from the server's models. |
| `rate_sources` | OpenRouter `/api/v1/models`, then LiteLLM's catalog on GitHub | What the fetch (startup auto-refresh, the `refresh_rates` method) reads, highest priority first. Setting it replaces the whole list; `[]` fetches nothing. Each entry: `format` (required, above), `url` (required), `name` (defaults to `format`; must be unique — it keys the cached snapshot, so two sources of one format need names), `api_key` (optional key reference — `"secret:NAME"`, `"env:NAME"` or a literal, docs/CONFIGURATION.md § Secrets — sent as `Authorization: Bearer`; a stored secret is read per fetch). Restart to apply. |
| `rates_fetch_timeout_ms` | `30000` | Every fetch — the startup auto-refresh included — is bounded even when the transfer stalls. |
| `rates_refresh_days` | `7` | How stale a cached snapshot may be before a server start fetches again. `0` fetches on every start; `refresh_rates` always fetches regardless. |
| `max_session_usd` | `0` (none) | The spend ceiling for every run that names none of its own (below). Applied live. |

## Budget

A run -- a top-level session and every subagent under it -- can be capped:

```sh
minimal run "audit the repo" --plugin-option cost-tracker.max_usd=5
```

or, for every run, `max_session_usd` above (a run's own `max_usd` outranks
it; `max_usd=0` means no budget for that run). The plugin checks before every
model request -- its round gate (`agent/round_gate.hpp`):

- **Spent so far:** every stored turn of the run's sessions, plus their
  running turns' rounds. On a resumed session that includes its earlier runs.
  A turn whose completion the plugin has not recorded yet still counts
  beside the next one: rounds are kept per turn until their turn's record
  replaces them.
- **Refused** once that, or that plus the next request's estimated input,
  reaches the budget. Nothing is sent; the turn ends `STOP_REASON_GUARDED`
  with `budget reached: $X of $Y spent by this run ...`, and `minimal run`
  exits 8. A subagent stopped this way hands its parent an error, and the
  parent's next request is refused too.
- **Overshoot:** a response's output is only known once it is paid for, so a
  run can end above its budget by at most one response's output.
- **Fails closed:** a budget that cannot be checked refuses -- a model with no
  price, a turn none of whose rounds the backend reported, an unreadable
  history, or a malformed option. The message says how to proceed: add the
  model under `rates`, or run without a budget. A turn priced as a lower
  bound (`partial_turns`: a failed turn that billed rounds, or one with
  only some rounds reported, running or recorded) is not one of these: it
  counts at its floor. A failed turn with nothing reported is unpriced. A
  turn that switched models mid-turn (a fallback model took over) is priced
  per model: a model with no price leaves its own share unpriced, and the
  rest priced.

### A group's budget

A run group (`minimal group …`) can be capped as a whole -- every member's
run, their subagents included:

```sh
g=$(minimal group create --name research --plugin-option cost-tracker.group_max_usd=20 | cut -d' ' -f1)
minimal run "survey the field" --group research   # each member inherits the cap
minimal group options research cost-tracker.group_max_usd=50   # later: raise it
```

`group_max_usd` is a run option like `max_usd`, so `--plugin-option
cost-tracker.group_max_usd=N` on one `minimal run` works too, and a run's own
value outranks its group's (`=0`: no group budget for that run). A group's
options reach each member's run when it starts or resumes; a run already
going keeps the ones it started with. `max_usd` stays the run's own limit:
a run with both is refused by whichever it reaches first, its own checked
first -- a run over `max_usd` is refused with `run_budget` even when its
group budget cannot be checked.

- **Spent so far:** every member's stored turns and running rounds, their
  subagents' included -- the same figure `/cost group` and `totals
  {"group"}` show. The members come from the session database (core's
  `core.session_support`), pruned ones included: their spend happened.
- **Refused** as for `max_usd`, with `group budget reached: $X of $Y spent
  by group '<name>' (N run(s), their subagents included) ...`; `minimal run`
  exits 8.
- **Parallel members overshoot:** each member's gate checks before its own
  request and the bill lands after the response, so members running at once
  do not see each other's requests in flight. The group can end above its
  budget by up to one response per member running at that moment.
- **Fails closed** as for `max_usd`, and also when the run is in no group,
  or the server cannot list the group's members.

### Stop codes

A refusal carries a stable code (docs/CONFIGURATION.md "Plugin stop codes"):
`minimal run` prints `[stopped cost-tracker.<code>]` on stderr, and jsonl's
`error` and `turn_completed` lines carry `"stop_code": "cost-tracker.<code>"`.

| Code | When |
| --- | --- |
| `run_budget` | the run's spend reached `max_usd` / `max_session_usd` |
| `run_budget_unchecked` | the run's budget could not be checked (fails closed) |
| `group_budget` | the group's spend reached `group_max_usd` |
| `group_budget_unchecked` | the group's budget could not be checked, the run is in no group, or its members cannot be listed |

## Per group

`/cost group` in any member's session (or its subagents') and `totals
{"group": "<id>"}` sum the group: every member and its subagent subtree,
running turns included. The RPC answers the group's totals (`totals`'s
fields, `session_id` empty) with `"group_id"`, `"in_flight"`,
`"skipped_sessions"` (unreadable histories, not counted) and `"members"`:
each member's totals, most spend first, with `"includes_subagents"` and
`"in_flight"`. `minimal group show` prints the group's id.

## Storage

The cost history lives in the server's plugin storage, under the
`cost-tracker` namespace. Each session that ran a turn has a head,
`sessions/<session id>`: its parent and project, its most recent turns, and how
many sealed chunks precede them. Older turns are sealed into chunks,
`turns/<session id>/<generation>/<index>`. Every value stays about 64 KiB, far
under the storage's 1 MiB cap per value, so a session's history keeps growing
however long it runs. Each turn rewrites only the head. Once the head's turns
pass the chunk size, they are sealed into a new chunk first.

- **Older histories.** A history stored before chunks is a head with every
  turn in it and no chunks. It reads as it is. Its next turn seals it into
  chunks, so no migration step is needed.
- **Rewind.** A rewind rewrites the session's history under a new generation,
  switches the head to it, then deletes the old chunks.
- **Lifetime.** Histories survive session termination and are NOT purged on
  session end (a resumed session keeps its history), nor when the session is
  deleted or purged: a history is the spend record, which project totals and
  group budgets still count.

## Notes

- The auto-refresh worker and the totals push worker are joined at server
  teardown (the plugin's shutdown hook, after every session has ended and
  before plugin storage is destroyed). An idle exit never finds the refresh
  running (its pending task holds the server until it is done); a stop by
  signal abandons the download in flight, so the join does not wait it out.

## Config check

`/config` checks this plugin's settings after each save and on `c` (docs/PLUGINS.md, `minimal_plugin_check_config`). Each `rate_sources` entry is fetched as the refresh would, without storing anything: it answers, its key is accepted, and the snapshot holds prices in the shape its `format` says ("12 models priced") -- each finding on that entry's `url` or `api_key`.
