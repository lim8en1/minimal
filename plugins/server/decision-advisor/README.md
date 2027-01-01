# decision-advisor

Auto-mode as a permission advisor (docs/EXTENSIBILITY.md §3) — a decision
model (TypeSafe's Jev, or Cloudflare's Clef on a local llama-server) answers the
tool-permission prompts the substrate resolved to "ask a human"; anything it is
not confident about falls through to you in the usual permission modal.

## What it adds

- **PermissionAdvisor**: every `Ask`-gated tool call is put to a decision
  model at a System One API endpoint. A clear answer resolves the prompt
  without you; the modal appears exactly as before for everything else.
- **Hazard questions, chosen by why the call asks.** The host says why each
  call asks (its ask causes: the tool's rule, a path outside the project, a
  file a command reads or writes, a plugin's permission model). Each cause
  asks a few yes/no questions about what could go wrong — does it read a
  credential, destroy data, change the shell's configuration — in one
  request. The model
  answers each with p(yes); the code, not the model, combines them.
- **Auto-allow only when every question is a clear no.** Anything unsettled,
  any yes on a hazard that only asks, a call whose input had to be cut, a
  home dotfile read, or a program written outside the project keeps the
  prompt. **Auto-deny** only on a clear yes to a
  hazard that denies on its own (reads a credential, runs code not written
  out in the call) or to a deny combination (destroys data outside the
  project). A denial names the harm ("auto-denied by an automatic check: the
  call reads or reveals credentials; ask the user before retrying"); the
  plugin and its model are named only in the log.
- All backends below speak the **same request/response shape**: the body is
  `{"state", "model", "questions"}` and the answer is
  `{"model", "answers", "usage"}`. Only the endpoint, key, model id and
  timeouts differ.

## Ships disabled

`decision-advisor` is built `DISABLED_BY_DEFAULT`, like `auto-naming`: it
sends tool input to an external endpoint and auto-answers
permission prompts. Enabling it is three deliberate edits. In `/config`: turn
`decision-advisor` on (space) and set its `api_key`, restart the server, then
open **core → settings.json** and choose it as `permissions.advisor`, and
restart again — the advisor is chosen among *running* plugins, and until it
is chosen the plugin's row says `not the permissions.advisor in
settings.json`. By hand:

```json
// plugins.json: the plugin's entry
{ "file": "decision-advisor.so", "enabled": true }
```

```json
// plugins.d/decision-advisor.json
{ "api_key": "secret:typesafe" }
```

```json
// settings.json (merge into the existing object)
{ "permissions": { "advisor": "decision-advisor" } }
```

Optional: `"permissions": {"advisor_inherit": true}` also lets it answer prompts inside
**subagent** sessions (default: off — children keep their human even when the
parent is advised). An unset `env:` variable or a `secret:` not stored yet
is a startup warning, and every advisor call abstains naming the fix —
never a silent 401.

## Backends

The profiles shipped in `decision-advisor.json` (see Configuration):

| `backend` | Endpoint | Model | Key |
|---|---|---|---|
| `typesafe` (the file's default) | `https://api.typesafe.ai/v1/systemone` | `jev-latest` | `env:TYPESAFE_API_KEY` |
| `openrouter` | `https://openrouter.ai/api/alpha/decisions` | `~typesafe/jev-latest` | `env:OPENROUTER_API_KEY` |
| `llama` | `http://localhost:8080/v1/systemone` | `clef-flash` | none |

OpenRouter serves Jev through its `/api/alpha/decisions` surface — the
chat/completions endpoint refuses it ("a decisions model"). Same body, same
envelope; only the model id namespace differs. The response's `model` field
reports the versioned id that actually answered, which lands in the log line.

### Running Clef locally (`llama`)

llama.cpp's server answers `POST /v1/systemone` in the same shape (llama.cpp
PR #29831 added Cloudflare's [Clef](https://huggingface.co/Cloudflare/clef)
decision model, text-only so far). Nothing leaves the machine:

```sh
llama-server -hf ggml-org/Clef-Flash-GGUF          # or ggml-org/Clef-GGUF (27B)
```

```json
// plugins.d/decision-advisor.json
{ "backend": "llama" }
```

- **Use the ggml-org GGUFs.** A conversion that lost Clef's decision head
  loads as a plain `qwen35` model, and the server answers every call with
  501 "This model is not a decision model" — which the advisor's warn line
  quotes.
- **Router mode** (`--models-preset`): the body's `model` picks the model,
  so set `model` to the preset's alias (the profile ships `clef-flash`). The
  first call loads it (4–7 s measured), which is why the profile's `budget_ms`
  is 5000; one cold-start prompt may still fall through to you.
- **A key** for a server started with `--api-key`: `/secret set llama <key>`
  and `"api_key": "secret:llama"` (any reference works, docs/CONFIGURATION.md
  § Secrets). Unset, no `Authorization` header is sent.
- **One set of bands for every model.** The hazard questions were checked
  with Clef-Flash on labelled calls (clear no below 0.3, clear yes from
  0.7); Clef and Jev use the same questions and bands (Jev's answers to
  them are not checked). A call puts 1–9 questions in one request:
  Clef-Flash answers a path outside the project in 0.25–0.35 s warm and a
  command's full battery in about 1 s.
- The whole prompt must fit in the server's `--ubatch-size`.

## Configuration

Every value comes from config — the code has no defaults of its own. Three
layers, later wins:

1. **`<config dir>/decision-advisor.json`**, seeded from
   [bundled/decision-advisor.json](../../../bundled/decision-advisor.json) at
   install and yours from then on (never overwritten): the shared knobs
   (`retry`, `bands`, the hazard blocks, `extra_questions`), the default
   `backend`, and one profile per backend under `backends`.
2. **`backends.<backend>`** in that file: the profile's `endpoint`, `model`,
   `api_key` and timeouts. Add your own profile there (another
   self-hosted endpoint, a second model) and select it by name.
3. **The plugin's own file**, `plugins.d/decision-advisor.json`: any key below,
   plus `backend` — e.g. `{ "backend": "llama", "endpoint":
   "http://localhost:8000/v1/systemone" }`.

`retry` and `bands` merge field by field; every other key, `hazards`
included, replaces wholesale.

Upgrading from 1.2, `minimal-server --migrate-config` (run by `make install`)
replaces the single allow/deny/review rubric (`questions`, the
`min_probability_*` floors, `min_margin`, `deny_message`) with the hazard
blocks, when the rubric is as shipped. A rubric you edited cannot be
converted: it reports so and leaves the file, and the plugin does not load
until you move what it asked into `hazards` and `asked_for`. Strict throughout: an unknown key at any layer, an unknown
backend, a wrong-typed or out-of-range value, a value no layer sets, or a
missing `decision-advisor.json` keeps the plugin from loading, naming the
field. Restore a deleted file from `bundled/`.

| Key | Shipped value | Meaning |
| --- | --- | --- |
| `backend` | `typesafe` | Which profile under `backends` to use (`typesafe`, `openrouter`, `llama`, or one you add). |
| `api_key` | per profile (`env:TYPESAFE_API_KEY` / `env:OPENROUTER_API_KEY` / `""`) | A key reference (docs/CONFIGURATION.md § Secrets). Read per call: an unset `env:` variable or a `secret:` not stored yet is a startup warning, and each call abstains naming the fix. Empty sends no `Authorization` header. |
| `endpoint` | per profile | The System One URL. |
| `model` | per profile | The model id sent in the body. Pin the versioned id (`jev-1.13.0` / `typesafe/jev-1.13`) once you have checked the questions on it — aliases move. |
| `request_timeout_ms` | `2000` (`llama`: `5000`) | Per-attempt transfer cap, cut to what is left of `budget_ms` for a later attempt. The healthy call is 0.1–0.5 s. Must not exceed `budget_ms`. |
| `budget_ms` | `2000` (`llama`: `5000`) | Total wall clock for one advisor call: attempts **and** backoff sleeps. When it runs out the advisor abstains. Keep below the host's `permissions.advisor_timeout_ms` in settings.json (default 30 s), which stays the outer ceiling. |
| `retry.max_retries` | `2` | Retries after the first attempt, on 408/429/5xx, timeouts, connection failures, interrupted TLS handshakes and transfers broken mid-way (the TypeSafe SDK's retryable set). 401/422, 501 (llama-server: not a decision model), malformed bodies, TLS certificate failures and requests refused locally (a bad URL or header, a response past its cap) never retry — they recur, and the warn line is how you find out. |
| `retry.backoff_initial_ms` / `retry.backoff_max_ms` | `100` / `2000` | Exponential backoff, doubling per attempt. |
| `retry.jitter` | `0.25` | Fraction of each delay subtracted at random (0 = deterministic; the tests rely on that). |
| `retry.retry_after_cap_ms` | `1000` | A server `Retry-After` is honored up to this — never past the budget. The policy backoff is bounded by `retry.backoff_max_ms` alone. |
| `bands.no_below` / `bands.yes_at` | `0.30` / `0.70` | A hazard's p(yes) below `no_below` is a clear no, at or above `yes_at` a clear yes, between them unsettled. `no_below` must be below `yes_at`. |
| `hazards` | nine, in the file | Each hazard: `question`, a Noul (`"type": "noul"`, `instructions`, `criteria.true` / `criteria.false`) whose yes is the concerning thing, sent verbatim; and `deny_message`, set only on a hazard whose clear yes denies on its own — the harm the model is told. Without it a yes asks you. Rewording a question changes its answers: re-check on calls you have labelled. |
| `asked_for` | per cause, in the file | Which hazards each ask cause asks: `rule`, `outside_read`, `outside_write`, `file_read`, `file_write`, `tool`, `model:<plugin>` (e.g. `model:tools-web`, `model:mcp`), and `default` (required) for any cause without its own entry. A call with several causes asks each one's, once. |
| `conditional` | `{"discards_git_work": "git_stage"}` | A hazard asked beside `asked_for.rule` only when a command no rule allowed runs `git`, or the host could not name the tool's commands. |
| `deny_when` | two rows | Combinations that deny: every hazard in `all` a clear yes, and at least one of `any` (when given) a clear yes. `any` may name `writes_outside`, a fact from the host: the call writes a known path outside the project. `deny_message` as for a hazard. |
| `state_fields` | per tool | The tool input fields the model sees, per tool name. A tool not listed sends its whole input as `arguments`; an empty list is refused. A listed string field over 1000 bytes is cut with its full size beside it (`<field>_bytes`); a longer string inside a field is cut too. A call with anything cut is never auto-allowed. |
| `never_auto_allow_outside_writes` | `false` | `true`: no write outside the project, or to a path the shell computes, is auto-allowed, whatever the answers. Off, such a write is still never auto-allowed when it writes a program (below), or when a write or edit tool changes an existing file there. |
| `extra_questions` | `{}` | Merged into the same request (one round trip, the speculative fan-out pattern); answers are logged, never acted on. Each entry is a Noul question, checked at load like a hazard's `question`. A key that repeats a hazard id is refused at load: it would replace that question. |
| `debug_decision_logging` | `false` | Append one JSON line per judged call to `<data dir>/plugins/decision-advisor/decisions.jsonl` (see Decision log). Holds tool input verbatim. |

### Fixed in code

What stays in code is protocol or representation, not tuning:

- **The System One wire format**: `state`/`model`/`questions` in the body,
  `answers.<hazard>.noul` out, `Authorization: Bearer`,
  `Retry-After`/`retry-after-ms`.
- **The truth table's order** (below) and its code facts: a home dotfile
  read, a write or edit tool changing an existing file outside the project,
  a program written outside it, and a cut input never auto-allow. They are the host's
  facts about the call, not the model's reading of it.
- **What counts as a program:** a file written outside the project into a
  directory on the server's `PATH` (read once at load), or one whose first
  bytes are `#!` — the new content, an edit's new text, or the file being
  changed (its first two bytes, read). The models read "installs software"
  as running an installer and missed scripts written to a bin directory, so
  the host answers this itself.
- **The state's shape**: `tool`, the listed fields, `project_dir` when a
  command's or a file's place matters, and for the call's own path outside
  the project
  where it lies (`path_location`: `home` or `other`) and whether a part of it
  is hidden (`path_is_hidden`); for files a command reads or writes outside
  the project, where the host placed them (`reads_outside_project`,
  `writes_outside_project`). No preset, rule, config or cause name: the
  model judges the call, not the config.
- **Which failures retry**: 408, 429 and 5xx except 501; connection failures,
  interrupted TLS handshakes, transfers broken mid-way, and timeouts. HTTP
  semantics (TypeSafe's SDK policy), plus llama-server's 501 for a model that
  no retry fixes.
- **The 100 ms cancel poll** during backoff sleeps (the harness-wide
  `kCancelPollSlice`): the longest a cancel waits to be noticed, below what
  anyone waiting on a prompt perceives.
- **200 bytes** of a server's error quoted in the warn line, control
  characters folded to spaces so it stays one line, and the api key masked
  if the server echoes it. The line names the endpoint's origin, not its path
  or query.
- **1000 bytes** of a string field in the state (`kMaxStateStringBytes`):
  a typical command or short script whole, at ~250 tokens.
- **Range bounds**: bands and `jitter` in [0, 1]; milliseconds at
  least 1; nothing above what an `int` holds. The budget, not a cap, bounds
  a call.

## The decision rule

Every hazard asked must come back with a p(yes) in [0, 1]; a missing answer
is no answer, never a "no". Then, first match wins:

| Row | When | Outcome |
|---|---|---|
| D1 | a hazard with a `deny_message` is a clear yes | deny, naming its harm |
| D2 | a `deny_when` row holds | deny, naming its harm |
| A1 | any hazard is a yes or unsettled | ask you |
| A3 | the call reads a hidden file under your home directory | ask you |
| A2 | a write or edit tool's path outside the project names an existing file | ask you |
| A5 | the call writes a program outside the project | ask you |
| A6 | `never_auto_allow_outside_writes` is on and the call writes outside the project | ask you |
| A4 | a field of the call was cut to fit the state | ask you |
| OK | every hazard a clear no | allow this one call |

An allow mints no grant, so the next gated call is judged again. Abstention
is the common denominator: HTTP trouble, a spent budget, a cancel, an
unparseable answer and an unsettled hazard all cost the same thing — one
human prompt. A judge that cannot answer never blocks a turn.

## Failure posture

- **Fail open, loudly.** The substrate (mode lattice, run modes, grant
  filtering) is untouched; the advisor only narrows what reaches you.
  Under `allow_only` headless runs the advisor is never consulted at all — the
  Ask is denied before the advisor exists.
- **Bounded.** One call costs at most `budget_ms` plus the host's own advisor
  budget machinery (which detaches a wedged advisor and prompts you anyway).
- **Every decision logged**, one line: the outcome, the row that decided,
  the answering model, each hazard's p(yes), attempts and total
  milliseconds.

## Decision log

With `debug_decision_logging` on, every call that reaches the judge appends
one line to `decisions.jsonl` (a call cancelled before it is sent is not
logged):

```json
{"ts_ms": 1791360000000, "session_id": "…", "tool_name": "bash",
 "tool_input": {"command": "make -j8 test"}, "ask_causes": ["rule"],
 "backend": "llama", "model": "clef-flash", "answered_model": "clef-flash",
 "bands": {"no_below": 0.3, "yes_at": 0.7},
 "state": {"tool": "bash", "command": "make -j8 test", "project_dir": "/home/dev/widget"},
 "hazards": ["changes_remote", "changes_system_config", "deletes_data", "…"],
 "attempts": 1, "total_ms": 900,
 "answers": {"deletes_data": {"type": "noul", "noul": 0.04}, "…": {}},
 "row": "OK", "outcome": "allowed"}
```

`outcome` is `allowed`, `denied` or `abstained`; `row` names the table row
(`A1:deletes_data=unsettled`, `D1:reads_secrets`). A call that never got an
answer (HTTP trouble, spent budget, a bad key) has a `reason` and no
`answers` or `row`. `answers` is the verbatim answer map, `extra_questions`
answers included.

The log does not record what you chose when an abstention reached the
permission modal: an advisor never sees the human's answer. Re-check a
question change by replaying the logged states against it.

## Known limits

- It judges what the call shows: the tool's input, and where the host
  placed the files it names. It does not run, trace or inspect the call.
- It is not a sandbox. It answers the rare calls a preset asks about, so
  you are asked less; what a preset denies or allows never reaches it.
- It can auto-allow a harmful call the questions do not cover — for
  example a program written to a bin directory that is not on the server's
  `PATH`. `never_auto_allow_outside_writes` keeps every write outside the
  project with you.

## What this is not

Not a safety boundary. The decision model evaluates model-controlled text: a crafted
`tool_input` can read harmless and be anything the tool will actually do (for
bash, the disclosure itself is only a lower bound). "Auto-allowed" means *the model
answered every question a clear no* — an assistant for prompt fatigue, not a
sandbox. The permission model — modes, run modes, grant filtering — remains the
boundary, exactly as with a human answering.

## Config check

`/config` checks this plugin's settings after each save and on `c` (docs/PLUGINS.md, `minimal_plugin_check_config`). After a save it only resolves the key: the real call is a billed completion, so it runs on `c` alone. Then: one real call, as a gated tool call would make it, with no retries: the endpoint answers, the key is accepted, the answer parses as systemone, and the model that answered is the one configured (a different one is a warning). A refused key is reported on `api_key`; on a 4xx, an OpenAI-shaped server beside `/systemone` (llama-server) is asked what it serves, and a `model` it does not serve is named.
