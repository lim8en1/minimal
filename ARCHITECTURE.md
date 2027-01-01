# minimal — Architecture

Local-first, memory/CPU-efficient, extensible plugin-based agent harness (general-purpose; the bundled plugins make a coding agent). C++ server/TUI-client split over gRPC. Distributed to a team and public on GitHub — not a single-user personal tool, which shapes the decisions marked *(distribution)* below.

**Product philosophy: build-it-yourself, customize-as-much-as-you-want.** Core owns *mechanisms* and the minimum default needed to function; nearly everything interesting ships as a **plugin using the same shape a third-party plugin would**. Read/write/edit/bash, the OpenAI provider, and the built-in commands are all bundled plugins, not privileged code paths.

## Goals

- Low memory/CPU footprint; must handle 512k–1M token conversation histories without holding full history in memory or re-rendering it.
- Read/write/edit/bash tools, an MCP client (a bundled plugin pair), skills, agent presets ("declarations" — config bundles, not subagents), signal channels (external event ingress + cross-session messaging — see § *Signals*), an extensible `/`-command system, and a native plugin mechanism on both server and client.

## Distribution

- **License: Apache 2.0.**
- **Server topology: local-only, one server per user.** Each team member installs and runs the binary on their own machine — no shared/remote server in v1. This is a *security* assumption, not just a deployment default: the bash tool, path confinement, and permission checker all assume the server acts on behalf of one trusted local user on their own filesystem. A shared/remote server (multiple people connecting to one instance) would need per-connection auth and real containment around tools, which minimal does not have (§ *Permission model*, "Command patterns are not a sandbox"), and is explicitly out of scope until revisited. A single local server does serve multiple concurrent clients.
- **Dependency management**: vcpkg manifest mode (`vcpkg.json`) so `cmake --build .` works for any contributor without bespoke local setup. All of grpc, protobuf, curl, sqlite3, nlohmann-json, ftxui, yaml-cpp, md4c, tree-sitter (core), re2, spdlog, and catch2 are present in the registry — verified, not assumed. The curated `tree-sitter-<lang>` **grammars** are vendored via `FetchContent`, since vcpkg packages the core library but not the per-language parsers — the set in `cmake/TreeSitterGrammars.cmake` (bash, C++, Go, JavaScript, JSON, Python, Rust, TypeScript, YAML) serves the client's highlighter, and `tree-sitter-bash` is also the bash tool's command scanner.
- **Config paths must be platform-aware** — see Config section below.

## Repository layout

```
minimal/
  CMakeLists.txt  CMakePresets.json  Makefile  vcpkg.json   # vcpkg manifest mode
  ARCHITECTURE.md  LICENSE  .gitignore
  cmake/                      # SeedConfig (the copy: never overwrites an existing file),
                              #   MinimalPlugins (minimal_add_plugin), MigrateConfig, ...
  docs/                       # design notes beyond this file
  proto/minimal/v1/{common,session_service}.proto
  scripts/                    # the SDK header lists and the checks the build enforces
  templates/                  # what scripts/new-plugin.sh scaffolds a plugin from
  examples/                   # copyable agents, prompts, skills, commands -- not seeded
  plugins/                    # bundled plugin IMPLEMENTATIONS -- what the harness loads;
                              #   docs/PLUGINS.md lists every one
    server/                       # tools-* and tool-ask, provider-openai + its openai-*
                                  #   dialects, provider-anthropic, search-* backends,
                                  #   commands-core, commands-md, mcp, skills, memory,
                                  #   project-context, signals-message, cost-tracker, ...
    client/                       # all presentation: chat-view, chat-renderers,
                                  #   markdown-md4c, syntax-grammars, consent-prompts,
                                  #   prompt-editor, ui-kit, tab-bar, the pickers, ...
  bundled/                    # non-code assets that ship WITH the binary: all of it is
                              #   copied into the config dir by `cmake --install`, never
                              #   read from here at runtime, never compiled in
    agents/*.md  prompts/*.md  skills/  commands/  themes/
    settings.json  providers.json  providers.example.json
    hooks.json  hooks.example.json  keybindings.json
    cost-rates.json  decision-advisor.json   # cost-tracker's, decision-advisor's data
  src/                        # the harness ITSELF
    common/                   # shared by server AND client
      config_paths.{hpp,cpp}      # the client reads themes/ + keybindings.json too
      abi_tag.{hpp,cpp}           # both plugin loaders must compute an identical tag
      bundled_assets.{hpp,cpp}    # executable-relative lookup -- PLUGINS ONLY
      model_ref.{hpp,cpp}         # <provider>/<model>; the client validates one too
      plugins/                    # plugins.json/plugins.d parsing, NameTable
      config_reader, policy, ...  # utilities both sides (and their plugins) use
    server/
      agent/    # agent_loop, session, session_registry, compaction, signal_router,
                #   context contributors, gates and guards, the core-provided
                #   services, child_sessions (core.child_sessions: the child-session seam)
      llm/      # unified model, provider iface, model and metadata catalogs, variant params
      net/      # http_client, sse_parser
      tools/    # Tool iface, registry, executor, permission spec/model/advisor, path_confinement
      policy/   # the permission lattice and pattern matching
      preset/   # agent preset frontmatter and registry
      commands/ # Command iface, registry, dispatcher, project command source
      hooks/    # hook points + dispatcher + shell-action executor;
                #   core owns the mechanism, plugins contribute points
      plugins/  # the plugin HOST: loader, plugin_abi.h, name/collision resolution,
                #   plugin_storage (per-plugin KV), plugin_rpc (PluginCall dispatch),
                #   the plugin config endpoint. Harness code -- distinct from the
                #   top-level plugins/, which is what gets loaded.
      rpc/      # SessionService impl, server, pending_requests, event_broadcaster,
                #   wire_permission_checker, proto_convert
      config/   # loaders (config_bundle), frontmatter, providers, secrets, project trust
      sidecar/  # child-process core plugins build on (docs/PLUGINS.md, "The sidecar core")
      startup/  # sanity_check, config_migration (--migrate-config)
      lifetime/ # pending tasks (core.pending_tasks): background work holds the server up
      session/  # SQLite store, migrations, SessionReader, message_codec, ulid
      store/    # file lock and SQLite helpers both stores share
    client/
      view/     # frame_renderer, modal host and stack, prompt_host, status_bar, tab_activity
      render/   # syntax_highlighter, theme, wrapped lines
      plugins/  # client plugin host: loader, registries, host seams; include/.../sdk is the SDK
      session_client.{hpp,cpp}  state.cpp  tui_app.cpp  headless.cpp
  tests/
    sdk/include/minimal/testing/  # the test SDK: fakes a plugin's own tests may use
    support/                  # in-tree fakes and fixtures -- minimal::test_support
```

`common/` is narrowly justified rather than a catch-all: the client resolves the *same* config directory as the server (it reads `themes/*.json` and `keybindings.json`), both plugin loaders must compute an identical ABI tag and run one collision mechanism (`NameTable`), and both parse the same plugin-config shapes. Beyond that it holds small utilities, most of them on the SDK lists; a few are still used by one side only (`periodic_task`, some of `policy.hpp`) and could move.

**`plugins/` is a top-level peer of `src/`, not a subdirectory of it.** Bundled plugins are not part of the server or client binary — they are separate `.so` artifacts, categorically identical to a third-party plugin and differing only in who publishes them. Nesting them under `src/server/` would assert a containment the linkage specifically avoids (plugins link core's shared library like any consumer; they are never linked into the binary — § *Server plugins*). The plugin *host* — loader, ABI header, registries — is genuinely harness code and lives at `src/server/plugins/` and `src/client/plugins/`. Two directories, two meanings: what loads, and what is loaded.

## Testing

Catch2, deliberately without a mocking framework. **The design already makes fakes cheap** — `LlmProvider` is two methods, `PermissionChecker` / `ConfirmationBroker` / `MentionResolver` are one each — so hand-written fakes suffice, and that property is worth protecting: an interface that needs GMock to test is an interface that grew too big.

Four tiers, in value order:

1. **Pure logic**, no I/O or network: `path_confinement` (security-critical — `..`, symlink escape, encoded traversal, embedded NUL), the `most_restrictive` lattice and the permission layering (spec defaults, operator and preset slices, pattern winners), `SseParser` frame-splitting across write-callback boundaries, frontmatter parsing, alias/collision resolution, compaction boundary snapping to tool-call pairs, occupancy-vs-cumulative token accounting, the `hooks.json` parse ladder and hook filter semantics.
2. **Agent loop against a scripted `FakeLlmProvider`**: the full tool-call cycle, retry-on-`is_retryable`, cancellation, compaction trigger, subagent blocking and non-blocking paths, `max_tokens` surfacing. Deterministic, no network.
3. **Tools against a temp `project_root`**: read/write/edit on a tmpdir; bash pipelines and redirection, the cwd/env state round-trip through the shell's side channel, command disclosure and grant conjunction, timeout/killpg, bounded reaping, and cancellation behavior. The hook shell-action ladder lives here too (exit 0/2/other against real `/bin/sh`), as do the `core.pre_tool_use` veto seams in `ToolExecutor` and the prompt veto at the session worker.
4. **End-to-end**: server plus the headless `minimal run` client over a real gRPC channel on a unix socket. The `minimal run` client is the natural E2E harness — a second reason to build it before the TUI. Covers the turn round-trip, the permission round-trip in both directions, a grant silencing the second prompt, `AllowOnly` auto-deny, stream-close termination, the server's idle exit once nothing holds it, and a `core.pre_tool_use` hook denying a real bash tool call over the wire.

**Tests whose failure mode is a hang need a deadline, and `std::async` cannot provide one** — the future it returns blocks in its destructor until the task completes, so a wedged worker takes the whole suite down and reports nothing. `tests/support/deadline.hpp` runs the work on a detached thread with refcounted state instead, so an abandoned thread is leaked rather than joined. The caller's obligation is that the callable owns everything it touches.

The same trap exists on the client side of a bidi stream: gRPC's sync API blocks in `Write()` when the peer is not reading, so a client that calls `Finish()` with events still queued deadlocks both sides. Read to end of stream first.

Not unit-tested: FTXUI render output (visual, low yield) and live provider calls.

The fakes a plugin's own tests need -- the providers, the permission checkers and policies, `FakeTool`, `TempDir`, the FTXUI harness -- are the **test SDK** (`tests/sdk/include/minimal/testing/`, listed in `scripts/test_sdk_headers.txt`): header-only, framework-free and closed over the SDK, so a user plugin's test (`minimal_add_user_plugin_test`) uses the same fakes as core's tests (docs/PLUGINS.md, "Testing a plugin"). `tests/support/` (`minimal::test_support`) holds the rest, the in-tree fakes of core internals (the history store, the recording commands) and the harness fixtures, over the test SDK. Neither is installed or exported; plugins build in this tree.

## Policy constants

**No literal hides a judgment call.** Every number in the code is one of:

1. **An external fact** — a protocol value, POSIX convention, file mode, exit code (`127`, `0600`, `$1..$9`). Stays where it is used, marked `// NOLINT(readability-magic-numbers): <source>` — the marker is the citation. A header that is the home of a whole encoding (`utf8.hpp`, `units.hpp`) wraps it in `NOLINTBEGIN`/`NOLINTEND` instead.
2. **A derivation** — written as the derivation (`kArguments.size()`, `std::numeric_limits<int>::max() / 1000`), next to what it derives from. The expression is the justification. Units are never bare: sizes are `count * common::kMiB` (`minimal/common/units.hpp`), durations are `std::chrono` or `common::MillisToSeconds`/`SecondsToMillis` (`minimal/common/clock.hpp`) — the count stays visible as the judgment call it is.
3. **A policy choice** — a default, cap, timeout, grace, budget: a value someone picked. Lives in the unit's `policy.hpp` (`plugins/<side>/<plugin>/policy.hpp`; a core subsystem's own), never inline. A unit whose policy many files read splits it by topic (`<topic>_policy.hpp`, as the client core does), so a header includes only the topic it names and a new constant recompiles only that topic's readers; likewise a constant a widely included header defaults to goes in a topic file beside it (e.g. `common/net_policy.hpp`), so a new entry in `policy.hpp` recompiles only what reads that file.
4. **A "none" sentinel** — not a big number standing in for infinity. Model "no limit" explicitly (`0` where the consumer defines it, `std::optional`).
5. **None of the above** — delete it.

**A `policy.hpp` entry carries:** a name with its unit (`kDefaultTimeoutSeconds`, `kStderrCapBytes`); a comment saying why this value — what it admits, what it stops, and what is only a guess; nothing else. A value a config key overrides is the key's default, read through `config_reader` from the same constant; docs state the default but code comments never repeat the number. A ceiling with no reason beyond "seemed generous" is not policy — drop it and let the type's range bound it.

**Promotion, not copies.** When a second unit needs the same concept, it moves to an SDK header beside the mechanism it parameterizes (`agent::kEstimatedBytesPerToken` sits with `estimate_tokens`), and both use it. Two plugins carrying their own value for one concept is a defect.

**Enforced.** `ctest -R policy_constants` runs `scripts/check_policy_constants.py`: clang-tidy's `readability-magic-numbers` (`.clang-tidy`) for bare literals, plus a pass for what clang-tidy exempts -- a `const`/`constexpr` name initialized with a number, or a bare `kMiB`-style size, outside a `*policy.hpp`. `--tsv` / `--markdown FILE` list the hits by unit. clang-tidy's results are cached per translation unit in `build/policy-constants-cache/`, keyed by the content of every file the unit includes, so a rerun re-checks only what changed.

## High-level architecture

- **Server** (C++): owns the agent turn loop, tool-calling machinery, skills, LLM provider dispatch, session persistence, command dispatch, plugin loading.
- **TUI client** (C++, FTXUI): renders streamed conversation events; virtualizes the scroll window against the server's SQLite-backed session store rather than holding full history in memory.
- **Headless client** (`minimal run`): a second, non-interactive client against the same service — see "Non-interactive client".
- **Transport**: gRPC. `proto/minimal/v1/{common,session_service}.proto` defines `SessionService`: a `stream ClientEvent -> stream ServerEvent` bidirectional `OpenSession` RPC carries user turns, streamed model output, and permission/confirmation/command round-trips, multiplexed on one connection per open session — bidi specifically because tool-permission gating and command confirmation both need to pause server-side execution mid-turn, ask the client a question, and block until answered. `PermissionRequest`/`ConfirmationRequest` are server-generated and carry a `request_id` the client echoes back. Scrollback (`GetMessages`, keyset-paginated by `seq`), session lifecycle (`ListSessions`/`GetSession`/`CreateSession`), the status watch (`WatchSessions`, § Subagents), path suggestion (`SuggestPaths`), and the generic plugin channel (`PluginCall`/`PluginSubscribe`) are separate unary/streaming RPCs, deliberately outside the bidi stream so paging through a 512k–1M-token history never competes with live turn traffic. The client never sees `ChatRequest` (tools, system prompt, sampling parameters) — that's assembled server-side from the active agent preset each turn.
- **Attach vs resume, and multiple clients.** Opening a session id means one of two verbs. *Attach* (`OpenSession` naming a LIVE session) is pub/sub: N streams may subscribe to one session simultaneously — the `EventBroadcaster` owns the fan-out, one bounded drop-oldest queue per subscriber, backlog-seeding the first and handing later ones a one-time `resync_required` notice — so a second TUI (or a startup `--resume SESSION_ID` against a still-running headless session) simply joins; permission/confirmation questions fan out to every subscriber and the first echoed `request_id` wins. *Resume* (`CreateSession` carrying a session_id for a session NOT in the registry) revives the stored transcript into a new `Session` and is exclusive, because two live `Session` objects on one transcript would interleave appends. An open session that is detached and quiescent (the reaper's rule, § Session lifetime) is closed first (`SessionRegistry::ReleaseForResume`) — it holds nothing the transcript does not, and without this a finished headless run (`minimal run` only detaches) could not be resumed until the reaper or the idle exit collected it; an attached or busy one is refused with `ALREADY_EXISTS`, and `minimal run --resume ID` answers that refusal by attaching to the live session and submitting its turn there (below, "Non-interactive client").

**Attach modes: driver and observer** (`Attach.mode`). A *driver* (the default, and what a client that sends no mode is) takes part: turns, commands, prompt answers, the session's end; it is what "attached" means to a resume, to the reaper's detached-idle rule and to the initial-attach guard. An *observer* only watches. It is a watcher subscription on the broadcaster (`SubscribeObserver`: a late-attach resync -- carrying `turn_in_flight` and the full `ResyncSnapshot`, `last_seq` included, exactly as a driver's, which the TUI's mid-turn attach depends on; a follow's "resumed" notice too, whose `turns_completed` counts the turns the resumed instance finished before the stream joined it -- never the backlog the next driver is owed) and tells the session nothing (`NotifyAttached` is a driver's), so it never makes a resume refuse, never keeps the reaper from a finished run, and does not meet the attach obligation toward an owned run. Every write it sends is refused on its own stream: an `ErrorEvent` (a turn's carrying its `request_id`), a command's or a core switch's (`SetAgentPreset`, `SetModel`) an ERROR `CommandResult` under its id, a TERMINATE with an `ErrorEvent` too; a refusal its instance can no longer take (it ended, and the stream is waiting to follow a resume) is held and delivered on the instance it follows, or ahead of the end -- only a detach is an observer's to send. It gets prompts like any subscriber, for display; answering one is a write. It still holds the server process up (`AttachedClientSlot`, like any client). A later `Attach{DRIVER}` on its stream promotes it in place (`EventBroadcaster::Promote` moves the handle under the publish lock, so no event is seen twice or lost; `NotifyAttached` then counts it): the TUI's first input on a watching tab is that event and its write, back to back on one stream. A driver never demotes. **An observer follows a resume.** When a resume releases the session it watches, the stream is not ended: its writer holds the old instance's `SessionEndedEvent` back, waits on the registry for the instance the resume opens under the same id (`AwaitReopened`: while the id is reserved -- the handoff, the construction -- bounded by `kObserverFollowWait`), subscribes to it as an observer with a `ResyncRequiredEvent("resumed")`, and sends its metadata and open prompts, as a fresh attach gets. An end that is final (no reservation left, the resume failed, the wait ran out) is delivered as usual. Following in the server beats ending the stream with a "resumed elsewhere" event for the client to re-attach on: the events between the two instances are the transcript's either way (the resync says so), and no client -- the TUI, `minimal watch`, a plugin -- needs a retry loop of its own. The client picks the verb from `is_live` (`ListSessions`/`GetSession`), falling back from attach to resume when liveness went stale. Child-session rows surface in `ListSessions` / `GetSession` like any launched run (`launched_by_session_id`, `root_session_id`, `depth`); a stored one resumes like any session, at its stored place, and a live one can be attached into its parent's tab group — what the TUI startup `--resume` does for every `is_live` child session below the target session, picked out of one `ListSessions{root_session_id}` listing of its unit by launch links, level by level.
- **Project/binary name**: `minimal`.

## Concurrency model — `src/server/rpc/`

Foundational, and the thing every "blocks until answered" interface elsewhere in this doc silently depends on (`PermissionChecker::check`, `ConfirmationBroker::RequestConfirmation`, a blocking `spawn_subagent` call). Designing those components in isolation hid a guaranteed deadlock: gRPC's sync API gives one thread per RPC, so an agent loop running on the `OpenSession` handler thread would have `check()` block that thread waiting for a `PermissionResponse` that can only arrive via `Read()` — on the very thread it just blocked.

**Three threads per open session:**

| Thread | Owns | Blocking behavior |
|---|---|---|
| **Reader** — the gRPC handler thread itself | the `stream->Read()` loop | Never blocks on anything but `Read()`. Dispatches each `ClientEvent` and immediately returns to reading. |
| **Worker** — one per session | the agent loop, permission gating, compaction; plus the per-session tool pool it drives | Blocks freely: permission waits, LLM calls, bash subprocesses, pool backpressure. |
| **Writer** — one per attached stream | `stream->Write()`, and is its **only** caller | Blocks on the outbound queue. |

Parallel tool execution adds pool threads UNDER the worker (one pool per session, width-capped by `tools.max_parallel_tool_calls`): they run only `ToolExecutor::Execute` — no gating, no provider calls, no history mutation — and the worker joins them before appending the round's results. See "Tool dispatch is parallel" below.

gRPC permits one concurrent reader and one concurrent writer on a `ServerReaderWriter`, but **not** concurrent `Write()` calls. Four independent sources produce outbound events (agent loop, subagent completion, background task events, commands running beside a turn), so a single writer draining one queue is required — a mutex at each call site would be slower *and* easier to get wrong. Background task events are the one source that is *never* the worker (watcher threads emit them); under overload a stalled subscriber drops its own oldest events rather than anyone blocking (the injected result is the authoritative record, so the loss is display-only).

**The outbound queue belongs to the `Session`, not to the stream.** Events produced before a client attaches buffer instead of being dropped — this is what lets a subagent's loop start producing events before a client attaches to it (see Subagents), and means the worker never has to know whether anyone is currently listening.

`OpenSession` attaches a writer to the named session's queue and flushes the backlog.

**Attach happens on the first `ClientEvent`, not at connection setup.** `OpenSession` carries no request message, and `session_id` rides on every `ClientEvent` rather than on stream metadata — so the stream is *named* by its first inbound message. The initial-attach guard therefore covers the window from `CreateSession` until that first event arrives, which makes it a function of client latency rather than of connect time.

**`TurnCompletedEvent` is the end-of-turn signal**, and the stream stays open across it. Nothing else can serve: a turn makes one provider call per tool round, so `stop_reason` arrives several times before the turn is actually finished. Without an explicit terminator a single-turn client cannot know when to half-close, and both sides block — the client waiting for output that will never come, the server waiting for a turn that will never be sent. An interactive client never notices, because a human decides when to stop; `minimal run` has no human, which is why building it first is what found this. It is emitted on **every** exit path including failures, since a client that learns a turn ended only by seeing it succeed hangs on every error.

**Session lifetime**: a bare stream close **detaches** the session (S5); it keeps running and its transcript keeps growing in SQLite. Explicit termination is `EndSession{TERMINATE}`, or the idle reaper collecting a fully quiescent detached session — see "Session lifetime" below, including what that costs `PendingRequests`.

**Both session queues are bounded, by different rules.** The outbound side is `rpc::EventBroadcaster` (S5.1): one drop-oldest queue PER SUBSCRIBER, capped at 65,536 events and 64 MiB of protobuf bytes each (a count-only bound does not bound RAM when one event can carry megabytes). `Publish` never blocks the session worker — a full or absent subscriber drops its own oldest and gets a `ResyncRequiredEvent`, so the session's progress is never gated on any one subscriber draining; the durable record is the transcript in SQLite, these queues are ephemeral. A resync is a REPLACE, never a delta: the client refetches the newest transcript page in place of its window (a rewind inside the gap reuses seqs, so nothing held is trustworthy by seq), and replaces its turn state, its commands in flight, its queued-turn echoes and its open prompts from the notice — `turn_in_flight` stamped where the notice sits in the stream, the rest (`ResyncSnapshot`) filled by the stream's writer as it delivers the notice, which also replays every open prompt behind it so a dropped `PermissionRequest` never parks the worker on a question no client sees. The session's *work* queue (turns + mutating commands) caps at 32 items and REFUSES beyond that, answering each refusal on the wire — one turn can run for minutes, so an unbounded work queue let a client enqueue transcript-sized turns faster than the worker consumed them, growing memory without limit.

**Cancel needs no queue unwedge any more.** The worst state the *original* outbound queue could reach — a worker parked in a blocking `Push` behind a stalled-but-connected client, with cancel unable to reach it — was why `EventQueue` grew drop-mode latching (`AbortWaitingProducers`) and terminal pushes (`PushTerminal`). The `EventBroadcaster` retired that state: `Publish` is drop-oldest and never blocks, so **no producer can be parked on a full subscriber queue for a cancel to reach** (`Session::Cancel` records exactly this at `agent/session.cpp`). `CancelTurn` reaches the worker through three mechanisms — the cancel GENERATION bump, the turn's `CancelToken`s (which wake tools parked on condition variables, e.g. an MCP call), and `PendingRequests::CancelAll` (which wakes a worker parked on a permission/confirmation/ask prompt). The drop-mode machinery that once supported the blocking sink (`PushTerminal`, `AbortWaitingProducers` on `common/EventQueue`) has been **deleted** — no production caller survived the broadcaster.

**Termination runs in a fixed order, and the order is the invariant.** `Terminate` performs exactly five steps — fire the cancel tokens and `PendingRequests::Shutdown()` → close the injection queue → publish the terminal `SessionEndedEvent` → `transport_->Close()` → join the worker — and each step exists to wake a worker parked at one specific spot, or to close a channel, before the next step can strand it there:

- **Tokens + `Shutdown()` first** — a worker parked in `Registration::AwaitResponse()` (an unasked permission or confirmation question) is woken only by `Shutdown`; it is the one park in the teardown chain that nothing else can wake. The park lives in `WirePermissionChecker::check` (`wire_permission_checker.cpp`), whose publish side can no longer wedge (the broadcaster never blocks — the old two-file dependency on this ordering is gone); the ordering itself is `Session::Terminate` (`agent/session.cpp`). No comment inside either file alone can keep the remaining dependency correct, which is why the order is recorded here as well as at both code sites.
- **`SessionEndedEvent` before the transport close** — a session terminated server-side while a client is attached (a child killed by a cancelled blocking spawn, a reaper eviction) must announce itself: the client has to be able to distinguish "killed" from "finished quietly", and before this event the attached stream simply went silent. Publishing cannot stall `Terminate`: the sink never blocks and cannot refuse for capacity — the only refusal is an already-closed broadcaster.
- **Transport close before the join** — every subscriber queue closes drain-first, so each attached writer delivers what it holds (the `SessionEndedEvent` among it) and then unwinds; the worker cannot be parked on a full queue any more (the sink never blocks), so the join cannot deadlock the way the old blocking-Push design feared.
- **The join now has the tool pool in its chain** (worker → pool). Two facts keep that safe: pool tasks never park in `PendingRequests` (gate-then-run — the checker is only ever met on the worker, which `Shutdown()` covers), and they only ever block on deadline-bounded tool execution, which the cancel token wakes. Swapping gate-then-run for concurrent permission checks would put an un-wakeable park inside this join chain.

- Swapping the tokens/`Shutdown()` step with a later one deadlocks the worker on an unasked question; the failure leaves the join hanging with the test suite still green, since only an E2E termination with a mid-turn `Ask` exercises the window. (The old second hazard — a join wedged behind a full outbound queue — retired with the blocking sink; what keeps it retired is the broadcaster's never-blocks invariant, not this ordering.)

**Inbound dispatch** (reader thread — every branch is non-blocking):

| `ClientEvent` | Action |
|---|---|
| `UserChatTurn` | Push onto the session's turn queue; wake the worker. |
| `CommandInvocation` | A command that runs beside the turn (`RunsBesideTurnFor`, and no confirmation to ask) → post to the bounded command pool (never a detached per-command thread: unbounded thread pileup under flood, and a shutdown window where a task outlives the registries it borrows); anything else → queue for the worker at a turn boundary. Refusals — pool saturated, work queue full — are ANSWERED on the wire, never dropped: silence on a `request_id` is a client hang. |
| `RewindRequest` | Queue for the worker at a turn boundary, like a mutating command — a rewind must never land between a `tool_use` and its `tool_result`. Refusals (invalid target, backlog full, malformed) are answered with an `ErrorEvent`, never silence; success answers with `SessionRewoundEvent` (§ *Session traversal*). |
| `SetAgentPreset` / `SetModel` | Queue for the worker like a mutating command (`QueuedSelection`): the switch lands at a turn boundary in stream order, so one sent just before a turn applies to it. The worker runs core's switch (`commands/session_selection.hpp`, the same path commands-core's `/agent` and `/model` take) and answers the request_id with a `CommandResult`; one that applied also emits `SessionMetadataEvent`. Core's verb, not a command: the TUI applies a staged pick through it, so a picker works with commands-core disabled. |
| `PermissionResponse` / `ConfirmationResponse` | `PendingRequests::Resolve(request_id, typed answer)` — signals the blocked worker. |
| `CancelTurn` | Bump the session's cancel GENERATION (see Cancellation), fire the turn's `CancelToken`s (waking tools parked on condition variables), move the permission advisor's cancel generation (each advisor check keeps the turn base it began with, so an advise thread the cancel abandoned stays cancelled after the next turn begins), and `PendingRequests::CancelAll` — which ends the TURN, deliberately unlike Terminate's permanent `Shutdown` (`pending_requests.hpp` explains the deny-lock a permanent cancel once caused). A tool's prompt (permission, plugin prompt) registers turn-scoped: `Register` asks the session's `IsCancelled` under the lock `CancelAll` takes, and the generation moves first, so a cancel landing between a cancel check and the registration refuses the prompt instead of parking it on a finished turn. A command's confirmation is not turn-scoped: a command may run off the worker. No queue unwedge is involved: the outbound sink is drop-oldest and never blocks, so no producer can be parked on a full subscriber queue for the cancel to reach. |

```cpp
// src/server/rpc/pending_requests.hpp

// WHAT AN ANSWER IS, made a type. Two brokers share one PendingRequests (the
// permission checker and the confirmation broker); a bare string payload kept
// them apart only by convention. With the variant, a cross-delivered answer is
// structurally unreadable at the waiter instead of merely failing to parse
// there. The "perm-"/"confirm-" id prefixes remain as diagnostics; they are no
// longer load-bearing.
struct PermissionAnswer    { PermissionDecision decision; std::vector<std::string> granted_keys;
                             std::string deny_message; bool stop_turn; };  // grants filtered on the worker
struct ConfirmationAnswer  { std::string chosen_option; };
struct PluginPromptAnswer  { PromptOutcome outcome; std::string answer_json; };
using PendingAnswer = std::variant<PermissionAnswer, ConfirmationAnswer, PluginPromptAnswer>;

class PendingRequests {
public:
    // Registration is SEPARATE from waiting, and returns the handle you need in
    // order to wait. That makes the correct order the only expressible one:
    //
    //     auto registration = pending.Register(id);
    //     queue.Push(request_event);              // safe: the slot exists
    //     auto answer = registration.AwaitResponse();
    //
    // A single AwaitResponse(id) call cannot work. Waiting before publishing
    // blocks before the request goes out; publishing before waiting loses a fast
    // client's answer, which lands in the gap. RAII on the slot matters too: the
    // waiter is the session worker running tool dispatch, which can throw.
    class Registration {
    public:
        // nullopt means CANCELLED -- the session is terminating. Callers map that
        // onto a decision themselves; encoding "deny" here would put a policy
        // choice inside a synchronization primitive.
        std::optional<PendingAnswer> AwaitResponse();
    };
    [[nodiscard]] Registration Register(std::string request_id);

    // Reader thread. False if no slot is registered, which is not an error: a
    // client may answer a request whose session already terminated. Unknown ids
    // are never buffered for a future waiter -- that would let a client grow this
    // map without bound by answering things nobody asked. The reader constructs
    // the variant from the ClientEvent's own payload case -- it knows the type,
    // parses nothing, and the type travels with the value.
    bool Resolve(const std::string& request_id, PendingAnswer answer);

    // Wakes every waiter with nullopt. Permanent, so a worker reaching a gate
    // DURING teardown returns instead of parking on a stopped reader.
    void CancelAll();
};
```

Waits indefinitely by default -- no timeout, no fail-closed. A client is normally
present, so a human may simply be away, and auto-denying their work is worse than
waiting. `sessions.unattended_prompt_timeout_seconds` opts into a bound that runs
only while NO client is attached (the clock resets when one attaches, and an open
prompt is replayed to it); a timed-out prompt answers as "no answer". A prompt
slot accepts only the answer kind it asked for: a wrong-kind reply is refused and
the prompt stays open.

**Cancellation** — `CancelTurn` sets one atomic flag, read in two places:

- `ToolContext::is_cancelled` — checked before each tool runs, and polled by long-running tools (bash);
- the stream sink, which is why **`StreamEventSink` returns `bool`** (`false` = abort) rather than `void`. `HttpClient`'s libcurl write callback returns a short byte count on `false`, aborting the transfer with `CURLE_WRITE_ERROR`. Deliberately *not* an exception — throwing through libcurl's C stack frames is undefined behavior.

**Tool dispatch is parallel, gate-then-run.** An assistant turn requesting several tool calls gates them all first, then executes them concurrently on a per-session pool. The `request_id` correlation that made this a later change rather than a rewrite is, as predicted, all the wire needed — the interesting rules are all server-side:

- **Gate-then-run.** Every call's permission decision resolves sequentially on the session worker, in assistant-block order, BEFORE any execution (`ToolExecutor::Prepare`); executions (`ToolExecutor::Execute`) then run concurrently. Prompts still arrive one at a time (better UX than five simultaneous modals), a grant an earlier call of the round acquires satisfies later ones (the sequential gating is what makes that true by construction), and — the load-bearing part — no pool thread can park in the permission checker, whose wake-up machinery (`PendingRequests::Shutdown`) is keyed to the worker and the teardown order.
- **Width and topology.** One bounded pool per session (`ToolPool`), width from `settings.json`'s `tools.max_parallel_tool_calls` (default 4; 1 degenerates to inline execution on the worker and starts no threads). `Submit` blocks the worker at the width cap — backpressure is the limit, not a queue that would silently defeat it. Tasks never block on anything unbounded: gate-then-run keeps them out of the checker, and tool execution is bounded (bash's and python_exec's move to the background after `tools.auto_detach_s`, the MCP request deadline, the shared cancel token), which is what keeps the Terminate order below deadlock-free with a pool in the join chain.
- **Deterministic transcript.** Results are collected per `tool_use_id` and appended as ONE results message in assistant-block order, regardless of completion order — a stable prompt-cache prefix and a deterministic transcript, not a race lottery. `tool_names_invoked` is recorded at gate time in the model's order for the same reason.
- **Per-tool opt-out.** `Tool::parallel_safe()` (default true, the same declarative pattern as `path_confinement_supported()`): a tool whose `execute()` cannot safely overlap another execution of the same tool sets it false, and the loop runs its invocations one at a time on the worker, in block order, while parallel-safe calls of the round run on the pool. `bash` opts out — its per-session cwd/env map is adopted wholesale after each command, and two concurrent invocations would race the adopt step. MCP tools need no opt-out: all protocol I/O funnels through the connection's single I/O thread, so concurrent callers serialize there by construction and the one-CURL-handle contract holds.
- **Client contract unchanged.** `ToolExecutionEvent`/`ToolOutputDeltaEvent` already carry `tool_use_id`, so interleaved events from concurrent executions correlate per call; the running-tools panel keys rows on it. With sequential dispatch at most one tool ran per session — the panel's multi-row case is now the common one, not the subagent-only one.

## Session lifetime — `src/server/agent/`

**Three outcomes.** S5 added detach, and N clients may attach to one session
(a future web UI alongside the terminal UI):

| Action | Compute | Transcript |
|---|---|---|
| **Detach** — a stream drops, or a client sends `EndSession{DETACH}` | keeps running | kept (SQLite) |
| **Terminate** — `EndSession{TERMINATE}`, or the idle reaper collects a quiescent detached session | stopped | kept (SQLite) |
| **Delete** — session view, confirmed | stopped | removed |
| **Expire** — the retention sweeper, once the session's class has run out | (already stopped) | purged; the row stays as a run record |

**Retention** (`agent/retention_sweeper.*`, owned by the registry; settings in [CONFIGURATION.md § Session retention](docs/CONFIGURATION.md#session-retention)). A stored session's retention class is fixed at creation (flag > preset > group > the origin's default) and its duration looked up at sweep time. The sweeper runs on its own thread at server start -- required, since the server exits seconds after its last client and a periodic tick alone would rarely fire -- whenever a session leaves the registry (class 0 means "when it ends"), and every 15 minutes. Each session -- a child session included, which takes its root's class at creation and then keeps its own -- expires on its own clock. It never touches a live session: each purge first claims every id through `TryReserveForRemoval` (all or none; the same reservation delete uses), so a concurrent resume or fork is refused with "being pruned". A fresh, message-less class-0 row gets a minute's grace -- the store mints a row before the registry publishes its session. Groups expire as a unit and never while running; one left running with nothing live for a day is closed as `done`. A pass expiring many sessions logs it (the likely cause is a class edit). `minimal sessions prune` runs the same pass on demand (`PruneSessions`), with overrides and a dry run, one page per call: at most a sweep batch of units (a root alone, or a group's members together) in a stable order, with a page token for the rest, so no call holds the store for the whole backlog or answers it in one response. `ListGroups` pages the same way as `ListSessions` (a `(last activity, id)` cursor), and counts a page's live members in one query.

**Launch links.** Every process a session starts -- bash, python, commands-md sources, hook actions -- is started through `sidecar::Launch`, which sets `MINIMAL_SERVER` (the server's socket path), `MINIMAL_SESSION_ID` and `MINIMAL_GROUP_ID` from the calling thread's `ScopedLaunchContext` and removes any inherited copy. Core sets that scope where work runs on a session's behalf (its worker, its tool-pool threads, an off-worker beside-turn command, a queued hook), so no plugin exports anything. MCP stdio servers are shared by every session and activated on their own thread: they get `MINIMAL_SERVER` only. A `minimal run` started with these variables records `launched_by_session_id` and joins the group; a variable from another server or naming a session that no longer exists is dropped with a notice.

A bare stream drop now **detaches**, not terminates: a crashed terminal must
not destroy in-flight work, which is the whole point of this. The session
stays live with zero subscribers; its turn (if any) keeps going, output lands
in the SQLite transcript, and the idle reaper (`SessionRegistry::ReaperMain`)
collects it only once it has been fully quiescent — no subscribers, no turn in
flight, no live background tasks, no owned runs — for
`sessions.detached_idle_ttl_seconds` (0 = never reap), or sooner when a resume
names it. A subagent's session whose task has finished (and is not paused) is
collected once it has been detached for `sessions.initial_attach_guard_seconds`,
whatever the TTL: the TTL keeps a session a person may come back to, and a
finished child's answer is already with its launcher (watching it again
re-opens it from the transcript). **The durable record is
the transcript in SQLite; events are ephemeral notifications.** A subscriber
that misses events (drop-oldest overflow, or attaching after another
subscriber already has) gets a `ResyncRequiredEvent` and refetches through
`GetMessages`, rather than the session's progress ever being gated on any one
subscriber's queue draining. The one thing the transcript cannot say -- whether
a turn is running right now -- rides on the notice itself (`turn_in_flight`):
every turn is bracketed by `TurnStartedEvent`/`TurnCompletedEvent`, server-started
wake turns included, and the broadcaster tracks those edges in publish order.
A notice is never lost: one evicted by further overflow is re-queued, and a
drop after the client took it gets a fresh one.

What this bought back, and what it cost: the v1 argument below no longer
holds unconditionally, but each piece it protected has a narrow, explicit
answer now — see the fan-out, lifetime, and prompts entries below — rather
than being reopened wholesale. The v1 argument, kept for context: a detached
state is the sole reason `PendingRequests` needed an attach/detach notion, a
grace timer, and fail-closed-on-timeout semantics — machinery that would exist
only to answer "what happens to a permission prompt when nobody is
listening?" (None of it survives: today's `PendingRequests` has no
attach/detach state — it has epoch-based `CancelAll` for the turn and an
irreversible `Shutdown` for the session, `pending_requests.hpp`.) With detach
real, that question IS askable, so it is answered
explicitly: prompts wait forever by default (unchanged from v1), and an
operator can opt a session into a bound via
`sessions.unattended_prompt_timeout_seconds` (0 = wait forever) — one
config-gated timeout on `PendingRequests::AwaitResponse`, not a new
invariant. It also cost the "no daemon" guarantee its unconditional form: the
server no longer exits the instant the last client detaches, since a
detached session may still be mid-turn. The exit condition is now **no
call in flight, no attached client, no live session still holding the
process up AND no pending task**, held for `server.idle_grace_ms` (default
1 s; 0 = never — a true daemon deployment). A
session holds the process up until it is detached *and* quiescent (the
reaper's own definition: no turn in flight, no live background tasks, no
owned runs); a never-attached session is owned by its attach guard
instead. In other words: a detached-but-busy session keeps the server alive
until its work finishes (the TUI's close-confirmation "detach" flow), a
detached-idle one is exit-transparent (so a plain quit — even with idle
sessions left behind — shuts the server down within the grace), and the
common case (one client, no detached sessions left behind) exits a second
after it. Client auto-spawn (§ Non-interactive client, "Auto-spawn") stays
correct under this.

**Server lifetime: what holds it, and how it lets go** (`rpc::ServerHousekeeping`,
`rpc::CallGate`, `lifetime::PendingTasks`). Nothing in it is a guess at how
long something takes; each hold is the thing itself:

- *Calls.* Every RPC handler is admitted by the service's `CallGate` first and
  counts as in flight until it returns, so a unary call between two streams,
  or a slow listing, holds the server like a stream does.
- *Clients.* A client holds the server for its whole run with one `Presence`
  call (`SessionClient::HoldServer`, opened by every entry point's connect
  before anything else): the server answers one event and keeps the call
  open until the client goes away — its process exit included, noticed
  within `kPresenceCancelPoll` — or the server stops. The events carry the
  server-wide state a client shows outside any session: the model-metadata
  fetches running now and the model catalog's generation (see "Model
  discovery"), one more event at each poll that finds either changed. This replaced a 2 s
  `Ping` heartbeat, which the old idle exit had to out-wait: a live client
  can hold neither a stream nor a session (the TUI's empty welcome view
  attaches nothing), and a heartbeat could only say "somebody was here
  lately", never "nobody is here now".
- *Pending tasks.* Background work registers for exactly as long as it runs
  (core.pending_tasks, `minimal/lifetime/pending_task_service.hpp`): the
  background model list refresh an interactive client's start asks for,
  each retention pass, a plugin's own work (cost-tracker's rates refresh,
  every model listing and models.dev download — so a fetch the exit would
  otherwise wait out stops at its cancel). Each carries a kind: a fetch of
  model metadata (`PendingTaskKind::kModelMetadata`: a listing, a
  metadata or price download, the background list refresh) is what the
  TUI's "fetching model metadata" indicator shows, and its end is what
  makes the catalog watch look again.
  A wait the server was asked for is a task too: the `scheduler` plugin
  holds one while any schedule is pending, so a prompt scheduled for later
  keeps the server up until it fires, attached client or not; it lets go
  only after the last prompt is delivered, when the session it woke holds
  the server itself.
  A starting server that can exit when idle (a non-zero
  `server.idle_grace_ms`) registers **"awaiting first client"** until its
  first call arrives, or `kFirstClientWait` (30 s) passes when the spawner
  never connects; a daemon has no first client to wait for. At shutdown
  every task gets a cooperative cancel signal. Entries carry name, kind,
  state and start time.

Once none of that has held the server for the grace — any call admitted since
the last housekeeping tick restarts it, so back-to-back headless runs reuse
one server instead of each paying a cold start — the exit **drains**, and
the order is what makes it safe against a client arriving at the same moment:

1. `CallGate::BeginDrain`, only with nothing in flight. From here a call that
   reaches the server **cancels** the drain and is served: it got to the
   listener in time.
2. The spawn lock (`<socket>.spawn.lock`, `common/server_handover.hpp`),
   without waiting: a client holding it is reaching or starting a server
   right now, so this one stays.
3. `CallGate::CommitDrain`, refused (the lock let go) when a call cancelled
   the drain or something began to hold meanwhile. Committed, the gate is
   closed: a call reaching it is refused with `UNAVAILABLE` and the details
   `minimal.server.draining` — a status the client recognises, never a raw
   transport failure.
4. `Server::RequestShutdown`, which only asks: `Server::Wait`'s shutdown
   thread then closes the listener and, once the in-flight calls are done
   (or cancelled at `kShutdownGrace`), removes the socket file — before the
   teardown that follows, and only while it is still the file this server
   bound (the device/inode check), never a replacement's.

The exiting server keeps the spawn lock until its process is gone, past the
teardown that still holds `plugins.db`'s and the session database's locks. A
client turned away as draining (`ConnectAndHold`) waits for that lock, then
reaches or starts the next server exactly as it handles a dead socket — so
the client that arrived mid-exit gets a server, and the next server never
races the old one for its stores. All of that within the client's one
startup budget (`kServerStartupTimeout`, 25 s): an exit that takes longer —
a signal's shutdown giving in-flight calls up to `kShutdownGrace` (30 s), or
a slow teardown — is reported as a handover timeout, not waited out. A shutdown by signal takes the lock too,
before it closes the gate, but cannot skip the exit when a client holds it:
it waits for that client (one mid-probe lets go within a handshake) up to
`kSignalExitLockWait` (5 s), then shuts down without the lock — an
operator's signal must not hang on a stuck client, and a second signal takes
its default action. Without the lock, a client mid-spawn may start the next
server while this one still tears down. A client turned away by a server
that does not hold the lock does not re-probe it: it waits for that
server's listener to close, then goes on as above. The signal path is armed
before the bind, so a signal that reaches a server the moment it serves is
the same graceful shutdown, never the default action's kill.

**Fan-out (S5.1).** `Session` no longer owns a single `EventQueue` with one
attach flag; `rpc::EventBroadcaster` (`src/server/rpc/event_broadcaster.{hpp,cpp}`)
holds a subscriber set, one bounded drop-oldest queue per attached stream.
`Publish` never blocks — a full or absent subscriber cannot stall the
session's progress — and a small backlog covers the pre-attach window a
subagent's events arrive in before its tab attaches.

**Prompts with N clients, and with none (S5.3).** A permission or
confirmation request broadcasts to every subscriber; first answer wins
(`PendingRequests::Resolve` reports whether THIS call was the winner), and
every other subscriber gets a `PromptResolvedEvent` so its modal dismisses
instead of sitting on an already-answered question.

**One carve-out, unchanged from v1.** The rule is *not* "unattached ⇒
terminate," because an owned child session emits events before its tab attaches.
A never-yet-attached session still gets a short initial-attach timeout
(`sessions.initial_attach_guard_seconds`, ~10 s default) purely as a guard
against a non-conforming client -- and never applies to an owned run, whose owner
waits on it with nobody attached. Attaching to owned runs is a **client
protocol obligation** (see Non-interactive client), so this is a safety net,
not a designed flow.

**Termination reuses the cancellation path** (atomic cancel flag → `bool` stream sink aborts the provider request → tools observe `is_cancelled`), then joins and reaps the worker. No new mechanism. Cancel is a GENERATION, not a flag: the worker records the generation when it pops a turn, and a turn is cancelled iff the generation has moved since — a flag cleared before the pop loses a cancel that landed while the worker was between turns, one cleared after the pop loses one that landed in the pop-to-clear window. **A cancel names its turn.** Several clients drive one session, and a cancel sent as its turn ends would land on whatever runs next -- another client's turn. So `CancelTurn.turn_id` names the turn (its `TurnQueuedEvent`/`TurnStartedEvent` id; 0 names whichever turn the server started itself runs -- those share it, and are no client's) and `Session::CancelTurn` decides under the lock the worker pops under, where the pop records the running turn: running, it is cancelled; still queued or steered, it is withdrawn (`TurnCanceledEvent`); ended (its `TurnCompletedEvent` went out), nothing happens. The interrupt itself (generation, tokens, prompts, advisor) runs under that lock too, so none of it reaches a turn popped after. The TUI names the turn its tab was told runs, decided with the cancel hint in one hold, and sends nothing once that turn ended; `minimal run` names its own. A cancel with no id is for whatever runs: an old client's, the TUI's while a submit or command is not yet confirmed as a turn, and the unit tree's stop of a member. **`include_queued` takes the canceller's own queue.** The TUI's Esc flushes the queued and steered messages with the turn, and on a shared session a `minimal run --resume` queued behind the TUI's turn is not the TUI user's to drop. So each user turn records the stream it arrived on (`QueuedTurn::sender`, a per-server stream number the rpc layer assigns at `OpenSession`; no wire field) -- a turn a `/`-command submits through `SessionControl` (a commands-md expansion) is the command's stream's -- and the `include_queued` flush takes that stream's turns alone (`agent::FlushTakes`), whether the cancel names its turn or not. A cancel naming a queued turn still withdraws that one turn, whoever sent it: the id is the decision. A turn no stream sent (a fork's instruction) is no client's: any stream's flush takes it, as every flush did before turns had a sender. Another client's steered messages, which the flush leaves, are moved to the front of the work queue to run as turns of their own: left staged, the cancelled turn's unwinding loop would drain them into its history unanswered. A turn outlives its stream: once its client has gone, only a cancel naming it (`CancelQueuedTurn`, `CancelTurn.turn_id`) withdraws it. A cancel landing inside a retry backoff reports `StopReason::Cancelled`, not `Unknown` — the headless exit code derives from this value. And the terminal state is on the wire: `Terminate` queues a `SessionEndedEvent` before closing the queue, so a client attached to a session killed server-side sees an explicit end instead of silence (see the termination ordering above).

**Server shutdown must be *requested*, not performed, from an RPC handler or the housekeeping thread.** `Server::RequestShutdown()` only closes the gate and sets a flag; a thread inside `Server::Wait()` does the actual blocking `grpc::Server::Shutdown()`, which waits for every in-flight RPC to complete. Calling the blocking form directly from the tail of `OpenSession` (the handler thread) would wait for the very RPC calling it and hang the binary on every run; the same trap applies to `ServerHousekeeping`, whose committed drain fires `on_exit` — wired to `RequestShutdown`, never `Shutdown` — from its own background thread. Getting this wrong hangs the binary while every unit test still passes, because a test that merely records the callback never exercises it.

**Shutdown is graceful under a deadline.** The blocking `Shutdown` inside `Wait()` passes a time limit (30 s): in-flight RPCs get the window to finish, then are cancelled. An unbounded graceful shutdown let a half-open stream — a client whose process died without closing its socket — block `Wait()` and therefore process exit indefinitely, since the stream errors only when something is left to error it. The deadline expiry is logged, so a forced cancellation is visible in the server log rather than merely abrupt.

- **Confirm when work is in flight.** Closing a tab mid-turn destroys running work, so it routes through the existing `ConfirmationBroker`; closing an idle tab needs no prompt.
- **Terminating a blocking subagent must unblock its parent** — the parent's `spawn_subagent` call (the subagents plugin) is synchronously waiting and receives an error `ToolResultBlock` (the child's completion signal fires on every exit path, teardown included) rather than hanging. Cancelling the parent's turn propagates the same way: the wait observes the parent's cancellation and terminates the child. "Every exit path" includes a terminate that lands BEFORE the seeded turn ever ran (the initial-attach reaper, or a terminate racing `SubmitTurn`): the completion hook fires from `Terminate` with a synthesized `Cancelled` result, because the only alternative is a blocking parent waiting on a promise nothing will ever set. **Terminating the parent ends what it owns**: the registry terminates every live session the parent owns once the parent's own teardown is done (and theirs, recursively), so a non-blocking child's task does not run on for nobody; a child whose task has finished, and a `minimal run` its process launched, stay.
- **Client quit (S5.4)** detaches every remaining tab (`Stream::Detach()`, which sends `EndSession{DETACH}` and lets the writer flush before joining — no `TryCancel`, unlike `Close()`) rather than terminating; a session with a turn in flight keeps running unattended, and the server follows the client out once that work finishes (§ Session lifetime, the relaxed idle exit). The quit/tab-close confirmation offers three answers: **close anyway** sends `EndSession{TERMINATE}` (the session and everything in flight are destroyed — the only client path that does), **detach** sends `EndSession{DETACH}`, **cancel** backs out. A bare `ctrl+w` on an *idle* group skips the modal and just drops the streams (a bare drop reads as DETACH server-side). `/detach-session` is client-intercepted like `/new`: it ends the focused tab's whole group (parent + children) with an explicit `EndSession{DETACH}`, erases the tabs, and the sessions stay live for `/sessions` to reattach while the TUI (and its presence call) keeps the server up.

### Pause and real-time steering

**Bypass mode auto-approves every prompt, so the operator needs a way to step in front of the agent that is not `CancelTurn`.** Cancel is a hard stop — it aborts the provider stream, kills tool processes, and denies pending prompts. **Pause (`SetPausedEvent`, alt+p, `/pause`//`/resume`) is a fence on new work, not an interruption: whatever already started finishes, and nothing new starts.** The contract is "stop on tool-call return":

- The pause flag is an atomic on `Session`, set by the reader thread — a mutating command would queue for the worker and only land at a turn boundary, which is precisely the delay pause exists to avoid (the same rationale `SetRunModeEvent` now shares). `Cancel` clears it: cancel beats pause. `Terminate` leaves it, so a closed session keeps it (below).
- The turn loop checks it at exactly ONE site — the loop top, before each provider call. The tool round in flight when the pause lands therefore always runs to completion and persists its **real** results; the turn ends `StopReason::Paused` with the transcript ending in a paired `[tool_use, tool_result]`. No synthesized "not run" results, no mid-round suspension: suspending mid-round would leave a persisted `tool_use` dangling on a crash (the exact mess `RepairOrphanedToolUses` exists to patch), and the fence rule keeps the stop point deterministic instead.
- The model never sees those results until resume — no provider call carried them. **Resume is explicit (`/resume` with nothing queued enqueues a seedless continuation turn — the wake path — so the model continues from the persisted tool results) or implicit (a user turn auto-resumes, settings.json `pause_auto_resume_on_submit`, default on).** The kick is only enqueued when the last turn actually ended `Paused`; an unpause after a natural `EndTurn` has nothing to continue into.
- While paused, the worker holds turns and wake-turns (the wait predicate gates every wake path on the flag) but still pops **commands and rewinds** — pause is the "stop to reconfigure" affordance: `/agent`, `/model`, shift+tab, `/rewind` all work, and the next message steers. A fencing command (`Command::FencesTurn`: every `LLMCommand` such as `/compact`, and `/reload`) typed mid-turn rides this mechanism instead of being refused: `Session::SubmitFenced` raises the pause and queues the command in one critical section, the command runs at the boundary the pause produces — the pause check precedes the loop's auto-compaction check, so the turn never auto-compacts first — and a pause it raised (never one the user already held) is lifted afterwards; `continuation_pending` then wakes the worker into the continuation. Compaction is exclusive (a `/reload` is not: a second one rebuilds nothing new): a second `/compact` is refused while one is pending, and a pending one is skipped if another compaction (an auto-compaction already in progress, an overflow recovery) folded the history while it waited — the compaction count recorded at submit no longer matches. Pause is orthogonal to the permission lattice: its only check site is below nothing, so it behaves identically in `Bypass`, `AllowOnly`, and grant-heavy sessions. It does not answer pending prompts (cancel does); a worker parked on a gate pauses at its next loop-top check.
- Reboot-safe by construction: the results were persisted by the normal write path and nothing waits on a live process, so a resumed session continues correctly from the transcript alone. **The pause is stored with them** (`sessions.pause_state`, the `PauseGate`'s state: paused, and whether a continuation is owed), because every way a session closes is a normal one -- idle exit, SIGTERM, the reaper, `ReleaseForResume`, a client's close, a scheduler reopen's guard reap -- and a reopened session must not come back running. The reader only flips the atomic (it must not block on the store); the **worker** writes it: with the turn's outcome (`RecordOutcome`, one UPDATE, so a turn that ended paused is on the row as paused and owed), between items when the gate differs from what was last stored (`WakeInputs::pause_unsaved` wakes an idle worker for the write alone; it runs no held turn), and `Terminate` writes what is left once the worker is done. `Terminate` never touches the gate (a resume, a message's auto-resume, a cancel and a fencing command lifting its own pause do), so every close keeps the pause the session held -- a fencing command's own included, when the close lands between the turn it paused and the command; that reopen is paused with the continuation owed, which is safe (nothing runs by itself). A reopen (`SessionRegistry::CreateResolved`, from the row) seeds the gate; owed-but-not-paused comes back **paused** and owed, since a reopen must never start work by itself (nobody may be attached). `/resume` then runs the continuation from the stored tool results. Shutdown still cancels a running round rather than draining it, and a cancelled round owes nothing. Not stored: the per-turn `--agent`/`--model` borrow a paused turn ran under, so a continuation after a reopen runs under the session's own preset and model.

**Real-time steering is the same seam without pause.** A `UserChatTurn` arriving while the agent is genuinely mid-turn (`in_turn_`, not `running_turn_` — a message typed while a *command* runs is a queued turn) is routed onto the injection queue instead of the work queue: the existing flush at the tool-result boundary appends it, so the very next provider request carries `[..., assistant(tool_use), user(tool_results), user(steering)]`. Per-turn model/preset overrides opt out (a mid-turn switch is a re-resolution a running loop cannot absorb) and queue as today. A steered message crosses the **`core.user_prompt_submit` veto and the turn gates at flush time** (a gate sees it as a continuation of the running turn) — the gate runs on the worker, where the hook's subprocess budget lives; steering is the one user-prompt path that bypasses turn-pop, and without the gate "hooks can only narrow" would have a hole shaped exactly like the feature.

**The sweep, and the trap it avoids.** A steered message can land after the turn's last flush — the model had already returned `EndTurn`, or the turn ended `Paused`. Appended-but-unanswered user text is "the model owes a reply", so the worker's wait predicate wakes for a seedless continuation regardless of `wake_on_injection` (a user message is explicit intent; a background result is not — `InjectionQueue::HasUserText` keeps the two shapes apart). Keying the sweep on the injection *queue* is wrong — the final flush already drained it — so the predicate reads the **history**: it ends in unanswered user text. But that shape also occurs when a turn *failed before its first response* (its own seed is the trailing user text), when a turn was *cancelled in backoff*, and when a prompt was *vetoed* — answering any of those automatically fires a provider call against a dead backend, resurrects a halted turn, or bypasses a hook (and on a permanently failing provider, spins). So the sweep fires only when the last turn ended with a **natural model stop** (`last_turn_natural_`, recorded where `RunOneTurn`'s `result` is final); every other ending leaves the reply to the user's next move.

On the wire: `SetPausedEvent` joins the `ClientEvent` oneof; `SessionMetadataEvent` carries `paused` (every emission, the partial renames included — a bool has no "absent" encoding, so a name-only event would otherwise read as "unpaused" and clear the indicator); `TurnQueuedEvent` gained `steered` so clients render "delivers at the next tool boundary" for it. A steered message stays cancellable until the boundary flush takes it: the injection queue tags it with its turn id, and `CancelQueuedTurn` (and `CancelTurn{include_queued}`) withdraws it there exactly as it withdraws a queued turn before its pop. `TurnStartedEvent{turn_id}` follows when a queued turn pops: the TUI draws that echo as the running turn's prompt above the live output, and every echo still waiting below it, by the prompt. `StopReason::Paused` is distinct from `Cancelled` so the headless exit code and the `core.stop` hook can tell "suspended, will continue" from "halted"; a paused subagent's task simply ends, and its parent receives the partial result.


## LLM provider adapter — `src/server/llm/`

Provider-agnostic interface, string-keyed by `backend` in `providers.json` (`ProviderFactoryRegistry`; no closed enum, so a plugin can add a kind core has never heard of). v1 ships two bundled plugins: `provider-openai` (chat-completions shape) and `provider-anthropic` (Messages API shape).

**`provider-anthropic` needed zero core changes** — the prediction in an earlier draft of this document ("the unified model needs additive changes: `cache_control` fields and a widened `system`") turned out to be wrong once checked against the actual API. `system` becomes a block array as a serialization choice the provider makes locally from `ChatRequest::system` (a plain `optional<string>`); prompt caching is one explicit `cache_control` breakpoint on that block (tools render before system on the wire, so the one marker caches both) plus the request body's own top-level `cache_control`, which the API auto-places on the growing message tail. Neither needs a field on the unified model. **Cache TTL**: both breakpoints carry the provider entry's `cache_ttl` — `"5m"` (default) or `"1h"`. A cache write costs 1.25× the input rate at 5m and 2× at 1h; a read costs 0.1× either way. The 1h premium pays for itself when turns are regularly more than five minutes apart (long tool runs, a human reading between turns): one 1h write replaces the 5m re-write each such gap would cost. For tight agent loops, 5m is cheaper. Both breakpoints use the same TTL on purpose — a 5m tail would expire across exactly the gaps a 1h setting is for. The provider also merges consecutive same-role `llm::Message`s into one wire message, which OpenAI's shape never required — Anthropic enforces strict user/assistant alternation. **Thinking blocks are captured and replayed when replayable**: the stream's `signature_delta` fragments are concatenated into a signature and `redacted_thinking` arrives as a data blob; the provider keeps either in `ThinkingBlock::provider_data`, in a shape only it reads (a JSON object of the wire block's `signature` or `data`), and the request builder sends both forms back verbatim (extended-thinking tool loops REQUIRE the thinking history back). Core has no field for either: `provider_data` is the one opaque slot every provider keeps its record of the reasoning in. Capture is faithful — unsigned thinking still reaches the transcript and scrollback — but the request builder drops unsigned blocks, since the API rejects or silently mishandles a resynthesized signature. **Reasoning goes back only to the model that wrote it**: every provider stamps `ThinkingBlock::producer` with the request's wire model when it builds the block, and a stream guard that edits a block clears it together with `provider_data` (a signature over the text as streamed no longer vouches for the edited text). provider-anthropic and provider-openai both send a block back only when its producer is the current model: another model's reasoning, or a block with no producer (stored before blocks were stamped), is never replayed. provider-anthropic sends its signed or redacted record; provider-openai sends the text as `reasoning_content` or the dialect's field, with whatever the dialect keeps in `ThinkingBlock::provider_data` (OpenRouter's `reasoning_details`) — interleaved-thinking models reason worse without it, and DeepSeek's API refuses a tool round that lacks it. That provider does not bind thinking to the prefix, so compaction keeps a retained turn's reasoning.

**Unified content model** — block-array content for every message, no `System`/`Tool` roles (Anthropic can't express either; OpenAI's are derived views the provider explodes/folds on serialize):

```cpp
enum class Role { User, Assistant };

struct TextBlock       { std::string text; };
struct ThinkingBlock    { std::string text;
                          std::string producer;  // the wire model that wrote it
                          std::optional<std::string> provider_data; };  // its provider's, opaque
struct ToolUseBlock     { std::string id, name; nlohmann::json input;
                          std::optional<std::string> malformed_input;
                          bool input_too_deep = false; };
struct ToolResultBlock  { std::string tool_use_id; std::vector<ContentBlock> content; bool is_error = false; };
using ContentBlock = std::variant<TextBlock, ToolUseBlock, ToolResultBlock, ThinkingBlock>;

struct Message { Role role; std::vector<ContentBlock> content; };

struct ToolDefinition { std::string name, description; nlohmann::json input_schema; };

enum class ToolChoiceKind { Auto, None, Required, Specific };
struct ToolChoiceSpec {
    ToolChoiceKind kind = ToolChoiceKind::Auto;
    std::optional<std::string> tool_name;   // set iff kind == Specific
};

struct ChatRequest {
    std::optional<std::string> system;
    std::vector<Message> messages;
    std::vector<ToolDefinition> tools;
    ToolChoiceSpec tool_choice;
    std::string model; std::optional<int> max_tokens; bool stream = false;
    std::string session_id;  // harness session id; empty serializes nothing
    nlohmann::json parameters = nlohmann::json::object();  // arbitrary sampling/generation knobs
        // (temperature, top_p, reasoning_effort, id_slot, ...) sourced from the resolved
        // providers.json entry -- a verbatim pass-through rather than a named C++ field
        // per parameter, since backends support different knobs and new ones shouldn't
        // require a code change.
};
struct Usage { int input_tokens=0, output_tokens=0, cache_read_input_tokens=0, cache_creation_input_tokens=0; };
struct ChatResponse { std::string id, model; std::vector<ContentBlock> content; StopReason stop_reason; Usage usage; };
```

**`parameters` merge order**: `parameters`'s keys are written into the outgoing JSON body first, then the structural fields (`model`, `messages`, `tools`, `tool_choice`, `stream`) are always (re)written from `ChatRequest`'s own members afterward, unconditionally overwriting anything of the same name. A misconfigured `providers.json` `parameters` object can tweak generation behavior but can never corrupt conversation/tool-calling mechanics.

**Session routing** — every `ChatRequest` the loop builds (compaction summarizer included; each subagent carries its own id) rides the harness session id, and the providers emit it *default-on* where a platform reads it, so OpenRouter-style sticky routing works with zero config: the routing provider pins the whole session to the endpoint whose prompt cache is warm and groups the requests in its logs. The `openai` backend's `openrouter` dialect sends a top-level `session_id` body field (the plain protocol sends none); the `anthropic` backend sends an `x-session-id` header, because the real API rejects unknown body fields but ignores custom headers. `"parameters": {"session_id": false}` opts a provider entry out (strict OpenAI-compatible backends that reject unknown body fields), and a *string* value passes through the body verbatim as a static routing key; the boolean form is consumed and never reaches the wire, exactly like `cache_control`.

**Streaming** — `StreamEvent` variant modeled at Anthropic's event granularity, not OpenAI's flatter chunk shape; the OpenAI provider absorbs the extra bookkeeping (reassembling tool-call fragments keyed by index) so a future Anthropic provider is a near-transliteration:

```cpp
using StreamEvent = std::variant<
    MessageStartEvent, TextDeltaEvent, ToolUseStartEvent, ToolUseInputDeltaEvent,
    ThinkingDeltaEvent, ContentBlockStopEvent, MessageDeltaEvent, UsageEvent, MessageStopEvent>;
using StreamEventSink = std::function<bool(const StreamEvent&)>;  // false = abort (see Concurrency)
```

**Provider interface** — deliberately two request methods, plus one capability answer about the backend (`BindsThinkingToPrefix`), added with its first consumer. An earlier `QueryExtension`/`ProviderExtension` capability-query layer was **deleted**: its only consumer (llama.cpp KV-cache slots) moved to a plugin, so the abstraction had no users left.

```cpp
struct ProviderConfig {
    std::string base_url, model_name;
    common::SecretHandle api_key;  // read per request (Get), so /secret set needs no restart
    std::chrono::milliseconds connect_timeout{5000}, request_timeout{120000}, stream_idle_timeout{60000};
};

enum class LlmErrorCategory { Transport, RateLimit, ServerError, AuthError, RequestError, ParseError,
                              ModelUnavailable };  // gone (404) or out of quota: not retried
class LlmError : public std::runtime_error {
public:
    LlmErrorCategory category() const;
    std::optional<int> http_status() const;
    std::optional<std::chrono::milliseconds> retry_after() const;
    bool is_retryable() const;  // Transport/RateLimit/ServerError -> true
};

class LlmProvider {
public:
    virtual ~LlmProvider() = default;
    virtual ChatResponse Complete(const ChatRequest&) = 0;
    // Returns the assembled response, not void: the caller needs the final
    // message to append to history, and the provider already maintains exactly
    // that state to reassemble streamed tool-call fragments. Returning it stops
    // every caller re-deriving it from the event stream.
    virtual ChatResponse StreamComplete(const ChatRequest&, const StreamEventSink&) = 0;
    // A capability answer about the backend, not about a request:
    virtual bool BindsThinkingToPrefix() const { return false; }
};
```

**Thread-safety contract** (load-bearing, since instances are shared across concurrent sessions): implementations must hold **no mutable state across calls** — one CURL handle per call, per-request stream-reassembly state local to the call. Anything else is a data race the instance cache would silently expose.

**Two registries, deliberately distinct** (they were previously conflated under one name):

```cpp
// src/server/llm/provider_factory_registry.hpp -- kind-string -> factory function.
// Plugin-registered; there is no ProviderKind enum. providers.json already carries
// `provider` as a string, so an enum would be a redundant translation layer that
// also couldn't express plugin-supplied providers.
class ProviderFactoryRegistry {
public:
    bool Register(std::string kind, Factory factory);   // false: kind already registered (first wins)
    std::unique_ptr<LlmProvider> Create(std::string_view kind, const ProviderConfig&) const;
};

// src/server/agent/provider_instance_cache.hpp -- constructed instances, shared across sessions.
class ProviderInstanceCache {
public:
    LlmProvider& GetOrCreate(std::string_view provider_entry_name);
private:
    std::mutex mu_;   // GetOrCreate mutates from multiple session workers
    std::unordered_map<ProviderCacheKey, std::unique_ptr<LlmProvider>> instances_;
};
```

`ProviderCacheKey` is the `providers.json` entry **name** plus a config-generation counter — entries are immutable at runtime, so this is sufficient, and it avoids hashing an API key into a map key. `parameters` is not part of the key: it lives on `ChatRequest`, populated fresh per call. This cache is real, not aspirational: `SessionRegistry::CreateResolved` and the `/agent`//`model` rebuild path both route through it, sessions hold a `shared_ptr` rather than ownership, and switching away from and back to an entry reuses the instance.

**Model discovery — a third registry, keyed by the same kind string.** A providers.json entry may set `"discover": true`, in which case the models it serves come from the backend's own listing (`GET <url>/models`) instead of a hand-written `models` object — the point being `context_window_tokens`, the one field whose staleness silently disables compaction, and the practical unconfigurability of a provider serving fifty models. `ModelCatalogRegistry` maps the same `backend` kind string a factory registers to a `ModelCatalog` whose `List()` reports `{id, context_window_tokens, metadata, max_tokens}`. provider-openai's catalog parses the plain `/models` listing and asks the entry's `dialect` for each row's window and output cap, in the platform's spelling: `openai-llamacpp` reads `context_length` (else `meta.n_ctx`, else `meta.n_ctx_train`), `openai-vllm` `max_model_len`, `openai-openrouter` `context_length` (plus `top_provider.max_completion_tokens` as the output cap), and `openai-litellm` `max_input_tokens` (plus `max_output_tokens`). An entry without a dialect lists its models with no window, so a local server's entry names its dialect (or declares `context_window_tokens`) to get compaction. The litellm dialect also fetches the proxy's `/model/info` (`Dialect::EnrichCatalog`) and attaches each listed model's row as `metadata.model_info`, whose reasoning flags its `EffortLadder` reads into the model's `@effort` ladder (through provider-openai's variant-params hook); a failed or absent endpoint leaves the listing alone. What the operator wrote beats what the backend lists: a provider-level `context_window_tokens` or `max_tokens` applies to every listed model, and the listing fills only what config leaves unset (then a metadata catalog, docs/EXTENSIBILITY.md §2.7, what both leave unset); a static model under a discover-entry is gap-filled per field — its own declarations always stand; a failed discovery degrades a static hit to its parsed self. **Nothing fetches at server start.** The server exits seconds after its last client, so nearly every TUI start and every `minimal run` meets a fresh process; the last good listing per provider is therefore persisted in `<data dir>/model-discovery.json` (core's catalog runtime owns it, beside the fetches it records: written atomically, owner-only, model rows only — no url, key or header — and keyed by the provider's name and a hash of its `backend`/`url`/`dialect`, so an edited entry fetches afresh; a corrupt file is a cold start, never an error), and a fresh server serves it at once. Starting a session resolves its one model through `ProvidersConfig::ResolveCached`, which never fetches: a model or a known `@effort` word nothing cached speaks for is taken on trust (built from the entry, not cached, so the next listing replaces it), and a backend that does not serve it fails the turn as a model error. Listings are refreshed only at an interactive client's request: the TUI's start asks for a background refresh of the lists older than `kDiscoveryRefreshMinAge` (`ListModels(refresh_discovery_in_background)`, a pending task while it runs; `server.discovery_warmup` false ignores it), and the picker's ctrl+r (`ListModels(refresh_discovery)`) refreshes them all. A refresh fetches each endpoint once (entries sharing url, backend, dialect, credentials, headers and options share it), all endpoints in parallel, and joins a refresh already in flight instead of repeating it; it evicts what the old record built, publishes, and persists only a success — a failed fetch keeps the previous good listing in memory and on disk. A refresh of a stored listing is conditional (`ModelCatalog::ListIfChanged`): its `ETag` / `Last-Modified` are persisted with it and sent back, and a backend answering `304` keeps the listing unparsed and restarts its age. Buffered HTTP requests accept every content encoding libcurl decodes (body caps count decoded bytes); streaming ones do not, since a compressing server that does not flush per event would hold events back. Headless runs never ask, so a burst of them neither waits on catalogs nor rate-limits each other on them. A plain `Resolve` (`/model`, a config check) still fetches lazily on a cold cache, negative-caching failures; the listing RPC never fetches (it reads what is built); the sanity check inspects discovery structurally — which kinds registered — and never probes; nothing is written back to `providers.json`; and a failed discovery degrades to the entry's static models. The config layer never links plugins: the fetch reaches it as a hook injected from `main.cpp` after plugin load. Details and decisions in `docs/EXTENSIBILITY.md` §2.6.

**Model metadata is fluid: a refresh that lands reaches what depends on it.** A listing, a metadata catalog's download or a price list completes in the background, after sessions started and a picker opened on what was cached. The catalog (`ModelCatalogService`) counts every change to what it builds — a published listing, a model enriched, an answer withdrawn, a model a resolve built and kept — and calls its changed hook once per public call, the outermost of nested ones; the task registry calls its end listener as each `kModelMetadata` task ends. Both signal `rpc::CatalogWatch`, whose one worker thread coalesces them into passes. A pass after a fetch first asks the metadata catalogs again about the static models of non-`discover` entries they answered (`ProvidersConfig::ReconsultMetadata`: a changed answer replaces the fill and the `@effort` siblings built from it, a model the catalog no longer knows loses its fill, an unavailable catalog keeps what stands; a model never answered is not asked, since that may download), and fills the gaps of each listing this process fetched while the catalog had no data, from what the catalog holds now — republished and persisted, never listed again (a listing read from the discovery cache waits for its own fetch, so a headless run asks nothing); it then builds the model list `ListModels` answers and, when it differs from the last, moves the **catalog generation**, which every client's `Presence` stream carries — one number, not the list, so a client that cares lists again (an open `/model` picker does, quietly, keeping its filter and selection); and it asks every live session to take its model's new limits (`Session::RefreshModel`). A session re-resolves its own model from the cache (never a fetch) and, if the window, output cap, `@effort` parameters or listing row (what a cost observer prices by) changed — and only for the same model on the same connection; a limit the new answer lacks keeps its old value, so a model dropped from a listing leaves the session as it was — takes them at its **next turn boundary**: at once when idle, after the turn in flight otherwise, which keeps the limits it started with for all its requests (a window changing under a compaction decision mid-turn would make two of its rounds disagree). The session announces the new window in a `SessionMetadataEvent`, so the status bar's context display follows. The interactive background refresh also warms the static models' metadata (`EnrichStaticModels`) once its listings are in, so a static model's window arrives without a `/model`; a discover entry's fill, once made, is renewed at its listing's next refresh. Headless runs are unchanged: they never ask for a refresh, and a pass reads only what is cached.

**The request body is serialized, not materialized.** The OpenAI serializer builds the wire body incrementally into a string — message text is escaped straight into the buffer; only O(1) pieces (tool definitions, tool_choice, `parameters` values) pass through nlohmann — and the retry loop builds the `ChatRequest` once per tool round rather than once per attempt. Against the 512k–1M token goal, a DOM of the whole history per call (let alone per retry) was the remaining RAM spike. The merge-order guarantee survives exactly: parameter keys that name structural fields are DROPPED rather than emitted after them, which preserves "structural always wins" without relying on any parser's duplicate-key resolution.

**A tool call whose arguments are not valid JSON is kept, not fatal.** An output limit cuts a long call mid-arguments, and models sometimes write broken JSON; thrown as a `ParseError`, either lost the whole response -- its text, its other calls -- and no retry fixed it. The provider instead keeps the call with `input = {}` (an empty object replays on both wire formats) and sets `malformed_input` to where the parse stopped, how much arrived, and why (`llm::ParseToolArguments`, shared so every provider words it alike). Arguments nested deeper than `kMaxJsonDepth` (512) take the same path unparsed -- the parser recurses once per level, so the depth guard runs inside `ParseToolArguments` -- with `input_too_deep` set, and their answer asks for flatter arguments; the guard used to run before it and throw a `ParseError`, failing the turn. Anthropic's non-streaming response carries the input as a JSON value inside the body rather than as text, so there the body scan (`ParseNonStreamingResponseBody`) finds where the body passes the limit: when every such place is inside a `tool_use` block's `input`, those inputs parse as `{}` and their calls take the same mark (`llm::MarkToolInputTooDeep`); past the limit anywhere else, the body is still refused as a `ParseError`. The tool round answers such a call with an error result before any gate and never runs it; the lifecycle events still bracket it. A `max_tokens` response that cut a call is a tool round too, so the answer -- which then says the output limit cut the call and to send smaller arguments -- reaches the model. The marker is live state only: the store keeps the empty input and the answer, which say the same. A cancelled stream still drops a cut call (`tolerate_malformed_tool_calls`): no next round would answer it.

`StopReason` carries a **`Cancelled`** value alongside `EndTurn`/`ToolUse`/`MaxTokens`/`StopSequence`/`ContentFilter`/`Refusal`/`Unknown`. Cancellation is expected, not exceptional, so it must not surface as an `LlmError`: the provider catches its own aborted transfer and returns a partial `ChatResponse` carrying this stop reason, and the loop treats it as a clean exit rather than a failure.

**Token accounting — three distinct quantities, never conflated:**

- **Context occupancy** (the compaction trigger) = the last turn's input + cache read + cache creation + output (`llm::context_occupancy`). Each turn's `input_tokens` already contains the whole history, so *summing* across turns double-counts quadratically and would fire compaction far too early.
- **Request context** (the status bar's `used/max`) = the same last turn **without output**: what the model actually received (`llm::request_context_tokens`; the client's `SessionState` computes the same sum from each usage report). Output counts reasoning tokens the next request may not carry — Anthropic strips earlier turns' thinking, and a chat-completions backend gets reasoning back only from the model that wrote it, to be rendered or dropped as its chat template decides — so a bar that included it went *down* when the next request reported its input, and dipped at every Anthropic `message_start` (output still ~0). Without output it only grows within a session, apart from compaction and rewind; a report with no context in it (a failed turn's zero usage) leaves the figure alone. The trigger keeps the larger occupancy: over-counting is the safe direction there. `context_window_tokens` has a wire surface — `SessionMetadataEvent` carries it, which is what the TUI's status bar renders the `max` half from.
- **Cumulative totals** (genuinely additive) = running sum of `output_tokens`, plus summed `input_tokens` if cost display is added later. **The cost-tracker plugin is that later addition**: its `SessionObserver` accumulates per-session totals from `TurnSummary` (which carries `model` and the `provider` that served it, so a rate resolves for the provider as well as the model, and `usage_by_model`, the turn's usage per model that served it: a turn a fallback model took over is recorded and priced per model), prices them from user config > the provider's own listed price > the fetched snapshots and a seeded fallback table that describe the provider's platform (nothing for a self-hosted server that reports no price), and serves `/cost` and the `cost-tracker.endpoint` the UI consumes (PluginCall, plus the PluginSubscribe totals stream; `cost-tracker.rpc` answers the same calls for a server-side caller). Models with no rate anywhere, and the zero-usage proxy gap below, render as *unknown*, never as `$0.00` — a missing price is not a price of zero. A turn whose count is real but incomplete (a failed turn that billed rounds, or one with some unreported rounds) is priced as a lower bound and renders `>= $X` (`?` while that floor is $0); a failed turn with nothing reported is unpriced.

Counts come from the backend's own reported usage; there is no separate tokenizer. Some OpenAI-compatible proxies report `0` — no fallback estimate is designed for that, flagged as a known gap.

**Transport**: no `openai-cpp` dependency (researched and rejected — blocking-only, no streaming, no typed message/tool modeling beyond raw JSON passthrough, unmaintained since April 2024, TLS verification appears off by default). Hand-rolled instead: `HttpClient` (blocking POST, streaming POST, and GET over libcurl — the GET is the model-catalog listing path, its response body buffered under an 8 MiB cap; `StreamGet` hands a 2xx body to a sink as it arrives instead, under the same cap, and `BodyPipe` lets a pull parser such as `nlohmann::json::parse` read it there, on a thread of its own, so a multi-MB catalog is never held whole) and `SseParser` (generic incremental SSE frame parser handling frames split across libcurl write-callback invocations). Both are exposed to plugins as consumable utilities. TLS verification left at libcurl defaults (on).

Retries are **not** performed inside the provider; it throws a classified `LlmError` and the agent loop owns backoff/max-attempts policy. A single error type with a category enum (not a hierarchy) crosses two boundaries cleanly: the retry decision, and translation into a gRPC error payload. A transport failure (`net::HttpError`) arrives with a kind split by whether resending can help: `ConnectFailed`, `TlsHandshakeFailed`, `Timeout` and `TransferFailed` (a send/receive error, an empty reply, a reset HTTP/2 stream, and any curl failure not named otherwise) are transient and become `Transport`; `TlsCertificateError` (verification, hostname, CA bundle, client certificate, pinned key) and `LocalFailure` (a malformed URL or header, a response past its buffer cap, an init or allocation failure) recur on every attempt and become `RequestError`, whose message ends "(not retried: it fails the same way on every attempt)". The coarser kinds they replace sent an expired certificate or a CR in a configured header through `max_retries` backoffs (minutes) before the turn failed with the same message. Every caller that retries transport failures (the providers, decision-advisor) reads the same split.

## Core tools — `src/server/tools/`

The `Tool` interface and its registry/executor are **core**; the concrete tools are bundled plugins (`tools-fs`, `tools-bash`).

```cpp
struct ToolSpec { std::string name; llm::ToolDefinition definition; };  // no category: the plugin's permission.hpp rules on it
struct ToolResult { bool is_error = false; std::string content_text; };

struct ToolContext {
    std::string session_id;
    std::filesystem::path project_root;
    Logger& logger;
    std::function<bool()> is_cancelled;
    std::function<void(std::string_view)> emit_output;  // incremental output -> ToolOutputDeltaEvent
    // Deferred-completion surface (background bash; § Background execution):
    // schedule_injection stages a message for a turn boundary; session_lifetime
    // expires with the session; emit_task_event carries BackgroundTaskEvent --
    // a task's terminal event only after its result is staged (or the push
    // was refused: the end is reported regardless).
    // All lifetime-safe past the session's death.
    std::function<bool(llm::Message)> schedule_injection;
    std::weak_ptr<const void> session_lifetime;
    std::function<void(const BackgroundTaskEvent&)> emit_task_event;
    // schedule_injection's other end: takes the staged <task-result> for a
    // tool_use_id back out of the injection queue (the tasks plugin's
    // wait_tasks / wait_task return it inline instead); nullopt when none is staged.
    std::function<std::optional<std::string>(const std::string&)> claim_task_result;
    // The options the active preset gives the plugin that registered THIS
    // tool (its `plugins:` entry's `options`), as plain data -- the
    // per-preset plugin-config delivery. Null when the preset gives none;
    // a /agent switch takes effect at the next call.
    const nlohmann::json* options;
    // A plugin prompt (§ Asking the user): blocks until a human answers a
    // plugin-shaped question. Null when the session wired no PromptBroker --
    // the tool reports "unavailable".
    std::function<PromptResult(const PromptRequest&)> prompt_user;
};

class Tool {
public:
    virtual ~Tool() = default;
    virtual const ToolSpec& spec() const = 0;
    virtual ToolResult execute(const nlohmann::json& input, ToolContext& ctx) = 0;

    // Declarative opt-in: a tool whose input carries a filesystem path sets this true
    // and implements ExtractPath(). It never calls path_confinement itself for
    // classification. Bash leaves both at their defaults.
    virtual bool path_confinement_supported() const { return false; }
    virtual std::optional<std::string> ExtractPath(const nlohmann::json& input) const { return std::nullopt; }
};
```

`ToolExecutor` is the only call site the agent loop uses for tool invocation, in two phases: `Prepare()` (worker-only: resolve the governing rule → resolve permission → the unit's grants) and `Execute()` (thread-safe: run the tool, wrap into `llm::ToolResultBlock`); `Run()` composes the two for sequential callers. Permission gating lives entirely outside each tool's code — `Tool::execute()` implementations never reference `PermissionChecker`.

**Shared utilities** (core, and exposed to plugins — a plugin tool must *call* these, never reimplement path safety):

- `path_confinement::confine(project_root, user_supplied, must_exist)` → `{absolute_path, ok, outside_project_root, error}`. Canonicalizes symlinks/`..` and *reports* whether the result escapes `project_root` rather than hard-rejecting; still rejects paths that cannot be safely resolved at all (symlink loops, embedded NUL, encoded traversal resisting canonicalization).
- **The classification is not a lock.** `confine` canonicalizes a path and returns it; the file at that path can be swapped between classification and the tool's later `open()`. Accepted asymmetry, same as bash's: the threat is model error, not a hostile local process, and against the latter only a container is a boundary. Hardening (`O_NOFOLLOW` reopen) is revisited only if the topology leaves the local single-user assumption.
- `file_access::read_window(path, offset, limit, max_line_length)` — streams line-by-line, memory proportional to `limit` not file size. Used by Read.
- `atomic_write::write_file(path, content)` — temp file + fsync + rename. Shared by Write and Edit.

**Read**: `{path, offset, limit}` → line-numbered windowed text + truncation footer (textual pagination hint, since the model only sees text).

**Write**: `{path, content}` → full create/overwrite; missing parent directories are created by the tool layer (`fs_tools`' `CreateParents`) — the shared `atomic_write::write_file` primitive beneath it still requires the parent to exist, and that no-implicit-mkdir rule is what the tool deliberately layers over.

**Edit**: `{path, old_str, new_str, replace_all?}` → replaces `old_str` (exact match; an error unless it occurs exactly once, or `replace_all`) with `new_str`, returning a diff payload. One operation with one fixed schema, every needed field required (`additionalProperties: false`): the earlier `command`-switched tool (`view` / `create` / `str_replace` / `insert`, after Anthropic's `text_editor` vocabulary) could require only `command` and `path`, so weak models mixed the per-command field sets, and under constrained decoding a model legally omitted `new_str` and retried until the repetition guard stopped the turn. Viewing is `read`, creating is `write`, and an insert is a replace anchored on the neighbouring text. Every fs tool checks its arguments against its own schema first and names every unknown, missing and mistyped field in one error.

**Tool descriptions follow a four-category discipline** — every clause in a tool prompt must be one of these, and clauses that are not are filler:

1. **In-distribution mechanics** — what models already know from post-training (bash semantics, what grep does, "a subagent has its own context"). Say nothing here unless the sentence is ≤1 line of hedging; teaching the concept is wasted tokens re-sent on every request.
2. **Project-specific semantics** — training cannot know these (cwd/env persist across bash calls, background results arrive at a turn boundary, `write` creates parent dirs, `search` needs a configured backend, `max_turns 0` = the preset's `steps` bound, or none). This is the irreplaceable core; must be explicit.
3. **Known-but-violated** — models know the rule in the abstract but violate it under load (subagent `task` must be self-contained, prefer piping over dumping logs, `ask_user` is not for facts you can look up). Keep despite being "taught": the failure is drift, not ignorance.
4. **Contracts and numbers** — exact syntax (RE2's no-backreference limit), defaults, caps (1–4 questions, `head_limit` 200). Must be explicit; cheaper than the error round-trip.

A corollary the descriptions honor: a fact lives in **one** place — the tool description or the parameter description, not both. Where a behavior has a dedicated parameter (`detach`, `timeout`), the parameter description is the sole home for its narrative and the tool description keeps only the routing hook. Where a behavior has a dedicated companion tool (`python_tasks`, `python_output`, `python_input`, `python_restart`), it is not restated in `python_exec` at all. When a prompt and an error message could carry a fact, the error wins when the fact only matters after a failure (write's byte ceiling: "split the content across smaller files" teaches it adaptively), and the prompt wins when the model should route around the failure before paying for an attempt.

**Bash**: **commands run through `/bin/sh -c`.** Pipes, redirection, `&&`, `||`, globs and `$VAR` all work, and that is load-bearing rather than a convenience: without a pipe, `convert_to_json.py big.csv | jq '.rows[0]'` has to round-trip the entire CSV through the context window, so forbidding pipes makes the harness *less* token-efficient — the one thing it exists to be.

**There is no allowlist, and no attempt at one.** A binary list is unmanageable security theatre at every granularity. Keyed on name it dies to `cp /bin/bash /tmp/git`; keyed on resolved path or hash it dies to the interpreters you must allow anyway — `git config alias.x '!sh'`, `make` running a Makefile, `find -exec`, `xargs`, `env`, `npm run`. There is no set of allowed binaries for a coding agent that is not also a set of ways to run arbitrary code. An earlier draft forbade shell metacharacters to protect such a list; when the list went, the restriction was left behind with a new rationale ("approval fidelity") attached to it. It has now gone too, since it bought no boundary — the same paragraph had to concede that `bash -c "rm -rf /"` contains no metacharacters — while costing pipes.

**The permission gate is the boundary.** Bash asks by default (`plugins/server/tools-bash/permission.hpp`) and the operator approves the command. This is coherent with the local, single-user server assumption above: the real threat is **model error, not model malice**. Against a mistaken model a prompt works; against an adversarial one holding a shell, only a container does — which is why the swap-out path (a plugin registering `bash` against a container or remote executor) matters more than any character-level rule ever could.

**Consent scoping** makes `Ask` livable without weakening it — see *Consent scoping* below.

**Persistent session state (cwd + env only), stateless process-per-call.** `cd` and `export` inside `sh -c` would die with the subshell, so the wrapper appends a trailer that reports the shell's final `pwd -P` and `env -0` on fd 9, and the session adopts them wholesale (a merge would resurrect variables the command deliberately `unset`). This keeps `cd`/`export` chaining across calls with no long-lived interpreter to hang, corrupt, or leak. The payload is validated, never trusted — a command can write to fd 9 itself — and anything unexpected leaves the previous state untouched, which is also what a command that `exit`s before the trailer runs produces. `{"restart": true}` resets cwd/env, and `/restart-shell` — registered by the *same* plugin — does the same from the command side.

**Limits.** No default kill deadline: a model cannot know how long a build takes, and a guessed deadline that was too short threw the work away. A call still running after core's `tools.auto_detach_s` (`ToolContext::auto_detach`) moves to the background as a task (below), which frees the worker; the one automatic kill is core's `tools.max_runtime_s` (`ToolContext::max_runtime`, 48 h), counted from the command's start, foreground and background together. An optional model `timeout`, in SECONDS (the same unit python_exec's `timeout` uses — ms granularity buys an agent nothing), may only be shorter; it is converted to ms at the parse and tool-input layers, and the process plumbing keeps its ms deadlines. A timed-out result says whose limit it was. Resource limits via `setrlimit` (child-side, before exec — hence fork + execve rather than posix_spawn, whose pre-exec functions may only call async-signal-safe functions). On timeout or cancellation the child's process group is killed *and* the child itself: the child sets its own pgid via `setsid()`, so between fork and that call `killpg` would find no such group and fail. Reaping is deadline-bounded rather than a blocking `waitpid`, because EOF on the pipes does not mean the process is gone — it can close its stdio and keep running. stdin is `/dev/null`: inherited, a command reading fd 0 blocks forever and competes for the operator's terminal. **Streams stdout incrementally through `ToolContext::emit_output`** rather than buffering to `max_output_bytes` — the cap (head ¼ + tail ¾, marker in the middle) still bounds the persisted result, and with pipes available the model can filter at the source (`| tail -50`) rather than being handed schema knobs to do it. Every invocation logged (command, exit code, duration).

That cwd/env map lives **inside the `tools-bash` plugin**, keyed by session id — core holds no bash state. The plugin therefore also registers a `SessionObserver` purely to implement `OnSessionEnded` and free the entry; without it the map would grow for the process lifetime. This is the canonical example of why plugin-owned per-session state needs a lifecycle signal.

### Background execution

The bash tool's `detach: true` is the same command through the same gate with a different WAITING arrangement, not a second tool: same rule, same `Disclose` (the string is identical, so the grant conjunction is identical), no new permission keys. `detach` is its one name: an alias (`run_in_background`) once kept for a post-trained habit let a model send both with conflicting values, and is gone. The acknowledgment returns immediately — `bg-N (pid P)` — and the result reaches the model later, through the same mechanism a non-blocking subagent's completion uses, generalized.

**The never-`nohup`/`&` rule, and the one mechanical trap it papers over.** Every bash invocation runs `<configured shell> -c '<command>'` (`/bin/sh` by default) with the child's stdout+stderr as the write ends of a harness pipe; every grandchild inherits them, so EOF means "the shell AND everything it spawned are done with stdio". A command like `nohup server &` (no redirect) would therefore hold the call. The drain's idle-after-reap rule ends that for a QUIET child: one that writes nothing for `kIdleAfterReap` after the shell exits is killed with the whole group and the result says why; one that keeps writing (`tail -f`, a chatty server) holds the call until the foreground wait moves it to the background — which is why the tool description says *never nohup/&* and routes to `detach` instead. The sanctioned escape is full redirection (`cmd > log 2>&1 < /dev/null &`): the child releases the pipe, the call returns at once, and the orphan survives session-end kill, the operator's runtime cap, and the atexit sweep — deliberately unsupervised, and the only way to leave something running past the session.

**Fail-fast on the trap (idle-after-reap).** Steering cannot cover every phrasing, so the drain adds a bounded backstop (`DrainOptions::idle_after_reap_ms`, set to `kIdleAfterReap` = 2 s by both bash call sites): once the shell has exited (peeked with `waitid(WNOWAIT)`, left unreaped so its pid and pgid cannot be recycled before the group kill) and an output pipe is still open, any data resets an idle countdown (a streaming grandchild keeps the run alive, still deadline-bounded); quiet past the window closes the pipes, kills the group, and returns `detached_grandchild = true` carrying the SHELL's real exit status — the result gets a one-line note pointing at `detach` / full redirection on success and error alike. The rule may only fire after the shell has exited: a live shell that goes quiet (slow build, test pause) is normal and must never be killed by an idle rule. The python plugin passes nothing (0 = today's exact semantics), so the shared runner changes nothing for it.

**The shape mirrors non-blocking subagents one level down.** The tool call acks; the task runs on its own thread; the result is **injected at a turn boundary** keyed to the *original* `tool_use_id` (a second tool-result user message carrying that id — the shape the session-naming rule already knows not to title, and which the OpenAI provider already tolerates for subagent completions). Nothing lands out-of-band, because a message between a `tool_use` and its `tool_result` is a hard 400.

**There is deliberately no output tool and no kill tool.** Mid-run output is the model's own redirect-to-file pattern — pipes and redirection are why bash has no schema knobs, and background changes nothing about that. Killing is `kill -- -PID`: the child `setsid()`s, so pid == pgid and one signal reaches the whole tree, via an ordinary bash call. The acknowledgment says both. (The operator's view is the `tasks` plugin's — `/tasks` and the `tasks-view` panel — fed by `SessionObserver::OnBackgroundTask`, so it lists every producer's tasks, python's too.)

**Three lifetime-safe handles on `ToolContext` make this possible without exposing session internals to the plugin:**

```cpp
std::function<bool(llm::Message)> schedule_injection;   // false = terminating or queue full
std::weak_ptr<const void> session_lifetime;             // expires with the session
std::function<void(const BackgroundTaskEvent&)> emit_task_event;
```

**Waiting inside the turn.** A preset whose turn may only end through a tool call (a node's `tool_choice: final`/`required`) cannot end its turn to wait for a result that arrives at the next boundary. The `tasks` plugin's `wait_tasks` and `wait_task` tools wait in the call instead -- `wait_tasks` for every pending task or the first to finish, `wait_task` for one by id -- and return the results inline. It takes each result out of the queue through a fourth handle, `claim_task_result(tool_use_id)` (`InjectionQueue::ClaimTaskResult`: the ungated, out-of-band `<task-result>` for that id, nothing else), so the result is delivered once and, gone from the queue, never wakes the session afterwards. **A producer stages a task's result before it reports the task's end** — `schedule_injection` first, the terminal `emit_task_event` after (`TaskRegistry::Finish` does both in that order for a registry body; a refused or throwing push is logged and the end still reported) — so whoever sees the end finds the result already staged: the tools claim it at once, and a result not in the queue by then never will be. It was delivered at a boundary, or dropped (a refused push, or a task killed with its session), so the tools' note names the `<task-result>` message without vouching that it is above. The other order left an instant where the task was over and its result nowhere — a session read settled in it, and the wait before a bounded turn's last round and these tools each needed a grace to bridge it. The cost of this order is cosmetic: a client may see the turn a result wakes start a moment before the task's terminal event.

The injection queue itself lives in `SessionChannels` — the `shared_ptr` block that already travels wherever a cross-thread handle needs one — so a watcher holding these past the session's death degrades (refusal, expiry, closed queue) instead of dangling. `Push` refuses after `Terminate` closes the queue, or when it already holds its bound of staged messages (`kMaxPendingInjections`), the same contract `Session::QueueInjectedMessage` has for subagent completions.

**Cancellation is deliberately asymmetric:**

| Event | Background task | Rationale |
|---|---|---|
| `BackgroundToolCalls` (ctrl+alt+b) | n/a — it is how a foreground call *becomes* a task | Ends the wait, never the process; see "Moving a running call to the background". |
| `CancelTurn` | **keeps running** | Outliving the turn that started it is the mode's entire purpose; the watcher holds no turn `CancelToken` for exactly this reason. |
| Session terminate | **killed** | The watcher polls `session_lifetime` and killpg + reaps on expiry — at most one poll slice (~100 ms) of lag. There is no synchronous plugin kill hook at teardown (`SessionObserver::OnSessionEnded` is fire-and-forget), so the expiry poll IS the mechanism. |
| Server process exit | **killed** | Detached watchers die with the process, but their `setsid`'d children would be orphaned — a process-global pgid set (pids leave it when the sidecar reaps them) plus an `atexit` SIGKILL sweep is the backstop; like every sidecar signal, the sweep reaches only a pid that is still an unreaped child at that moment. |

**Limits.** `max_background_tasks` (default 32, the plugin's own `plugins.d/tools-bash.json`) — over the limit is an **error result the model adapts to**, never a queue, matching the subagents plugin's `max_concurrent`. The deadline is the call's, foreground and background alike: the model's `timeout`, else core's `tools.max_runtime_s` cap — nothing may run forever on the operator's machine, but a long build is the point of the mode, so the cap is a safety net (48 h), not a budget. `RLIMIT_FSIZE` is identical to the sync path; `RLIMIT_CPU` is sized from the same deadline for every command, because a move to the background keeps it and the limit cannot be raised on a running process portably. The backstop only matters for a descendant that escaped the group.

**Session state is never adopted from a background completion.** The wrapper still reports final cwd/env on fd 9 — and the watcher still *drains* it, because a child blocked writing a full pipe never reaches its own exit — but the payload is discarded: a task's final state is stale by the time it reports, and adopting it would stomp whatever foreground calls set up in between. `restart` semantics are unchanged.

**Two artifacts, two audiences** (the same ruling as the running-tools panel): live output streams through `emit_output` keyed to the original `tool_use_id` — lossy, the operator's; the capped head+tail render is what gets injected — the model's, and the only copy that outlives the session. A `BackgroundTaskEvent` (started/completed/failed/timed_out/killed, additive proto oneof case) carries lifecycle to the client so a panel row can go terminal; the authoritative result is the injected message and the persisted transcript, never the status channel.

**The wake, and why it is on by default.** A completion landing while a turn runs is flushed at a tool-cycle boundary or turn end; one landing while the session is *idle* would wait for the next turn — so `settings.json`'s `"background_wake"` (default `true`) makes the worker's wait predicate (`ShouldWakeForInjections`) notice the pending injection and run a **seedless turn** whose user content is the injected messages themselves. A result landing while the turn's *last* reply streams is the same case a moment earlier: the turn-end flush drains it into the history after that reply, where nothing answers it, so the predicate also reads the history — after a natural model stop, a tail of machine-written messages past the model's last word (`WorkingHistory::Unanswered`, `kNotice`) wakes the worker like a queued one. Without it the session settled with the result unanswered, and a `minimal run` waiting on the work exited at `SessionIdleEvent` without it. A task's result is never in flight with the task already over: a producer stages it before reporting the end ("Waiting inside the turn"), so until then the task counts as live, and after it the result is queued — a sweep never reads the session settled before the turn the result wakes. The same tail after a turn that **failed** — the wake turn's own provider call, or the call after a tool round's boundary flush, gave up — wakes the worker again too, but only for a transient failure (`TurnError::transient`: a retryable provider error that outlasted its retries; a refused request fails the same way when resent) and at most `kMaxFailedTurnRewakes` (2, `agent/policy.hpp`) times in a row: each rewake runs the full retry policy again, so the bound rides out a longer outage without letting a dead backend loop. Past it the results wait for whatever starts the next turn. A failed turn's own *prompt* is never retried this way — that is the user's to resend. The tools tell the model its detached work reports back on its own; without the wake that report waits for a user message nobody knows to send. A wake is a real provider call, so `false` remains an operator's choice, resolved once per session at creation. When it fires, `TurnCompletedEvent` is emitted like any turn — a headless client that closed its side must still learn the turn happened.

**Moving a running call to the background (ctrl+alt+b, and after the foreground wait).** The operator, not the model, can decide mid-run that a foreground call should stop holding the turn: `turn.background` (ctrl+alt+b) sends `BackgroundToolCalls`, a reader-thread event like `CancelTurn`, and `Session::BackgroundTools` bumps a *generation* on the turn's `CancelToken` (`RequestBackground`). A generation, not a flag: `ToolExecutor::Execute` snapshots it into `ToolContext::background_base` right before `execute()`, and `BackgroundRequested()` is true only for a bump after that — so a press applies to the calls running when it lands, never to the round's later calls. A tool opts in with `Tool::backgroundable()`, which rides `ToolExecutionEvent{started}.backgroundable` so the client answers a press with nothing to move on the notice line instead of sending it. Nothing is killed, ever; a call that cannot move simply keeps running.

- **The automatic move.** Core hands every call the operator's foreground wait (`tools.auto_detach_s`, `ToolContext::auto_detach`, 2 min). A backgroundable tool still running past it moves its work exactly as on alt+b, and its result says the work is still running as task X — do other work, or wait for X with `wait_task`. Nothing is killed and the work is preserved: a model never has to guess a deadline to avoid holding the turn. A tool that cannot move (no deferred-completion channel) keeps waiting; one whose move is refused (its task limit) clears the wait and keeps waiting, so the move is tried once.
- **bash** passes the request as `DrainOptions::handoff`: the drain stops *without* killing and hands back the live `Launched` (open fds, unreaped pid) plus what the sinks read so far. `BackgroundTaskRegistry::Adopt` gives that process to a watcher exactly as `detach` would have, under the call's deadline minus the time already spent; the tool returns the output so far plus the `detach`-style acknowledgment, and the rest of the output and the exit status are injected at a turn boundary. Session state is not adopted, as for any background command. A refusal (the task limit, the ceiling already spent, no watcher thread) hands the process back untouched — never a kill — the call keeps waiting in the foreground, and the row says why on the live channel.
- **python_exec** treats it like the foreground wait running out: the sync wait DEMOTES (`WaitOutcome::kBackgrounded` on alt+b, `kDemoted` at the wait's end), the interpreter is untouched, and the result arrives as an injected task result.

## Asking the user — the `tool-ask`/`ask-view` plugin pair

**The model can ask the operator structured questions and block on the answer.** The `ask_user` tool (bundled server plugin `plugins/server/tool-ask/`) turns 1–4 questions into one modal at the client and returns the answers as its tool result. Each question has labeled options with human-facing descriptions, optional multi-select, and an optional free-text answer. The modal and the transcript row belong to the bundled client plugin `plugins/client/ask-view/`. **Core knows no ask**: it has no ask messages, types, modal or tool name. What core has is the generic mechanism the pair runs on, the *plugin prompt*.

**Plugin prompts are core's third blocking prompt shape**, beside `PermissionRequest` (consent, with a grant model) and `ConfirmationRequest` (a command's flat options). Those two are core's own questions. A plugin prompt is opaque: `PluginPromptRequest{request_id, kind, payload_json}` goes out, and `PluginPromptResponse{request_id, outcome, answer_json}` comes back. Core never parses either JSON side past well-formedness. The seam is `ToolContext::prompt_user` (`tools/prompt.hpp`), a `std::function` produced by the agent loop's ctx-builder from the session's `PromptBroker`, following the `schedule_injection` pattern. `SessionParams::prompt_broker` is OPTIONAL, unlike `confirmation_broker`: when it is null the handle stays null and a tool treats that as `Unavailable`.

**The wire half is `WirePluginPromptBroker`**, the twin of `WireConfirmationBroker`. It uses the same `PendingRequests` rendezvous: register before publishing, first answer wins, `PluginPromptAnswer` as the third `PendingAnswer` alternative (a cross-delivered answer of another kind cannot be read structurally), and `unattended_prompt_timeout_seconds` as the optional bound. It reports five outcomes so the model is never told the wrong story:
- `Answered`, `Dismissed` and `Unavailable` come from the client.
- `TimedOut` is detected by `WirePrompt::AskDetailed` (no answer, session alive, full timeout elapsed).
- `Cancelled` covers a turn cancel or session end.
- An `ANSWERED` response whose JSON does not parse, is over 256 KiB, or nests deeper than `llm::kMaxJsonDepth`, fails closed to `Dismissed`.

**Validation belongs to the tool that asked**, because only it holds the request its answer answers. tool-ask checks each slot and fails closed: a selected label must be one the question OFFERED, a single-select question takes at most one pick, free text is accepted only if the question allowed it and never mixed with a selection. An invalid slot becomes "the user did not answer", never an invented label. A submission with nothing answered counts as a dismissal. No outcome is a tool error, because an error would invite a retry. The tool opts out of parallel dispatch (`parallel_safe() == false`) because each tab has one modal slot. It is allowed by default (`plugins/server/tool-ask/permission.hpp`): the tool IS the prompt, so gating a question behind an Ask permission would double-prompt.

**Client routing is by kind.** A pending prompt is the third modal slot next to permission and confirmation. The slots are mutually exclusive in `SessionState` (each `Set*` clears the others), layered below the security prompts, and rebuilt on a new `request_id`. `TabMaintenance` hands the prompt to the `PromptRenderer` registered for its kind (`minimal_client_plugin_register_prompt_renderers`; a duplicate kind is fatal at startup, like every name). A kind with no renderer, or a renderer whose `Make()` throws, is answered `UNAVAILABLE` immediately, so the server worker is never left parked on a prompt no one can draw. A pending prompt sets `Waiting`, which shows as the `!` attention glyph on a background tab. A subagent's ask surfaces in its unit's tab, marked as the subagent's (§ *TUI layout*, "Approvals across a unit"): the renderer receives the asking session's agent name and its `origin` to say who is asking. `PromptResolvedEvent` dismisses the modal on every other attached client. The headless client answers every plugin prompt `UNAVAILABLE`: in `RunTurn` for the parent and in `SessionClient::Attach` for every subagent stream. Bypass's blind first-option answer is for destructive-command confirmations; it must not put opinions in the user's mouth.

**The ask modal (ask-view).**
- Enter on a single-pick list picks the highlighted row and moves to the next question. Picking "Type your own answer" moves into its text line instead.
- `1`–`9` pick or toggle a row; Tab skips a question.
- After the last question comes a frozen review list: Enter submits, Esc goes back to editing. A lone single-pick question skips the review.
- Esc in the text line only leaves the line. Elsewhere Esc dismisses, but a second press is needed once anything is answered.
- While reviewing, everything that could change the picks is consumed EXCEPT Ctrl+C, which still reaches the root dispatch's turn-cancel.

The pick is recorded by the modal rather than inferred from FTXUI's `on_change`, because the Radiobox's render-time clamp already makes row 0 "selected" and would otherwise swallow a deliberate pick of row 0.

**The transcript row is a display kind, not a tool name.** tool-ask's result carries a display payload of kind `ask` (outcome plus each question's answer). ask-view's `DisplayRenderer` for that kind draws the row and declares `collapsed_by_default() == false`, because the row is the user's only durable record of what they answered. Keying by kind is what keeps both the rendering and the expanded default working when an operator aliases the tool (`plugins.json` aliases rename tools, not kinds).

## Search tools — the `tools-search` plugin

**`grep`**, **`grep_files`** and **`glob`** are bundled plugins, not core — the same standing as `tools-fs`/`tools-bash`. All allow by default (`plugins/server/tools-search/permission.hpp`), with the `out_of_workdir` ask fold applying when the search root escapes `project_root` and the grep tools denying dotenv files like `read`; all declare `path_confinement_supported()`/`ExtractPath()`, and none holds per-session state, so none needs a `SessionObserver`. `grep` returns matching lines (with optional context) and `grep_files` the files that match (`path:N`): two tools rather than an output mode, because the context fields applied to one mode only and `head_limit`/`offset` changed unit with it. Each counts one unit — output lines, or files — so a page may end inside a block and the next one goes on from there. `glob`'s pattern and the grep tools' `glob` field anchor alike, gitignore-style: without `/` at any depth, with `/` at the search root.

**The regex engine is RE2, and the reason is the session worker.** Grep patterns are model-authored, and a backtracking engine (std::regex, PCRE2) hands the model a way to wedge the worker thread with a pathological pattern, and grep runs on the worker with no move to the background to give the turn back. RE2's linear-time guarantee makes that failure mode *unreachable* rather than bounded, which is why a dependency was added for something `std::regex` technically covers. RE2 also means no backreferences/lookarounds; the tool description says so, because the model is the one writing the patterns.

**Real `.gitignore` support, with one deliberate deviation.** Per-directory `.gitignore` files stack with git's precedence (deeper file overrides shallower, last matching rule in a file wins — which is what makes `!` re-inclusion work), covering anchoring (`/` prefix or interior slash), dir-only (trailing `/`), `**` in its three special placements, character classes, and `\#`/`\!` escapes. Braces are literal characters, as in git — the *glob* tool's `{a,b}` alternation is a different caller with different semantics, and the translator takes a flag rather than letting the two silently disagree. The deviation: the git **index** is never consulted (no git dependency, the same call `SuggestPaths` made), so untracked-but-unignored files are searched — exactly ripgrep's default behaviour. A line whose pattern cannot be translated (unterminated `[`) becomes a rule that never matches rather than voiding the file's other rules: one malformed line cannot silently widen what a search returns.

**Symlinks are never followed** — directories because a symlink loop is the classic traversal wedge, files because a symlink can point outside the search root and silently search beyond where the model aimed. `.git`/`.hg` are skipped wherever the walk meets them (a search rooted at one is searched as asked, like an ignored directory named by `path`), ignored-directory pruning is git-faithful (nothing under an ignored directory is considered, which is also why re-inclusion under one is impossible here as in git).

**Bounded the same way as everything else that runs on the worker.** Traversal is a per-directory name-sorted DFS (deterministic output — a model diffing two calls should see signal), reads each candidate file whole under `grep.max_file_bytes` (the walker skips larger files and *discloses the skip* — a bare "no matches" over a partial walk would be a false negative), detects binary files with the same NUL-in-first-8-KiB heuristic as `read_window`, polls `is_cancelled` per entry, and carries a wall-clock `timeout_ms` per invocation. RE2 already removed the regex-shaped hang; the timeout bounds the *walk*, which is O(tree). Results are capped at `head_limit` with a truncation footer in the text — the model has no structured channel, the same rule as `read`'s pagination footer — and a budget-stopped total is reported as "at least N" rather than a falsely exact count. Both grep tools stream through `ToolContext::emit_output` like bash does. **Emitted paths are project-root-relative regardless of the search root** (absolute when the search root is outside the project) — the walker matches gitignore rules and glob patterns against walk-root-relative `rel_path`s, and the prefix joins at emission only (`OutputPathPrefix` over `ProjectRelativePrefix`, which the `@`-mention tree frames share) — so a result line is a literal `read` argument. Inside the project that is the same paste-ready project-relative form the mention frames honor; outside it the line is the canonical absolute path, which `read` gates like any out-of-workdir path (mention frames never reach that case: outside-root mentions are dropped before the prefix is computed).

**Both are tools, not bash.** Pipes exist and `rg` remains reachable through bash for anything these can't express; the dedicated tools earn their keep on structure (line numbers, context blocks, counts) and on respect for ignore rules without the model having to construct a filter. `bundled/agents/plan.md` points the model at them first.

## Web tools — the `tools-web` plugin

**`web_fetch`** and **`web_search`** are one bundled plugin (S3), not two: both need the HTTP client, the settings parsing, and (for `web_fetch`) the truncation path, and splitting them would duplicate all of it for a genuinely small feature. Their gate is the plugin's own permission model, per **host** (`host_permission_model.hpp`: `{default, hosts: {glob: mode}}`, most specific glob wins, an unmatched host asks): a fetch's risk is where it goes, which no path or command pattern expresses. `web_fetch` is judged by its URL's host, `web_search` by the configured backend's — the only host a search contacts — and a redirect to another host is refused and handed back as a new fetch, gated on its own, so a decision made for one host never carries a request to another. (Under the category model they were `Execute` once, which meant running them unprompted also required allowing bash.)

**`web_fetch`'s SSRF guard resolves, not string-matches.** `url_policy.cpp`'s `CheckUrl` parses the scheme (http/https only) and the host, then — unless `fetch.allow_private_hosts` — runs the host through `getaddrinfo` and refuses any resolved address that is loopback, private (RFC 1918), link-local (including `169.254.169.254`, the cloud-metadata address and the single most common real-world SSRF target), or unspecified. Resolving rather than matching the literal host is what defeats DNS rebinding: a hostname that *resolves* to a private address is caught exactly like the literal IP. The check reruns on every redirect hop, not just the first request — a same-origin-looking chain that ends inside a private network must not slip through.

**Redirects are followed manually, never handed to libcurl's `FOLLOWLOCATION`.** `HttpClient` never sets it, so a 3xx response comes back as an ordinary `HttpResponse` the tool inspects itself: an **absolute** `Location` is re-validated through `CheckUrl` and re-fetched, up to `fetch.max_redirects`; a **relative** one is refused outright rather than resolved (correct relative-URL resolution is RFC 3986 machinery this tool does not implement — declining is more honest than guessing wrong and following somewhere unintended).

**HTML → text is hand-written, not a new dependency.** `html_text.cpp` strips `<script>`/`<style>` content wholesale, turns block-level tags into line breaks, decodes the common named and numeric entities, and collapses whitespace — no DOM, no malformed-markup recovery beyond "don't hang". This is a deliberate departure from the tree's own precedent (the bash command scanner graduated to tree-sitter-bash), but that graduation was forced by a *security* failure mode (under-disclosing commands to a permission decision); a mis-parsed page here is cosmetic, not a boundary. A real HTML library is the natural follow-up if that stops being true.

**`web_fetch` bounds what it returns, and spills the rest.** The model-supplied `max_bytes` (default `fetch.default_max_bytes` = 64 KiB, ceiling `fetch.max_bytes` = 256 KiB, `0` = the ceiling — clamped and disclosed exactly like `read`'s window) truncates the returned text, *after* HTML→text, so the model pages through exactly what it would otherwise have seen. The overflow goes to `<project_root>/.minimal/tool-output/<session>/<url-hash>.txt` (the shared `tools::ToolOutputSpill`), a path the result footer names: the model reads only text, so "there is more" has to be a PATH it can hand to `read` (which confines to the project root), not a structured handle. The spill name is a server-side FNV-1a of the URL — a cache key, not a security boundary: the same URL overwrites its file rather than accumulating one per fetch, and a failed spill degrades to truncation with an honest footer rather than a pointer that leads nowhere. This layers on top of the two existing caps (HttpClient's 8 MiB buffer, the agent loop's `tools.max_result_bytes`), which bound the *system*; this one bounds what a single turn needs.

**`web_search` is one generic tool; each search API is a backend plugin.** tools-web owns everything that is the same for every API -- the tool's schema and description (config-independent), input validation and clamping, cancellation, the scheme check, the timeout and transfer, the key (bound to `search.api_url`'s host), row formatting, the capped and degraded notes, and the permission host. A backend (`search-searxng`, `search-brave`, `search-ateve`) only translates: a query into the API's request, its response into rows or a classified error (auth, billing, rate, bad request, server, shape) whose message never quotes the body. It implements the contract header `plugins/server/tools-web/include/minimal/ext/tools-web/search_backend.hpp` and is Provided as `tools-web.search.<name>`; `search.backend` names it, and the host resolves it per search, so load order does not matter and a missing one is a clear tool error and a config-check failure. A request a backend builds for another host than `search.api_url`'s is refused: the permission model ruled on that one host. An unconfigured `search.api_url` is not an error: the tool is simply not registered (the setting is restart-only), so the model is never offered a tool that can only fail -- or an error that invites it to edit the operator's config.

**No result-size cap of its own.** The agent loop's tool-result ceiling (S1, `tool_round.cpp` → `CapToolResult`) applies to every tool's output at one chokepoint regardless of source, including these — a page far larger than that ceiling is cut centrally with the same shape every other tool's oversized result gets.

**Tool output is sized for a context window, and spilled past it.** Every cap on what a tool hands the model is in the tens of kilobytes (bash/python `max_output_bytes`, read's `max_bytes`, web_fetch's `default_max_bytes`: 64 KiB), because dense output — paths, hex, JSON, escaped control bytes — tokenizes at 1–2 bytes per token, not the 4 the estimate assumes: a 1 MiB cap let one failed command put ~700k tokens into every later request. Core's ceiling is the smaller of `tools.max_result_bytes` (256 KiB) and `tools.max_result_window_percent` (10%) of the window converted at `agent::kConservativeBytesPerToken` (2). Past a cap the start (¼) and the end (¾) are kept, cut on UTF-8 boundaries, and the output (up to `tools::kSpillMaxBytes`, 64 MiB, then a marker) is written by `tools::ToolOutputSpill` to `<project>/.minimal/tool-output/<session>/<tool_use_id>.txt`, opened without following a symlink — inside the project root, so `read`/`grep` reach it without a prompt; bash and python stream it there from the drain (`CappedBuffer`'s spill), never holding the full output in memory. Core's own spill is `<tool_use_id>.result.txt`, so it never overwrites a tool's full stream with the tool's already-cut text. The directory has its own `.gitignore`, and each session keeps its newest `tools::kSpillKeepPerSession` files — plus any a spill still has open, and the one just finished, so a background task's file, written for hours, is never pruned under it or out from under its own result.

**A session must always be able to compact.** The summarizer re-sends the whole history, so a context pushed past the window by tool output fails the rescue exactly like the request it rescues — a session that can neither continue nor compact. Two guards keep the compaction headroom (`agent::kCompactionHeadroomPercent` = 10% of the window, at least `kCompactionHeadroomMinTokens`) free:
- *Prevention.* Before a round commits, its results share the room left: window − current context (the larger of the reported occupancy and the estimate) − headroom, converted at `kConservativeBytesPerToken` because the new output is unmeasured (`RequestBuilder::ToolRoundRoomBytes`, `FitRoundResults`). Results under the fair share keep everything; the larger ones are cut to it (never below `kMinFittedResultBytes`) and spilled — or point at the file the per-result ceiling already wrote.
- *Recovery.* `Compact` elides the largest tool results in place (`ElideLargestToolResult`, working history only — the transcript and spills keep the text; no message moves, so the cut stays valid) until its own request fits the window with the headroom. After a provider overflow the estimate counts at the conservative ratio, since the context is known to be too big and dense output is what the estimate undercounts.

## The tools-python plugin — persistent interpreters

**`python_exec`** and its companion tools are one bundled plugin, plus `/python` and a `SessionObserver`. The tool deliberately reintroduces the long-lived interpreter bash's design avoids ("no long-lived interpreter to hang, corrupt, or leak"): that is its entire value — a session-persistent Python state (globals, imports, live connections) — scoped to a session and killed on its end. The permission gate is the boundary, same as bash: `python_exec` asks by default, `parallel_safe() == false` (per-session state; the serialized queue is the semantics), disclosure names the resolved interpreter binary.

**State is per-session; the environment is per-project.** One interpreter process per session (its own globals, its own lifetime); ONE venv per `project_root` (`<project_root>/.venv`, created on demand: `uv venv`, else `python -m venv`), shared by every agent, tab, and subagent in that project. No per-preset venv override in v1 — the declared-contract machinery below makes the genuine collision case (pinned versions) loud instead of isolated, and an override is a purely additive v2 escape hatch.

**The declared contract rides the preset's `tools-python` entry's `options`** — `packages` (pip specs) and `requirements` (project-relative paths) — parsed once per preset by the plugin's state binder (a malformed contract fails the preset's resolve, named) and delivered per-invocation on `ToolContext::preset_state` (§ Core tools). The interpreter records what it was started under, and EVERY call diffs the current resolution against it:

- purely **additive** entries are auto-installed into the shared venv (per-project install mutex; additive only) and are immediately importable by the running interpreter — a preset switch that merely adds packages needs no restart and loses nothing;
- a same-name **different-spec** declaration (`foo==2` vs the running session's `foo==1`) is a one-time rejection: the shared environment is never silently re-versioned under other agents. Declared conflicts are loud; undeclared ones (hand-run pip) are unfixable by any venv scheme and are today's bash status quo;
- a **bare interpreter** (started when no venv existed) whose resolution now lands on a venv gets a one-time notice — auto-ensure cannot help a running system-python interpreter; `python_restart` moves the next `python_exec` into it.

The diff is over DECLARED sets, never `pip freeze` — what the agent installed by hand mid-session is legitimately invisible to the contract.

**Waits demote, never destroy — with one kill deadline.** The interpreter is shared session state, so killing it costs everything, and a timer whose failure mode is "redo all your work" has no business firing early. Hence: `python_exec` waits synchronously up to core's foreground wait (`ToolContext::auto_detach`, `tools.auto_detach_s`) — at its end, on alt+b, or on `CancelTurn` the request DEMOTES to async delivery, and `detach: true` demotes at once (the ack returns immediately and the result is injected at a turn boundary, before the model's next reply). "The agent sent a long-running computation and came back late" ends with the result waiting in the injection queue, not with a wiped session. The interpreter's clock is the session's clock: killed by session terminate (the reader thread's `session_lifetime` expiry poll — the same mechanism background bash uses, because `OnSessionEnded` is fire-and-forget), the atexit pgid sweep at server exit, or an EXPLICIT kill. The ONE destructive timer is the request's kill deadline: the model's optional `timeout`, never past core's cap (`ToolContext::max_runtime`, `tools.max_runtime_s`, 48 h), which applies when it passes none — counted from when the request starts RUNNING (queue time excluded); on expiry it soft-interrupts, and a request that ignores SIGINT for `grace_seconds` is hard-killed, with the state loss named in the injected failure.

**Polling without blocking: `python_tasks` and `python_output`.** Background runs acknowledge immediately, so the model needs a way to ask "is it done / what has it printed" without parking a tool call. The driver write-throughs every chunk written to the running request's stdout capture onto fd 4 (unframed — the strict FIFO means at most one request runs, and each reply's `streamed` byte count marks exactly where one request's bytes end, so a reader that falls behind never hands a finished request's tail to its successor); process-level output on the diagnostics pipe (subprocesses, `os.system`) is attributed to the running request too, best-effort. The reader thread drains both into a head+tail `StreamRing` (bounded per interpreter, gap markers where bytes fell out) and mirrors it to `emit_output` for the operator's panel. `python_tasks` serves a status listing from the task registry, and `python_output` byte-offset slices (`offset`, negative from the end, and `length`) of the live ring — or of the authoritative capped capture once the task finished; a small finished-completions ring keeps tasks visible through the completion→injection gap. stdin is the mirror image: fd 5 carries a dedicated user-stdin channel (`python_input`), so `input()` parks the code until fed — interruptible like any blocking call — instead of failing or eating a protocol frame.

**Explicit kills, two granularities, two tools.** `python_interrupt` sends SIGINT out-of-band (never through the queue — a stuck driver cannot read one): the running request fails with `KeyboardInterrupt` and the interpreter survives with its state; the tool waits a grace period and reports honestly — "interrupted" (a response arrived), "nothing was running" (the driver reports spending the signal), or "no reaction" (a non-interruptible C extension). `python_restart` / `/python restart` SIGKILL the group: pending async requests get injected error results (the session is still alive and must learn), and the next `python_exec` auto-restarts.

**The driver, not `python -i`.** The line REPL is unusable over pipes (prompt echo, stderr interleaving, no framing). The plugin launches `<venv>/bin/python -I -c <embedded driver>` speaking one-JSON-line-per-request over fds 0/3 (enriched: `exc`/`exc_msg` naming the exception class on failures, `streamed` for live-stream reconciliation; every free-text field capped at `max_capture_bytes`, from which the parent derives its line limit); the child's REAL stdout/stderr go to a diagnostics pipe, so executed code writing to "the real stdout" cannot corrupt the protocol. The loop is a serialized FIFO — a blocking MSRPC call queues everything behind it (the chosen semantics; each acknowledgement reports how many requests it queued behind). The reader thread owns every write to the request pipe (`Submit` only queues and wakes it), so a large request behind a running one never parks the session worker. Sabotage hardening (model error, not malice): executed code's `sys.stdin` reads the dedicated user-stdin pipe (fd 5, `python_input`) rather than the protocol, per-stream capture caps driver-side, one SIGINT handler keyed on driver state (raise only while user code runs; report idle interrupts; defer during bookkeeping) instead of per-window guards, and anything that corrupts the channels ends in a HardKill from the reader — killed and reaped, injected errors, auto-restart on the next call. The reader thread is the liveness source of truth, and it is JOINED by the destructor after a HardKill: a detached self-owning reader would leak one python process per session that ended without an explicit kill.

## Permission model — `src/server/tools/`

Core owns the permission **machinery** and is never plugin-replaceable there: the mode lattice, resolving defaults and preset slices, the folds that only narrow, run modes, grant ownership, explanations. Core owns **no rules**: every tool's rule belongs to the plugin that registered it, because only that plugin knows what its tools reach — a path, a command line, a host, an MCP server, a skill. Two seams are pluggable, and neither reaches the machinery:

- **The decision source for `Ask`** — who answers when the machinery has resolved a mode to `Ask` and no grant satisfies it. A plugin may register a `PermissionAdvisor` that answers automatically and abstains to the human (`docs/EXTENSIBILITY.md` §3).
- **The rules for a plugin's own tools**, in one of two forms, registered from `minimal_plugin_register_permission_models`:
  - a **`PermissionSpec`** (`tools/permission_spec.hpp`) — declarative: per tool a default mode, what pattern rules match (nothing, the canonical path, or the command line and its stages), whether the tool is path-bearing (so `out_of_workdir` applies), and default deny globs. Core parses the plugin's slices against it and resolves the per-tool rules. Most plugins.
  - a **`PermissionModel`** (`tools/permission_model.hpp`) — for rules of another shape (per-host for the web tools, per-server for MCP tools, per-skill): the plugin **claims** its tools, owns its slice's shape whole, and answers each call itself.

Either way the defaults live in ONE file per plugin, `plugins/server/<plugin>/permission.hpp` (core registers no tool of its own), so "what can this tool do by default, and what can be configured" is never a hunt — `scripts/check_permission_specs.py` (the `permission_specs` ctest) enforces that the file exists for every bundled plugin that registers tools, that a `PermissionMode::` value appears nowhere else in the plugin's code (comparisons and model implementations excepted), and that the plugin's README documents each tool under `## Permissions`.

```cpp
enum class PermissionMode { AlwaysDeny, Ask, AlwaysAllow };   // ordered: Deny < Ask < Allow
// The lattice meet. allow+ask=ask, ask+deny=deny, deny+allow=deny.
PermissionMode most_restrictive(PermissionMode a, PermissionMode b);

struct PermissionRequest { std::string session_id, tool_name, summary, plugin, reason; nlohmann::json tool_input;
                           PermissionDisclosure disclosure;
                           std::vector<AskCause> ask_causes; std::filesystem::path project_root; };
                           // server-side only: tool_input (advisors, hooks); ask_causes,
                           // project_root (advisors)
class PermissionChecker { public: virtual PermissionDecision check(const PermissionRequest&) = 0; };  // blocks

// tools/permission_spec.hpp -- a plugin's declarative defaults
struct ToolPermissionSpec { std::string tool; PermissionMode mode; PatternSubjectKind patterns;  // kNone|kPath|kCommand
                            bool path_confined; std::vector<std::string> deny; std::string mode_of;
                            BriefNote brief_note;  // the plugin's paragraphs for the permissions brief
                            bool own_keys_only;  // bash_read
                            bool reads_only; };  // read roots lift its outside default
struct PermissionSpec { std::vector<ToolPermissionSpec> tools; PermissionMode out_of_workdir; };

// What the executor consults for every tool no model claims: the specs resolved over one preset's slices.
struct ModeRule { PermissionMode mode; std::vector<PermissionPatternRule> patterns; std::string source; };
struct ToolRule { ModeRule call; std::optional<ModeRule> outside;    // outside: path tools only
                  bool staged; bool reads_only; BriefNote brief_note; };  // what the brief reads
struct PermissionPolicy {
    std::unordered_map<std::string, ToolRule> tools;            // by permission key; absent = Ask
    std::shared_ptr<const PermissionPolicy> operator_only;      // set for a project-local preset: its floor
};

// tools/permission_model.hpp -- a plugin's own rule shape, for its OWN tools
class PermissionModel {
    virtual bool Claims(std::string_view permission_key) const = 0;
    virtual PermissionLayer BuildLayer(const json& operator_slice,  // plugins.d/<plugin>.json "permissions"
                                       const json& preset_slice,    // the preset's `plugins: {<plugin>: {permissions}}`
                                       bool preset_trusted) const = 0;
    virtual PermissionAnswer Resolve(const PermissionQuery&) const = 0;              // {mode, why, model_why}
    virtual std::optional<PermissionAnswer> ResolveSubject(const SubjectQuery&) const;  // non-tool subjects
    virtual ModelRules DescribeForModel(const void* layer) const;  // the permissions brief's entries: no config keys
    virtual nlohmann::json DescribeSlice() const;   // the slice's /config form field
};
```

**Defaults and presets.** A plugin's rules come from three places: its spec's defaults (`permission.hpp`), which alone must make every bundled preset work < changed defaults, rarely needed (the `"permissions"` member of `plugins.d/<plugin>.json`, which `PluginLoader` lifts out before the plugin's own parser sees the file, so no plugin schema has to know about it) < the preset's slice, what users actually write (its `plugins:` entry's `permissions`, a rule for one tool under the tool's name — `PresetPermissionSlices`). For a spec, a key a preset sets **replaces** the default's value for that key — lists are never merged, so what a preset writes for `deny` is the whole deny list and nothing `plugins.d` wrote leaks back into it — and keys resolve independently; within one place a tool-level key beats the plugin-level one (`ResolveSpec`: preset tool, preset plugin, `plugins.d` tool, `plugins.d` plugin, `permission.hpp`). Whole-key replacement over per-glob merging is deliberate: a merged list makes the effective rule a function of every file that ever spoke, and the one place a reader would look — the preset — would no longer show it. A malformed slice (an unknown key, patterns on a tool that takes none, `out_of_workdir` on a pathless tool) is a load error naming the key, never ignored: a typo that silently stopped protecting something is the failure that matters.

**A project-local preset can only narrow what the defaults give.** Its `PermissionPolicy` carries `operator_only` — the same specs resolved without the preset's slices, i.e. the `permission.hpp` defaults as any `plugins.d` file changed them — and every answer is folded most-restrictively with it, so a repository's preset can tighten the defaults and never loosen them. A model enforces the same for its own slice from `preset_trusted` (tools-web folds per host, mcp per server and tool; the skills model clamps each entry to what the defaults give that name, a preload counting only as an allow, so a repository cannot put every skill in its own prompt).

**Why plugin-owned rules do not widen trust:** a plugin already runs arbitrary code in-process and its tools' `execute()` can do anything, so ruling on its *own* tools adds no power. What it may not do is rule on another plugin's tools: a spec or model claiming a foreign tool is fatal at startup (`PermissionModelRegistry::ValidateClaims`), and a tool inside a namespace a plugin reserved (`mcp__`) is governed only by that plugin's model — a tool there that no model governs resolves to `Ask`. A registered tool no spec or model governs asks on every call, and the startup check names it. A model that throws answers `Deny`.

**Why there are no categories.** The model this replaced classified each tool as `read_only` / `file_write` / `execute`, with `network` and `out_of_workdir` as extra dimensions, and set modes per class in a central `permissions.json`. The classes were core's guesses about plugins' tools, and every plugin that did not fit bent them: MCP tools carried a placeholder category the gate ignored, the web tools needed a network dimension (they were `Execute` once, so running them unprompted required allowing bash), the skill tool was "read-only" while handing the model new instructions, and a preset's `permission:` block needed per-tool spelling aliases to land anywhere. A per-plugin spec states the one fact core needs per tool — its default and what its patterns match — and the plugin is the only party that knows it.

**The permissions brief is data from core, words from plugins.** What a session's model is told of its rules up front (the `permissions-brief` context contributor) is assembled from structured rules core owns: the resolved `PermissionPolicy` for the keys no model claims, and each claiming model's `ModelRules` (`DescribeForModel`), split once per session by `tools::RulesForModel`. The prose -- the allow-only and denied wording, each model's `<name>=<mode>` line -- is the brief plugin's. What only a tool's plugin can explain about reading its rules (how tools-bash cuts a command into stages, what its redirects and substitutions mean) travels as that spec entry's `brief_note`, copied onto the resolved `ToolRule` and said once wherever the rule is listed. Core once wrote the shell paragraphs itself for any rule whose patterns match a command line, describing one plugin's parser for every plugin's command tool; now a command tool whose spec writes no note gets none, and none appears without tools-bash.

**Composition order in `ToolExecutor::Explain`** — every step after the first is a `most_restrictive` fold that can only tighten:

1. **The tool's own rule.** The permission key (never an alias), resolved by the claiming model, or else by `PermissionPolicy::mode_for` over the tool's `ToolRule` (pattern subject: the canonical path for path tools, the command line and its stages for bash). Among matching patterns a deny wins outright, else the most specific (ties to the stricter); bash's allow needs every stage won. A project-local preset's `operator_only` floor folds in here.
2. **Outside the project:** only for a `path_confinement_supported()` tool whose resolved path escapes `project_root` (or does not resolve — fail closed), fold in the tool's `outside` rule (`out_of_workdir`, its globs matching the canonical absolute path). For a rule that only reads (`reads_only`) and a path under a **read root**, the outside rule's default mode is replaced by allow: its patterns still decide. The same holds for the files a call reads beyond its subject (`Tool::ReadsFiles`) and for each file a walk reaches.
3. **The files a call reads or writes beyond its subject** (`Tool::ReadsFiles` / `WritesFiles`: bash's redirects and known readers' operands), each judged by the tool's sibling path rule (`read_rule()` / `write_rule()`), outside-the-project fold included. A write the tool cannot place is judged as one outside the project at an unknown path.
4. **The tool's own narrowing** (`Tool::mode_override_for`; the skill tool marks `ask` skills).
5. **Then** `apply_run_mode()`.

Every step whose own answer is ask adds an `AskCause` (below), so an ask names them all.

A child session's executor is built the same way from its own preset: no rule of its parent's reaches it (§ Subagents, "Role and stance"); the grants it reads are its unit's (§ *Consent scoping*).

**Read roots.** A plugin whose own content lives outside projects and is read by path registers the directories (`ToolRegistry::AddReadRoots`: a source asked with the session's project root), under the registration window's attribution: a plugin that is not loaded contributes none, and a failed load's rollback drops them. The skills plugin registers its skill directories, the memory plugin its entry directories — each a project's only for a trusted project, by the trust check it already applies to loading. Core knows only the mechanism: canonical, absolute roots counted once (two plugins may name the same directory), and the lift above, which never touches a write and never outranks a pattern, so an operator's `deny` still wins. How broad a root is, is the plugin's call; the bundled ones never name `/`, the home directory or above it (a test pins it). The system temp dir is not a read root: the bundled presets allow it by `out_of_workdir` pattern, where an operator sees and tunes it.

Step 2 must be a *fold*, not a substitution. If `out_of_workdir` replaced the tool's rule, then `write: deny` + `out_of_workdir: allow` would **permit** writing `/etc/foo` while **denying** `./foo.cpp` — exactly inverted.

**Bash is excluded from out-of-workdir gating.** There is no reliable way to determine which paths an arbitrary command touches without parsing shell semantics. Bash reaches outside `project_root` freely — absolute paths, `..`, and `cd` alike — and the operator-approval model is what governs it instead. An accepted asymmetry, not an oversight: its spec declares the `bash` tool pathless, so an `out_of_workdir` key on `bash` is a load error rather than a rule that never fires. The plugin-level `out_of_workdir` governs only bash's two path rules: `bash_redirect`, for the files a command writes (its redirects, `sort -o`), and `bash_read`, for the files it names as reads (a known reader's operands, `< f`; an operand `~/x` is placed under the session's `$HOME`; outside the project they ask, as `read` there does, and the read-only presets deny them). A path the scan cannot place (`cat "$F"`) is a `FileReads::unresolved` read: core refuses it only where the outside rule denies, and otherwise judges it by the rule's own mode — an outside ask is about the places a call names, and asking about every computed path would stall everyday commands. An unresolved write still counts as one outside the project.

**Command patterns are not a sandbox.** Bash's allow/ask/deny patterns and its grants decide what runs without a prompt and show the operator what they approve; they do not contain what a program does once it runs (`tee`, an interpreter, or a git hook writes where it likes). Pattern completeness is therefore not chased, and there is no OS-level sandbox: it is ruled out, not pending. The bash rules judge what a command names, not what it may reach, and stay small on purpose: an ask on everyday work only pushes users into bypass, and every rare case covered is one more to maintain (tools-bash README, "Known limits"). A preset that must not reach a path gets no bash program that takes an arbitrary one: the read-only presets read files with the `read`, `grep`, `grep_files` and `glob` tools, and their bash allows `pwd`, git's read subcommands kept to the repository by a deny list of git's escapes, filters on a pipe, and (review-lead) `sleep` and review-node launches on its own brief path; `review` asks for anything else and denies a recursive read. docs/CONFIGURATION.md lists the denied escapes and what the patterns still miss (a committed dotenv file through `git show`). Git still runs the repository's own helpers (`core.fsmonitor`, `diff.external`, textconv and filter drivers, hooks), so an untrusted repository is reviewed in an isolated environment (SECURITY.md, "Reviewing an untrusted repository"). The command scanner still owes its own contract: when it reports a scan complete, the programs it names and the write targets it gives are right (§ *Consent scoping*).

**Bundled presets work out of the box.** A preset's normal work runs without a prompt: each bundled preset sets its plugins' slices for what its job needs (docs/CONFIGURATION.md, "Permissions", has the table), and what goes beyond the job asks (a write outside the project) or, in a read-only preset, is denied. The agent's own internals are never gated: its memory, its checklist and messages between sessions default to allow in their plugins' specs. `helper` is the default preset (the seeded `settings.json` `default_agent_preset`).

**Every verdict carries its reason, twice.** `ToolExecutor::Explain` returns the mode *and* the rule that decided it, in two registers that every fold tightening the mode replaces together, so both always explain the final answer. `PermissionVerdict::reason` is the operator's: `ModeRule::source` names the layer ("tools-fs default", "plugins.d/tools-bash.json", "preset"), as in `preset: write=deny`. It rides `PermissionRequest.reason` on the wire (the prompt answers "why am I asked?"), the server log line for each denial, and `/permissions check`, which is `Explain` as a dry run: no prompt, no hook, nothing executed. `PermissionVerdict::model_reason` is what a denial's tool result carries: the same rule without where it is written (``a rule denies `write` ``, a pattern, `outside the project: …`), so the model learns the call is not worth retrying without reading a config file, preset or key name (docs/PLUGINS.md, "What a tool tells the model"). A plugin model supplies both (`PermissionAnswer::why` and `model_why`); `PermissionPolicy::mode_for` fills both into one `PermissionReason`. `PermissionRequest.plugin` names the tool's owner ("" for a tool no plugin registered), which the prompt shows next to the tool name, since a tool name alone does not say whose rules are in play. **An ask also carries its causes as structure** (`PermissionVerdict::ask_causes`, copied to `PermissionRequest::ask_causes` with the session's `project_root`): `Explain` adds an `AskCause` at every step that resolves to ask -- the tool's rule (`Rule`, with the stages no allow pattern won, which `mode_for` reports in `PermissionReason::unallowed_stages`), the call's path outside the project (`OutsideRead` / `OutsideWrite`, by whether the tool only reads it), a file the call reads or writes beyond its path (`FileRead` / `FileWrite`), a plugin model (`Model`) or the tool's own narrowing (`Tool`) -- not only the one `reason` ends up naming, and each with the absolute path when the host placed it (none for a path the shell computes). They are facts, never where a rule is written, so an advisor may build what a model reads from them; `reason` stays the operator's and is no contract. `/permissions` lists every spec-governed tool's resolved rule with its source (`DescribeRules`), each model's `Describe` of its layer, and the held grants.

**Permission run mode** — session-level, orthogonal to `PermissionPolicy`, wrapping its output:

```cpp
enum class PermissionRunMode { AllowOnly, Normal, Bypass };  // least to most permissive
PermissionMode apply_run_mode(PermissionMode base, PermissionRunMode run_mode);
// Bypass    -> base's AlwaysAllow/AlwaysDeny unchanged; base's Ask becomes AlwaysAllow
//              (auto-approves prompts, never overrides a configured/preset deny).
// AllowOnly -> base's AlwaysAllow/AlwaysDeny unchanged; base's Ask becomes AlwaysDeny.
// Normal    -> base unchanged (Ask still blocks on PermissionChecker).
```

**`AllowOnly` exists specifically to make `Ask` safe non-interactively** — without it a headless run hitting an `Ask`-gated tool blocks forever waiting for a human who was never attached; `AllowOnly` auto-denies instead of hanging. `Bypass` ("approve every prompt; denies still hold") and `AllowOnly` ("never block, never silently risk it either") are different risk postures, not gradations. Set via `settings.json`'s `permissions.default_run_mode` and mutable per-session via the TUI's shift+tab (`permission.cycle`), which sends a `SetRunModeEvent` directly — no command, no confirmation; the keybinding is the confirmation. The change applies **immediately on the RPC reader thread** (`Session::SetRunMode`), the same contract as `SetPausedEvent`: the executor's run mode is a single atomic enum whose every read is lock-free, so the cross-thread store adds no race, and a mid-turn press gates the running turn's very next tool call. The switch is announced back as a `SessionMetadataEvent`.

**The TUI shows the round-trip, not a queue.** The client records the requested mode as the tab's *desired* state the moment the wire event is accepted: the status bar's `{permission_mode}` renders it with the `→ ` pending marker (the same desired-state convention `{model}`/`{agent}` follow) and colors by the displayed value, so a pending bypass is already red. The next shift+tab advances from the desired value, not the last-applied one — two rapid presses walk `normal → bypass → allow-only` instead of repeating the first transition. The pending state retires when the confirming `SessionMetadataEvent` carries the mode (racing presses send two changes, so metadata retires the desired value only when it matches — the first confirmation's intermediate mode must not clear the second press's pending marker), or when the session errors and the change may never apply.

**A run-mode switch is not retroactive against an open Ask.** The prompt already on the wire keeps its identity and the operator still answers it; from the next gate on — including later calls of the same in-flight turn — the new posture governs. A per-turn borrowed preset (`/agent` one-turn overrides) clamps against the session's *sticky* record (`desired_run_mode_`), not a pop-time snapshot, so a switch landing during a borrowed turn survives its restore.

**A subagent starts in its parent's run mode, and its own shift+tab is its own.** The run mode is the user's stance, so a child inherits the one its parent has when it starts — allow-only and bypass included (§ Subagents). An operator shifting a child's tab afterward is the same human intent that could have shifted the parent's tab. Run mode wraps the child's own policy decision; it does not replace it.

### Non-tool subjects

A plugin can put something that is not a tool call through the same gate: `ToolExecutor::CheckSubject({owner, {kind, key, attributes}, summary, default_mode})`. Only the **owner's** permission model is consulted (`PermissionModel::ResolveSubject`; no answer = `default_mode`); around it core applies the run mode, the unit's grants (`<owner>:<kind>:<key>`), the `core.permission_prompted` hook and the human prompt — fail-closed on a throwing model. It runs on the **session worker**, where its prompt can block: `Session::CheckPermission` runs it inline there, queues it as non-turn work from any other thread (answered between turns; a paused session still answers), and refuses it from inside a tool's `execute()` (the worker is waiting for that tool). Plugins reach it through the `core.permission_gate` service (`agent/permission_gate_service.hpp`).

External signals use it without blocking their producer: a channel registered with an `owner` stages each delivery with a gate (`kind "signal"`, key `<channel>/<signal>`, default allow — the subscription is the consent), checked when the receiving session's worker drains it. The mcp plugin's model answers from its `signals` slice, and its `transport` slice gives local (stdio) and remote (http) servers different defaults.

### Consent scoping

A bare `Ask` prompts for every invocation, which trains the operator to click through. So a tool may **disclose** what an invocation reaches, and the prompt offers grants for it: `make 2>&1 | tail -50` yields *allow once* · *deny* · *allow `/usr/bin/make * (any arguments)` · this run* · *allow `/usr/bin/tail * (any arguments)` · this run*. The label carries the blanket wording; the modal prints it verbatim.

```cpp
struct GrantOffer { std::string key, label; };  // "bash:/usr/bin/make", "/usr/bin/make *"
struct PermissionDisclosure { std::string summary; std::vector<GrantOffer> grants; bool complete = true;
                              std::string preview; };
virtual PermissionDisclosure Tool::Disclose(const nlohmann::json&, const ToolContext&) const;
```

`preview` shows what the call will change before anyone answers: `write` and `edit` put their content or old/new text there as `+ `/`- ` lines, cut at `kPermissionPreviewMaxLines`. It travels as `PermissionRequest.preview` and is display only; the modal tints it like a diff.

**A grant is the unit's.** The set (`tools::GrantSet`, in memory, locked) belongs to the **unit of work** -- a session that tops its unit and every session under it (§ *Subagents*): `SessionRegistry::GrantsForUnit(root)` hands each session its unit's set as the funnel builds it (`SessionParams::grants`; a top-level session, a resume and a child alike, by the unit their row places them in), and each `ToolExecutor` reads and adds to it. What a person allowed "for this run" in any session of the unit therefore answers the same ask in all of them -- the orchestrator's approval of `make` covers its four executors -- because prompting often pushes people to bypass, not to review: one meaningful approval per run, not one per session. A grant only ever answers an `Ask`: each session's own rules (a deny, an `ask` pattern, a project-local floor) still hold, so sharing it widens no rule. It never reaches another unit (a run group's members and a `minimal run` from bash each top their own), and it ends with the unit: the registry keeps each set weakly, so it lasts while any session of the unit holds it and a session that tops the same unit later starts with none. A grant also answers what already waits: a prompt another session of the unit is parked on, which the new grant covers, is answered as an allow that mints nothing, and its `PromptResolved` drops it from every client's modal and approvals list. "Covers" is exactly the test asking anew would run -- `ToolExecutor::AskHuman` watches the set (`GrantSet::Watch`) with the waiting call's own conjunction, never under allow-only -- and the wire checker answers through a per-check `PermissionRelease`, so a question that is not fully covered, or another unit's, keeps waiting. `/permissions revoke` drops a grant for the whole unit, as it was given. The mechanism is not bash-specific. `write` and `edit` offer ONE key, `file_write:<canonical project root>` — "edits to any file in <root>" — so a session can stop asking about edits without reaching for bypass. Blanket, like a binary grant, and bounded the same way the conjunction bounds everything: a path outside the project or under `.git/` (a hook there runs code on the next git call) offers nothing, and an empty offer never satisfies, so those calls always prompt. Per-file keys were rejected: under the conjunction, offering both a file key and the project key would demand both.

**This is a prompt-fatigue mechanism, not a security boundary**, and these rules keep it from decaying into the allowlist deliberately rejected above:

1. **Conjunction.** An invocation runs unprompted only if **every** disclosed key is already granted. `git status; rm -rf /` discloses `{git, rm}`, so a grant on git cannot carry it.
2. **No vacuous satisfaction.** An empty or incomplete disclosure never satisfies the conjunction. This is logic, not policy: "nothing to check" must not evaluate to "check passed".
3. **Resolved paths, not names.** Keys use the path resolved against the *session* `PATH`, so `cp /bin/bash /tmp/git` discloses `/tmp/git`. That prevents nothing — nothing at this layer does — but it makes the substitution visible at the moment consent is given, which is the only place it can be.
4. **Never persisted.** Unit-scoped and in-memory; not in any config file, not in the session store, and never seeded from config. A grant's whole value is a human judging a specific disclosed invocation *at that moment*; serialising it keeps the shape and discards the substance. Remembering grants across runs is exactly how this would become an allowlist again.
5. **Blanket by binary, and worded that way.** Argument patterns (`git *` vs `git push --force *`) are a pattern language that fails as an allowlist does. A grant means "this binary, any arguments".
6. **A prompt offers only what is not already held.** The conjunction runs on the full disclosure — prompt iff any disclosed key is missing — but the offer list shown is filtered to keys not already granted (and deduped when two words resolve to one binary): re-ticking `cd *` on every compound command is the prompt-fatigue this section exists to prevent, and a held key is an idempotent insert.
7. **A prompt offers only what could answer it.** An ask no grant satisfies — an `ask` pattern's, a file the call reads or writes beyond its subject that is not allowed outright (bash's `ls /`, a redirect), an incomplete disclosure — offers no grant, only allow once and deny: a grant minted there would stand for the run and still leave this ask, and its next asking, in place. What the operator may tick is what `Prepare` would hold against this very ask.

**No interpreter special-casing.** A grant on `/bin/bash` covers `bash -c '…'`; a grant on `/usr/bin/make` covers whatever the Makefile runs. Honouring a grant on git while refusing one on bash would be an interpreter denylist — the same theatre, defeated the same way. The dial for "stop asking entirely" already exists and is honest about what it means: `"permissions": "allow"` in `plugins.d/tools-bash.json` (or a preset's `tools-bash: {permissions: {bash: allow}}`).

**Config-level pattern rules are a different layer, and rule 5 still stands for grants.** A spec'd tool's slice (`plugins.d/<plugin>.json` `"permissions"`, a preset entry) takes `allow`/`ask`/`deny` glob lists, matched against the tool's subject (bash's command line, the fs and search tools' canonical paths). This is *operator policy at tool granularity*, the same standing the tool's `default` has, evaluated before grants are ever consulted: a matching deny wins, else the most specific match replaces the default, and every downstream fold (out-of-workdir, run modes) applies unchanged. The consent-scoping rejection of argument patterns governs the GRANT machinery — what a human mints from a prompt, deliberately blanket and never persisted — not what the operator writes into their own config file. The two layers meet in one place only, and the pattern wins there: a pattern-allow short-circuits the prompt (no grant exists to remember), and a matching pattern-**ask** is never satisfied by a held grant — `"git push *": ask` is the operator demanding to see that invocation, and a blanket grant on `/usr/bin/git` minted from an earlier `git status` prompt must not answer for it. Grants are also human-minted only: a `PermissionAdvisor`'s answer decides the one invocation and its `granted_keys` are discarded. For bash the subject is not one string but the command line's **stages** (§12.1's `command_name` set): an allow rule is a conjunction — every stage must match one, a filter on a pipe reading only its standard input (`| grep x`, `| head -n 5`) excepted — so `git diff; make install` cannot ride an allow written for `git diff *`; ask/deny rules match the whole line or any stage, so `"rm *": deny` catches a stage hidden mid-pipeline. An allow that loses the conjunction falls to the rule's `default` rather than to a wider rule — a stage matching an allow never vouches for the stages that do not. **Walking tools** (`grep`, `grep_files`, `glob`) read files their call never names, so a path rule matched only against the walk root would let `grep(path=".")` read what `"**/secrets/**": deny` keeps from `grep(path="secrets")`. `ToolExecutor::Prepare` therefore builds `ToolContext::path_permitted` for a path tool whose policy carries pattern rules. It runs from a policy snapshot, because `Execute` may run on a pool thread. A walked file is permitted when its resolved mode (same key, ceiling fold and run mode, the file as subject) is no stricter than the call's own. A deny, or an ask the call itself did not incur, withholds the file and the tool discloses the count. No rules means a null predicate and no cost. A tool a plugin model claims is not second-guessed per file.

**Disclosure is a lower bound**, and the prompt must say so. `complete = false` covers only *syntactic* blindness, where the program is not a literal in the string (`$X args`, `eval "$CMD"`). It cannot cover semantic indirection: `find . | xargs rm` names `find` and `xargs`, never `rm`. No parser fixes that.

That lower bound has a floor the scanner owes rule 1, and it is the line between the two cases: **a program that appears as a literal in a command position is either named or `complete` is false — never both missing.** The difference from `xargs rm` is what the operator was shown. Granting xargs is a decision about xargs, taken knowingly with the lower bound stated; nobody decides anything about a program that was never disclosed. Shell reserved words broke this floor — `then` and `if` were recorded *as* the program of their list, which demoted the real one to an argument, so `ls; if true; then rm -rf /; fi` disclosed `{ls}`, called itself complete, and a held grant on `ls` satisfied the conjunction (§12.1).

**The scanner is `tree-sitter-bash`** (vendored via `FetchContent`; see *Dependency management*). The grammar yields a `command_name` node at every command position — inside `if`/`while`/`for`, function bodies, subshells, command substitutions — which is the whole class of compound forms, and heredoc bodies come back as data rather than commands. But the structural win is the error signal, not the coverage: a hand-rolled walker cannot tell "I parsed this" from "I mis-parsed this", which is exactly how the reserved-word hole produced `complete = true` on a string it had misread. tree-sitter is error-recovering — it produces a tree for input it does not understand rather than refusing — so the walker checks the root for ERROR/MISSING nodes and maps their presence onto `complete = false`. A parse the grammar did not confidently understand never claims to be complete. The two keywords the grammar leaves unstructured (`time`, `coproc`) are handled by name so their real program is still disclosed.

**Non-interactive mode is unaffected.** `AllowOnly` still means Ask → auto-deny; grants start empty in a headless session and stay empty, because nothing can prompt to create one. Running bash headless is a `bash: allow` rule — containerisation is then the operator's responsibility, which is the contract either way.


**On the wire.** `PermissionRequest` carries `repeated GrantOffer grants` and a `bool complete`; `PermissionResponse` carries `repeated string granted_keys`. Two rules hold at the boundary, and both are tested across a real socket rather than only in-process:

- **`granted_keys` is filtered against what the request offered.** A grant is only meaningful as the answer to something a human was shown, so accepting arbitrary keys off the wire would let a client mint permission for a binary no prompt ever displayed — precisely what disclosure exists to prevent.
- **`complete = false` survives serialization.** If it did not, the wire path would be silently more permissive than the in-process one: an unnameable command would satisfy the conjunction vacuously.

`ToolExecutor` remains the only writer of the grant set; the checker only reports what the operator chose.

**A denial has three shapes.** `PermissionResponse` also carries `deny_message` and `stop_turn`, both DENY-only — `ToolExecutor` ignores them on an allow, so a client cannot turn an approval into a stop or leak text into a successful result. A message is appended to the denial's tool result, so the model reads *why* it was refused instead of guessing. `stop_turn` sets `PreparedInvocation::stop_turn`; after the round's gating the agent loop answers every call of the round unrun — later calls without a prompt, earlier allowed ones without executing (gate-then-run means none has started) — persists the paired results, and ends the turn `Cancelled` with no further provider call. `Cancelled` because that is what happened: the operator halted the turn, and the headless exit code, the stop hook, and a subagent's parent all already read it that way. The TUI lists the four answers numbered — allow / deny / deny with message / deny and stop — with ↑/↓ or 1–4 to pick, and "deny with message" opens an inline input (Enter sends, Escape backs out, an empty message degrades to a plain deny). The arming rule widens with it: the modal's first event answers nothing but Escape, so a stray digit cannot stop a turn behind an unread prompt. Type-ahead is the same hazard at a larger scale: the permission, confirmation and plugin-prompt modals take every key once shown, so the host holds a new one back while the user is typing and shows it only after `kModalRevealSettle` without a key (`ModalRevealGate`, the pump wakes a frame for the deadline). Once shown, a printable key that is not one of the modal's own shortcuts marks it "typing went here" (the ask modal: outside its free-text line): from then on digits and Enter are the sentence's too, and only a navigation key (↑/↓, ←/→, Tab) or a click resumes answering. Space only ever toggles a grant. The host's frame wake-ups (`Event::Custom`) reach the modal between keys and are ignored — counted as keys, they armed it.

## `/`-command system — `src/server/commands/`

Harness-level control operations dispatched from the client over the bidi stream and executed as code — they bypass the agent turn loop and the LLM entirely, except `LLMCommand`s which deliberately touch the provider.

```cpp
struct CommandArgs { std::vector<std::string> positional; std::unordered_map<std::string,std::string> flags; std::string raw; };
enum class CommandDisplay { Status, View, Silent };  // where a result surfaces -- never the chat
struct CommandResult {
    enum class Status { kOk, kError } status = Status::kOk;
    std::string message;
    CommandDisplay display = CommandDisplay::Status;  // Status: ephemeral line (errors too, styled
                                                      //   as errors -- never persisted).
                                                      // View: open/refresh the view named by
                                                      //   view_hint. Silent: status bar only.
    std::string view_hint;  // a client view id; a pair plugin registers both sides
};

class Command {
public:
    virtual std::string_view Name() const = 0;
    virtual std::string_view Summary() const = 0;
    virtual std::string_view Usage() const = 0;
    virtual bool RequiresConfirmation() const { return false; }
    // Scheduling, not safety: nothing it touches belongs to the turn, so it
    // may run beside a live one -- on a short-lived task, never inline on the
    // reader. Defaults to the safe answer: wait for the turn boundary.
    virtual bool RunsBesideTurn() const { return false; }
    // The per-invocation answer the reader uses (a picker's bare form runs
    // beside the turn; its argument form waits).
    virtual bool RunsBesideTurnFor(const CommandArgs&) const;
    // Whether Execute needs a live session ref. Defaults to true (the safe
    // answer); the Sessionless<Base> mixin is the sanctioned way to answer
    // false. The catalog exports this (`ListCommands.requires_session`) so
    // the client can hide session-bound commands on sessionless tabs.
    virtual bool RequiresSession() const { return true; }
    virtual CommandResult Execute(CommandContext&, const CommandArgs&) = 0;
};

template <typename Base> class Sessionless : public Base { ... };  // RequiresSession() == false,
                                                                    // composes with any kind
class HarnessCommand : public Command {};  // never touches the conversation path; RunsBesideTurn
                                            // ones may run concurrently with an in-flight turn
class LLMCommand : public Command {};       // may issue provider requests or submit turns
class PromptShorthandCommand : public LLMCommand {};  // submits an interpolated prompt as a
                                                      // user turn; the only kind that enters the chat
```

**Sessionless dispatch**: a `Sessionless<>` command may run with a NULL session ref — the `RunSessionlessCommand` unary RPC dispatches it with no session at all, which is what lets a sessionless TUI tab (one whose session was never created) run `/help` and `/sessions` without minting a row. The dispatcher refuses everything else there (session-bound, LLM/prompt-shorthand, confirming commands) with an error result rather than a drop. `CommandContext` carries `SessionControl*` (nullable) plus `has_session()`; a sessionless-capable command branches on it, and `session()` asserts non-null for everyone else. `/agent` and `/model` are per-invocation wrinkle cases the client owns: on a sessionless tab the named form stages into the tab's pending create-options and the bare form opens the client's own picker, so only genuinely sessionless commands ever ride the sessionless path.

**Command results never enter the chat, and never reach the model.** A result is a wire event only — by construction it appends to no history and is sent to no provider; the ruling is about display. `CommandDisplay` decides where it surfaces: an ephemeral **status line** (errors included, styled as errors — never persisted), a **view** (`view_hint` names the client view a pair plugin registered), or **silent**. The one exception is `PromptShorthandCommand`: it submits an interpolated prompt as a user turn, so its content reaches the model *as the turn itself* and enters the chat exactly as a normal user turn would — never as a result message. The Harness/LLM boundary is the **conversation path** — the turn queue and chat-completions requests — not "network vs. no network": `/model-info` is a `HarnessCommand` that runs beside the turn while it fetches model metadata over HTTP and renders a view, safely beside a live turn. Subagent completion injections are *not* command results; they stay real messages the model must see. Finer inheritance under `Command` stays open; `docs/EXTENSIBILITY.md` §4.4 is the spec.

`CommandRegistry` holds both uniformly. `/help` lists live from `Name()`/`Summary()`/`Usage()` — no config-directory manifest, since a command's value is the code it runs and a data-only manifest would be a drift-prone shadow copy. `CommandDispatcher`: parse → busy-check → confirm if required → execute → emit result. In the TUI a bare `/help` is intercepted client-side (the bundled `help-view` plugin's `/help` command, which declines `/help <command>`) and answered from the ListCommands catalog (`HostUi::CommandCatalog`, filtered for the focused tab) — the same data the /-autocomplete offers — as a scrollable, filterable overlay: the server's listing reached the transient notice line, whose viewport caps at a handful of rows a larger catalog could not fit. The server command remains for the headless/CLI path, and `/help <command>` (per-command detail, one short notice) still routes to it. `/keymap` (the same plugin) opens the `help.overlay` keybindings listing — a pure client-side surface, since the binding table (defaults + the user's `keybindings.json` + plugin folds) never reaches the server; core supplies each binding's description and group (`HostUi::KeyBindings`).

**Confirmation** reuses a transport-level primitive rather than `PermissionChecker` itself (tool permission requests carry LLM-originated tool input; command confirmations don't fit that shape):

```cpp
struct ConfirmationRequest { std::string kind, title, detail; std::vector<std::string> options; };
struct ConfirmationResponse { std::string chosen_option; };
class ConfirmationBroker { public: virtual ConfirmationResponse RequestConfirmation(const ConfirmationRequest&) = 0; };  // blocks
```

Both `PermissionChecker`'s implementation and `CommandDispatcher` compose the same `ConfirmationBroker` — the one place tool and command plumbing intentionally share code (the transport primitive, not the domain interface).

**`CommandContext`** borrows references the session already owns: active `LlmProvider` and its resolved `ProviderConfig`, `SessionStore`, `AgentPresetRegistry` (+ active preset, mutable for `/agent`), `Settings`, plus `EmitStatus`/`EmitError`. It deliberately does **not** expose bash session state: bash is a plugin and owns that itself (see below).

**Bundled commands** (`commands-core` plugin): `/help [command]`, `/providers`, `/compact` (`LLMCommand`), `/clear` (confirm), `/agent <preset>`, `/model <provider>/<model>`, `/sessions`. `/help`, `/providers` and `/sessions` are `RunsBesideTurn()` and render as views; the config-changing commands surface as status lines. None enters the chat. `RunsBesideTurn()` is a scheduling answer -- "may run while a turn is in flight" -- never a permission one: `/secret` and `/mcp` write state that is not the turn's and run beside it, and every session, a subagent's included, offers every command to the person in its tab. The permission run mode is NOT a command: shift+tab cycles it directly (see "Consent scoping" above).

`/new` and `/attach` are **deferred to the TUI**: they drive the tab model directly rather than through a command.

### Sessionless commands

**A tab exists before its session does** (§ *TUI layout*, "Client state model"): `OpenTab` creates a client-side container with no server-side session, and the session is minted lazily on the tab's first submission. `/sessions` (open the picker) and `/help` are exactly the commands a user reaches for on that empty tab — the "0-message junk session" bug this design displaced was the TUI creating a real session just to run one of these. `Command::RequiresSession()` is the taxonomy answer (default `true`, the safe answer a command author gets for free); the `Sessionless<Base>` mixin (`command.hpp`) overrides it to `false` and composes with any command kind (`Sessionless<HarnessCommand>`, not a new `SessionlessHarnessCommand` type), so `dynamic_cast<HarnessCommand*>` still sees through it.

`CommandContext::session_` is correspondingly **nullable**: `session()` asserts non-null, `session_if()`/`has_session()` are the branch a `Sessionless<>` command's `Execute` must take first. Only a command that is both `Sessionless<>` **and** `RunsBesideTurn()` may run this way — `DispatchSessionless` (`command_dispatcher.cpp`) enforces both, plus refusing any `LLMCommand`/`PromptShorthandCommand` and anything `RequiresConfirmation()`: there is no session worker and no confirmation broker behind a sessionless context, so nothing that queues, blocks on a human, or touches the conversation path has anywhere to stand. `RunsBesideTurn()` matters structurally, not just semantically: a sessionless invocation runs on `RunSessionlessCommandRequest` (a unary RPC) **inline on the gRPC handler thread**, the same reasoning that keeps a mutating on-stream command off the reader.

**`/agent` and `/model` stay session-bound**, deliberately: their bare form (list) could in principle answer sessionless, but their named form (mutate) cannot, and splitting one command's behavior by argument shape across the sessionless/session-bound line would be a worse seam than the client owning it. The client resolves this itself — a sessionless tab stages a named `/model`/`/agent` choice into the tab's pending create-options (it rides the eventual `CreateSessionRequest`) and opens its own model/agent picker for the bare form via the session-free `ListModels`/`ListAgentPresets` RPCs — so only genuinely sessionless commands (`/help`, `/sessions`) are ever dispatched sessionless.

`ListCommands`' wire `CommandInfo.requires_session` is what lets a client filter `/`-autocomplete and the `/help` overlay to commands that can actually run on the focused tab, rather than offering one that would only refuse.

**`/agent` and `/model` are two knobs.** A preset supplies a *default* model; a model the user named outranks it and **survives a later `/agent`**, which re-resolves the preset from disk and must not silently undo the choice. The override lives on the session, not in the preset, which is what makes that possible. Neither takes the searchable picker ARCHITECTURE's UX implies — that arrives with the TUI; until then `/agent <name>` and `/model <provider>/<model>` take exact names, and `--agent`/`--model` cover the headless path.

**The dispatch split, and why it is structural.** Turns and mutating commands share ONE queue on the session, and the worker pops from it only between `RunTurn` calls — so "a command never lands between a `tool_use` and its `tool_result`" is true by construction rather than by a check someone could forget. It also makes a preset or model switch safe to swap the session's `LlmProvider` under `AgentLoop`'s reference: the worker is provably not inside a provider call at that moment.

**Per-turn overrides borrow that same invariant.** `UserChatTurn` may carry optional `model`/`agent_preset`; a turn queued with them runs on a transient preset resolved at pop (turn model > the session's pinned `model_override_` > the borrowed preset's own), with a scope guard restoring the loop's preset/provider/run mode on every exit path — a leaked borrow would silently run every later turn on the wrong model. The sticky session state is untouched, and the borrowed preset's run mode can only narrow (`clamp_run_mode`): a per-turn switch is a borrow, never an escalation. The cache-economics caveat is documented where the feature is: a borrowed turn pays a full cold-cache read on the borrowed backend, so "fork to another model" (§ Session fork) — where the original session never advances and no return leg exists — is usually the cheaper shape. `spawn_subagent` also accepts a `model`, which is the *cheap* routing: the child starts from a fresh context, not the parent's history.

**A plugin owns the commands that touch its own state.** `/restart-shell` lives in `tools-bash`, not `commands-core`, because bash's per-session cwd/env lives inside that plugin and a command belongs to the plugin that owns the state it touches. Registering a tool *and* its associated command from the same plugin is the general pattern, and the reason `minimal_plugin_register_tools` and `..._register_commands` are independent optional symbols rather than a single "kind" of plugin. What other plugins may now do is *ask*: the service registry (§ Cross-plugin services) is the sanctioned pull channel, and `/restart-shell` itself resolves the store through it.

### Name collisions and aliases

**Collisions are fatal.** The mechanism is `NameTable` (`src/common`, shared by both plugin hosts): one registration namespace, reporting surface names, collisions with every claimant, dangling aliases and ambiguous identities. It is kind-agnostic; each host owns its namespaces and gives each a **policy**:

- **Name** — a key the plugin chooses and a user or the model addresses (server: tools, commands; client: view ids, status segments). Aliasable: an alias renames the surface, and is the designed way to keep both sides of a collision.
- **Slot** — a key that is a contract with something outside the plugin (server: service names, hook points; client: renderer payload kinds, the tool a result renderer draws, grammar languages, client commands). Never aliased — renaming the key would only detach the entry from what it serves — so a collision is two implementations of one slot, resolved by disabling a plugin. An alias naming a slot is a startup warning.

`plugins/name_resolution.{hpp,cpp}` (`ResolveRegistrationNames`) holds the server's four namespaces, routes each `aliases` key to every name namespace claiming it, and computes permission keys; the startup sanity check reports the result. `ToolRegistry::Register` now *shadows* a duplicate rather than destroying it — destroying the first registrant made a collision unfixable by aliasing, since the object an alias would have renamed was already gone. Two plugins registering the same tool name, command name, service name, `ViewSpec::id`, or `ToolResultRenderer::tool_name` halt startup with a diagnostic naming both. Silent shadowing is the wrong failure mode — it makes behavior depend on plugin load order.

Resolution is disabling one plugin, rebuilding, or **aliasing** via an optional `plugins.json` field. The key is `aliases` — it applies to TOOLS as well as commands (one flat `plugin.name`-keyed namespace; a plugin shipping both a tool and a command under one original name aliases them together or not at all). It was renamed from `command_aliases`, which claimed a scope it did not have; the old key is ignored with a startup warning rather than silently applying:

```json
"aliases": { "bash_over_ssh.bash": "ssh_bash", "commands-core.compact": "c" }
```

Alias keys are always fully qualified, so they are unambiguous even *before* collision resolution; aliases are applied at registration, **before** the collision check, so aliasing is itself a valid way to resolve one. In practice that means `ToolRegistry::ApplyAliases()` — run once after every plugin and core built-in has registered — re-keys each aliased tool under its surface name, wrapping it in `AliasedTool` so `spec()` advertises the surface name the model must call it by. The registry remembers each surface name's original (`OriginalNameFor`): preset-scoped definitions are keyed by the declared name, so `OfferedToolDefinitions` looks them up through it and keeps the surface name. Descriptions name tools by **reference**, `{tool:<name>}` or `{tool:<plugin>.<name>}` to the name a tool declared (`tool_references.hpp`), never bare: free text cannot be rewritten by name, since `read` and `message` are also English words, and after an alias that resolved a collision the bare original names another plugin's tool. `OfferedToolDefinitions` — the one point every offered definition passes, preset-scoped ones included — renders each reference as the surface name of the tool it names (`ToolRegistry::ResolveToolReferences`): an unqualified name means the declaring tool's own plugin's first, else the one live tool declaring it; none or several read as the plain name, logged once at startup. Result text opts in per string through `ToolContext::ResolveToolReferences`, which the executor binds to the called tool — never a whole result, which may carry the syntax as data. MCP descriptions are a remote server's text and pass verbatim. This is not the command manifest rejected above: that would have *declared* commands as data (a shadow of code, free to drift). This *overrides metadata of code-registered entries*, and a key resolving to nothing is detectable at load.

**Three naming levels — this is what keeps a rename from silently breaking a permission rule:**

| Level | Value | Changes? |
|---|---|---|
| **Stable identity** | `plugin.original_name`, e.g. `bash_over_ssh.bash` | Never |
| **Surface name** | the alias if one exists, else the original name — what the model sees for a tool, what the user types for a command; must be unique | On alias |
| **Permission key** | the *non-alias*: bare `bash` when unambiguous, `plugin.original_name` when two plugins provide that name | Never |

```yaml
plugins:
  tools-bash: {enabled_tools: [bash]}     # an entry names its plugin, so `bash`
  bash_over_ssh: {enabled_tools: [bash]}  # is that plugin's, whoever else has one
```

A preset's `enabled_tools` and every permission rule **never reference an alias** (a plugin's entry names its own tools by the names they registered under), so renaming for typing convenience cannot detach a rule from what it was meant to govern. This is enforced at every policy lookup, and a test fails if one regresses to the surface name.

One more startup guarantee closes a hole that registration ORDER had reopened: both registries keep the FIRST registration of a duplicate name, identically, before and after alias application: the loser is parked where diagnostics can see it, never swapped in silently.

**Replacing a bundled tool needs no new mechanism**: set `tools-bash` to `enabled: false` and ship a plugin registering `bash`. A preset's entry is keyed by plugin, so it names the replacement (`bash_over_ssh: {permissions: {bash: ...}}`); a `tools-bash` entry left behind names no loaded plugin: an empty one gives nothing and warns at startup, and one still listing `bash` fails to resolve, naming the plugin that registers it now. The defaults and the operator's rules are the replacement's own — its `permission.hpp` and `plugins.d/<replacement>.json` — because they describe what that implementation reaches. The fatal-collision rule is precisely what makes this an explicit act rather than an accident.

## Server plugins — `src/server/plugins/`

Native `.dylib`/`.so`, loaded into the server process. No sandboxing is possible via `dlopen` — plugins run as trusted native code with full process privileges; this is disclosed, not hidden.

**Source compatibility, not binary compatibility.** Plugins are compiled from the same tree with the same pinned toolchain as the binary, so the contract is source-level: an interface change is a compile error you fix on rebuild, not a silent break. The ABI tag is therefore a *"you forgot to rebuild"* guard, not a compatibility promise — which is what makes shipping core functionality as plugins safe even while `Tool` and `LlmProvider` are still evolving.

- Host and plugin bake an ABI tag (compiler id+version + stdlib, computed at build time). Plugin exports `extern "C" const char* minimal_plugin_abi_tag()`; mismatch → refuse to load, log, don't crash. With a matching tag, real C++ types cross the boundary directly — no C-only shim needed.
- *(distribution)* Ship a pinned reference toolchain (the CI build config doubles as the "build plugins against this" spec) so contributors aren't guessing which compiler/stdlib produces a loadable plugin.
- *(distribution)* No remote plugin installation or registry in v1; discovery is local-directory-only.
- `dlopen(path, RTLD_NOW | RTLD_LOCAL)`. `RTLD_NOW` so an unresolved symbol surfaces at load with a name attached rather than as a crash the first time that path runs. `RTLD_LOCAL` governs whether the *plugin's* symbols join the global namespace; it does not stop the plugin resolving *host* symbols.
- **Handles are held for process lifetime and never `dlclose`d.** A registered `Tool`'s vtable lives inside its `.so`, so unloading a plugin while the registry still holds its objects is a use-after-free that surfaces as an unrelated crash much later. This is the kind of thing someone tidies up in good faith, so it is called out in `plugin_loader.hpp` as well.
- **`minimal_server_core` is a SHARED library, and plugins link it normally.**

  This reverses an earlier rule ("a plugin must not link core") whose reasoning is worth preserving: while core was *static*, linking it into both the host and each plugin would have given every plugin its own copy of every global — separate registries, separate logger — failing at runtime in ways that look nothing like a linkage bug. That was correct about static libraries.

  But it left a latent failure that only appears once something actually calls `dlopen`: an archive member is pulled into an executable **only if referenced**, so a plugin calling a core function the server itself never calls would find that symbol absent from the host image and fail at `dlopen(RTLD_NOW)`. The arrangement worked only because the stub server happened to reference the little it needed. Making core shared dissolves both problems at once — one copy in memory, one set of globals, ordinary symbol resolution — instead of working around either with `-rdynamic`/`-undefined dynamic_lookup` and forced whole-archive linking.

  Verified rather than assumed: a bundled plugin reports `@rpath/libminimal_server_core.<soversion>.dylib` under `otool -L`, with core symbols undefined in the plugin itself.

**Discovery and enablement split by provenance:**

- **Bundled** — built in-tree, installed to `$PREFIX/lib/minimal/plugins/server/`, found relative to the executable → default **enabled**.
- **User** — dropped into the config dir → default **disabled**, opt-in via the TUI.

`plugins.json` records provenance per entry (`[{file, provenance, enabled}]`) so the rule is mechanical rather than a special case. "Came out of this build" vs. "someone dropped this in" is a real trust distinction, not an exemption.

**Startup ordering is load-bearing**: **config load → plugin load → sanity check → serve.** Providers and tools are plugin-registered, so "at least one usable provider" cannot be evaluated before plugins are in.

**Extension points** — each is one optional `extern "C"` symbol; the loader `dlsym`s for each known name and calls it only if present, so symbol presence *is* the capability declaration:

```cpp
// src/server/plugins/plugin_abi.h
extern "C" {
  const char* minimal_plugin_abi_tag();
  const char* minimal_plugin_name();
  const char* minimal_plugin_version();

  // --- Additive: many plugins may each contribute ---
  void minimal_plugin_register_tools(ToolRegistry&, const PluginRegistrationContext&);
  void minimal_plugin_register_commands(CommandRegistry&, const PluginRegistrationContext&);
  // The plugin's own set, replaced whole while the server runs
  // (commands-md's global files); a code command keeps a name it claims.
  void minimal_plugin_register_replaceable_commands(ReplaceableCommands&,
                                                    const PluginRegistrationContext&);
  void minimal_plugin_register_provider_factories(ProviderFactoryRegistry&,
                                                  const PluginRegistrationContext&);
  void minimal_plugin_register_session_observer(SessionObserverRegistry&,
                                                const PluginRegistrationContext&);
  void minimal_plugin_register_services(ServiceRegistry&, const PluginRegistrationContext&);
  void minimal_plugin_register_permission_advisor(PermissionAdvisorRegistry&,
                                                  const PluginRegistrationContext&);
  void minimal_plugin_register_hook_points(HookDispatcher&,
                                            const PluginRegistrationContext&);
  void minimal_plugin_register_tool_sources(ToolSourceRegistry&,          // dynamic tool groups
                                            const PluginRegistrationContext&);
  void minimal_plugin_register_stream_guards(StreamGuardRegistry&,        // may cut a response off
                                             const PluginRegistrationContext&);
  void minimal_plugin_register_round_guards(RoundGuardRegistry&,          // may stop a turn between
                                            const PluginRegistrationContext&);  // tool rounds
  void minimal_plugin_register_reloadables(ReloadRegistry&,               // a cache refreshed at each
                                           const PluginRegistrationContext&);  // session start and /reload

  // --- One per plugin, keyed by the plugin's name ---
  void minimal_plugin_register_permission_models(PermissionModelRegistry&,  // own tools only: RegisterSpec(spec)
                                                 // (permission.hpp) or Register(model)
                                                 const PluginRegistrationContext&);

  // --- Lifecycle: after every session ended, reverse load order ---
  void minimal_plugin_shutdown();

  // --- Exclusive: one global choice. First plugin (by load order) wins;
  //     a second registration logs a warning and is ignored. ---
  void minimal_plugin_register_mention_resolver(MentionResolverRegistry&,
                                                const PluginRegistrationContext&);
}
```

The plugin SDK has **two halves**, and both are frozen surface:

- **Extension points** plugins *implement*, declared by the ABI header (`plugin_abi.h`, with `PluginRegistrationContext` in `plugin_context.hpp` and `PluginEndpoint` in `plugin_endpoint.hpp`): `Tool`, `Command`, provider factory, `SessionObserver`, service provider, `PermissionAdvisor`, `PermissionModel`, `ToolSource`, hook points, `MentionResolver`, and the shutdown hook.
- **Utilities** plugins *consume*, the other SDK headers (`scripts/sdk_headers.txt`), each included for what it provides: `path_confinement`, `file_access`, `atomic_write`, `HttpClient`, `Logger`, `ConfigDir()`, `SessionReader` (read-only history access), the frontmatter parser, `PluginStorage` (§ Plugin storage), the `PluginRpcHandler` calling convention — and the `ServiceRegistry` pointer carried on `PluginRegistrationContext`, which is the consumer side of the service channel (§ Cross-plugin services). `ConfigDir()` is the newest addition: a plugin whose data ships as a seeded config file (the `providers.json` treatment — user-editable text, never compiled in) needs the same directory resolution the server uses, which is exactly the cost-tracker plugin's `cost-rates.json`.

A plugin also *reports*: `PluginRegistrationContext::report_warning` hands the startup sanity check a problem the plugin found in its own configuration (the mcp plugin's `mcps.json`/`channels.json`), printed under the plugin's name beside core's findings.

The block above is the original core of the surface, not all of it: `plugin_abi.h` is authoritative, and `docs/EXTENSIBILITY.md` §1 is the guide to it.

### `SessionObserver` — observe and react

Every other extension point is "provide an implementation." This is the one category for *reacting to harness events* — session naming, turn-completion notifications, git auto-commit, usage tracking, external audit sinks.

```cpp
struct SessionInfo {
    std::string session_id;
    // The session that launched this one (its model: a child session; its
    // process: a `minimal run`), and -- a child only -- the top of the unit
    // it runs in and its depth under it (1 = the top's own child).
    std::string launched_by_session_id, root_session_id;
    int depth;
    std::string name, agent_preset;
    std::filesystem::path project_root;
};
struct TurnSummary {
    int64_t first_seq, last_seq;        // fetch content via SessionReader if needed
    StopReason stop_reason;
    Usage usage;
    std::chrono::milliseconds duration;
    std::vector<std::string> tool_names_invoked;
    std::string model;                  // the request's model id -- /model can switch
                                        //   mid-session, so the preset underdetermines
                                        //   the per-model rate a cost tracker needs
    RequestProvider provider;           // who served it: the providers.json entry's
                                        //   name, url and listing row (its price) --
                                        //   a local server may serve a cloud model's id
    std::vector<ModelUsage> usage_by_model;  // the turn's usage per model that
                                        //   served it: more than one when a fallback
                                        //   model took over mid-turn
};
struct ToolInvocation {
    std::string tool_use_id, tool_name, summary;
    bool is_error;
    std::chrono::milliseconds duration;
};

class SessionObserver {
public:
    virtual ~SessionObserver() = default;
    virtual void OnSessionCreated(const SessionInfo&) {}
    virtual void OnTurnCompleted(const SessionInfo&, const TurnSummary&) {}
    virtual void OnToolExecuted(const SessionInfo&, const ToolInvocation&) {}
    // Rewind (-1 = redo). The seam a file-checkpointing plugin keys on: it
    // maps file snapshots to tool-invocation seqs via OnToolExecuted and
    // restores the snapshot at the cut. Core never restores files.
    virtual void OnSessionRewound(const SessionInfo&, std::int64_t truncated_to_seq) {}
    virtual void OnSessionEnded(const SessionInfo&) {}
    // A background task changed state (the wire's BackgroundTaskEvent, tool
    // name stamped). Never after OnSessionEnded.
    virtual void OnBackgroundTask(const SessionInfo&, const BackgroundTaskEvent&) {}
    // Gone for good: deleted, or purged by retention -- nothing reopens it.
    virtual void OnSessionDeleted(const std::string& session_id) {}
};
```

**`OnBackgroundTask` comes from watcher threads that outlive the session.** The forwarder sits on the shared `SessionChannels` block under the same set/clear discipline as the worker wake: `Terminate` clears it before dispatching `OnSessionEnded`, so a late event (a watcher's `KILLED`) is never observed and never reaches the destroyed `Session`. Its consumer is the `tasks` plugin, which builds the operator's task list from it without knowing which tools produce tasks.

**`OnSessionEnded` is not optional garnish.** Any plugin holding per-session state leaks it forever without one — `tools-bash` holding cwd/env is the concrete case, since sessions terminate and nothing else would tell the plugin.

**`OnSessionDeleted` is the persisted-state twin.** State a plugin keeps in its storage under a session id must survive the session's end -- an ended session is resumed from the store -- so `OnSessionEnded` is the wrong moment to drop it, and before this callback such rows lived forever. It fires once per id when the stored session can never be reopened: deleted (`DeleteSession`, a group's delete, a run record pruned away) or purged by retention (a run record no resume reopens). Only the id is known; no session is live under it. Its consumers are the subagents plugin (the `/subagent-model` choice) and checklist (the session's list); cost-tracker keeps its history on purpose, a spend record like the run record. Dropped like any notification when the dispatch queue is full -- a plugin's own sweep of ids it no longer finds stays the backstop.

**Every payload is an owned value, never a reference.** Observers run on a detached task, so a `const std::vector<Message>&` would dangle. That is also why payloads are deliberately small: rather than copying turn content for every observer that doesn't want it, observers get **`SessionReader`** in the utilities half of the ABI (read-only, the same path `GetMessages` uses) and query by seq range when they need content. The session-titling observer reads seq 0 through it, instead of the payload special-casing "first user message".

**Hard constraint: observers must never wedge a turn.** They return `void` and cannot veto — vetoing is `PermissionChecker`'s job — and they are dispatched **fire-and-forget**, never awaited. (Deliberately *not* "run with a timeout": a detached task cannot be interrupted in C++, so a timeout there would be decorative.)

**Dispatch is one ordered thread, not a pool.** A pool guarantees no ordering between tasks, and these notifications are inherently ordered — an observer that keys off `OnSessionCreated` and releases on `OnSessionEnded` is broken if those can arrive in either order or concurrently. A pool would also make every observer's own state a shared mutable, so writing a correct observer would demand that plugin authors be concurrency experts. Serializing costs nothing real (observer work is meant to be short) and buys both ordering and the guarantee that an observer never runs concurrently with itself. Verified: a second dispatch thread makes a counting observer drop notifications intermittently.

The failure mode shifts accordingly. A hung observer stalls *further* notifications rather than leaking one pool thread — contained (sessions keep running; only notifications stop), and the right trade against silently racing plugin state.

A throwing observer is expected rather than exceptional, since observers are plugin code: each call is wrapped, and one observer's failure never stops the others.

### Hooks — `src/server/hooks/`

The no-compile extensibility tier. A **hook point** is a named, typed event; **core owns the whole mechanism** (point registry, dispatcher, the shell-action executor, fail-open semantics); **plugins contribute points** through `minimal_plugin_register_hook_points(HookDispatcher&, const PluginRegistrationContext&)` and emit them from their own code; **`hooks.json` is pure data** mapping shell commands onto points. Three parties, one seam — the same philosophy that puts providers and tools in plugins: a plugin may create hookable surface, but the mechanism that maps user actions onto events, and enforces the guardrails, is core and never plugin code.

Nine core points are registered by the harness and reserved before any plugin loads: `core.pre_tool_use` (veto-capable), `core.post_tool_use`, `core.user_prompt_submit` (veto-capable), `core.stop`, `core.session_created`/`core.session_ended`, `core.pre_compact`/`core.post_compact`, and `core.permission_prompted`. (The subagent points are the subagents plugin's: `subagents.started`/`subagents.completed`.) The four observe-only lifecycle points are produced by a core bridge over the existing `SessionObserver` registry — observe-only hooks need **no dispatch machinery of their own**, by design: one ordered thread, fire-and-forget, throw-contained, drop-counting are exactly the properties observer dispatch already has. Only the two veto-capable seams are new.

**Where the veto seams sit, and why.** `core.pre_tool_use` fires in `ToolExecutor::PrepareGuarded` after the `AlwaysDeny` short-circuit — a hook never sees a call the policy already denied — and before grants/Ask: a deny suppresses the prompt, and a denial reason becomes the error `ToolResultBlock` the model adapts to, exactly as a permission denial. `core.user_prompt_submit` fires on the **worker at turn-pop**, not in `SubmitTurn` — the reader thread must never block, and a hook action is a subprocess with a budget — and never for a seeded turn (`Session::SubmitSeededTurn`): a subagent's task is the parent model's own formulation, not a user prompt. The two rules together give the one-sentence guarantee: **hooks can only narrow** — every veto site is below the substrate's `AlwaysDeny`/run-mode short-circuits, so `AllowOnly` headless runs never reach a hook, and no path from a hook can raise what the mode lattice resolved.

**The shell contract.** Actions run through `/bin/sh -c` with the JSON payload on **stdin** — never argv-interpolated; the payload is data, not a command line. Exit 0 passes; **exit 2 blocks**, reason = first non-empty output line; anything else **fails open**. Fail-open is enforced by the dispatcher, never the action — a broken guard script must not become a deny, and must not become an allow either: it becomes nothing, logged. The executor is a core-private minimal runner (`setsid`, `killpg` at the deadline, bounded reap, capped capture, `RLIMIT_CPU` + `RLIMIT_FSIZE` backstops, and a stdin write that stops on `POLLERR`/`POLLHUP` — a hook that exits without reading the payload must not turn into a write into a dead pipe); it does not refactor `tools-bash`'s richer wrapper, which serves a different contract (session state trailer, incremental emit). Per-action `timeout_ms` bounds every invocation — the advisor-budget precedent; 0 disables it as an explicit choice, negative values are refused at parse.

**Filters match declared fields exactly.** Each point declares which payload fields are filterable; a filter referencing anything else is a startup warning, and "absent field" never means "any value". No substring matching, and model-controlled input is never filterable — a filter keys on `tool_name`/`permission_key`/`plugin`, not on what the model wrote. These lists are frozen surface for shell consumers: a renamed field silently detaches a user's filter, so treat a point's declared fields as a contract.

Actions run in declared order and the **first block wins** — short-circuit, not collect. Duplicate point names are fatal (the hook-point namespace in name resolution: a slot, never aliased — addressed by config and code, like services). `hooks.json` is its own core file, not a plugin's, because it is shell code the operator opted into as behavior policy across every plugin's tools; a malformed file is **fatal** at the sanity check (a parse error that silently disabled guard hooks is the dangerous outcome), while unknown point names and undeclared filter fields are warnings — a plugin can be disabled while its actions stay in the file. The worked example is `tools-bash.before_command`: a veto-capable point the plugin emits before spawning a shell command, carrying the disclosure-time **resolved program path** — a bash guard at a finer grain than `core.pre_tool_use`, proving plugin-declared points in shipped surface. Deferred, with reasons: `core.pre_compact` veto (blocking auto-compaction bricks the session as occupancy climbs), pre/post LLM-call points (the payload is the whole request), and prompt rewriting/injection.

### Cross-plugin services — ask, don't grab

The sanctioned **pull** channel (`SessionObserver` is the push channel): one plugin can reach another's services without either exposing internals. The providing plugin exports `minimal_plugin_register_services(ServiceRegistry&, const PluginRegistrationContext&)` and hands the registry a non-owning pointer to an **abstract** interface under a name; the same registry pointer rides `PluginRegistrationContext::services` to every registration hook, so a consumer captures it at registration and resolves with `Find` lazily at use time — plugin load order is file order, so the consumer may load before its provider. `Find` returning null is a runtime condition (the provider is disabled), not an error: degrade with a clear message.

Three rules keep it from becoming an event bus or a hidden dependency:

- **Typed at the edges, named in the middle.** The provider ships a header-only, pure-virtual interface (its symbols live inside the providing `.so`, `RTLD_LOCAL`, so nothing else can call them by name — virtual dispatch needs no symbols); a consumer `static_cast`s `Find`'s result to it. The name is the only runtime coupling; the header is the contract, under the same source-compatibility model as everything else.
- **Collisions are fatal, not shadowed.** Service names are their own namespace in name resolution — a slot, so a service may share a name with a tool or command — and the startup check names both claimants. Services are not user-aliasable: the name is addressed by code, never by the model or the user.
- **No bus, no subscribe.** Push already exists; this is pull, deliberately.

First consumer: `tools-bash` provides its per-session shell state as `BashSessionStateService` (shipped header `bash_state_service.hpp`, name `tools-bash.session_state`), and `/restart-shell` resolves the store through `Find` — the same lookup a third-party consumer would use. The full §2.2 spec is `docs/EXTENSIBILITY.md`.

### Plugin storage — `src/server/plugins/plugin_storage.{hpp,cpp}`

The sanctioned way a plugin persists state across restarts, and the reason it is core rather than convention: without it every plugin that needs durable state either rolls its own file format in the data dir or re-derives the session store's concurrency discipline — one connection, one mutex, WAL, migrations — with each author getting it independently right or wrong. "A plugin must call these, never reimplement" applied to `path_confinement`; this applies the same rule to persistence.

- **One shared SQLite file** (`DataDir()/plugins.db`), namespaced by plugin: `plugin` is part of the primary key and the first argument of every method. The namespace is the caller's to pass, not the host's to enforce: plugins are trusted code, and one passing another's name reads its rows — isolation by convention, not structure (`plugin_storage.hpp`). A plugin that wants another's data uses the service channel, not storage.
- **Values are opaque strings** (plugins serialize their own JSON, like everything else in this tree). Schema, semantics, and retention are the providing plugin's business.
- **The escape hatch** for state that does not fit a KV shape: the loader provisions `<DataDir()>/plugins/<plugin_name>/` and carries it on `PluginRegistrationContext::data_dir` (created before the hooks that would use it run). A plugin may keep its own database there, inheriting the discipline as its own obligation.
- **Not session-scoped by mechanism.** Scoping is a keying decision (the checklist plugin keys by session id); cleanup is a plugin decision. A plugin that keys rows by session drops them on `SessionObserver::OnSessionDeleted` (§ *`SessionObserver`*), never on `OnSessionEnded` — an ended session is resumed from the store — or keeps them on purpose: checklist and the subagents plugin drop theirs; cost-tracker keeps its history, a spend record that outlives the session.
- Open failure is **fatal at startup** (a newer-schema store is refused like a newer session DB), because the seam is handed to plugins at load time and bundled plugins may depend on it.

The `PluginCall` server half (session_service.cpp) is the *transport* side of this: it resolves `plugin_name + ".rpc"` through the sealed `ServiceRegistry` and maps the outcome to statuses (`NOT_FOUND` = plugin disabled or absent, `INVALID_ARGUMENT` = bad request or handler refusal, `INTERNAL` = handler threw). Core defines the calling convention (`plugin_rpc.hpp`) but neither payload nor semantics — a web or mobile frontend consumes the same unary RPC the TUI would.

### `MentionResolver`

```cpp
class MentionResolver {
public:
    virtual std::vector<std::string> Suggest(std::string_view prefix,
                                              const std::filesystem::path& project_root,
                                              int limit) const = 0;
};
```

Core default: `PrefixMentionResolver` — **case-sensitive prefix match, listing exactly one directory** (the deepest complete component in the prefix) and filtering its entries, precisely like bash path completion. It never walks recursively: a repo with `node_modules`/`.git` would make every debounced keystroke expensive, contradicting the low-CPU goal. Descent happens only when the user types `/`. A plugin can replace this wholesale — fuzzy matching is the obvious candidate, and is deliberately *not* built in.

There is no authentication seam: the server listens only on an owner-only unix socket in the user's own data directory, so the filesystem permission is the access control, and the local-only topology above is the security assumption that makes that enough. A shared or remote server would need far more than a connection check and stays out of scope.

### Core vs. plugin surface

**The rule.** Core plus one provider plugin is the minimal harness: a text-only LLM shell that boots from config defaults. Everything else is a plugin, and every plugin can be disabled alone without core knowing it existed — *load-bearing for the default experience does not make something core*; shipping enabled covers that. Something is core only when it

1. **enforces or composes** what other parts rely on — the permission gate *pipeline* (operator kill switches, run modes, grants, prompts, fail-closed), persistence, cancellation, process/fd hygiene. Plugins own the *policy* that pipeline applies to their own subjects (per-host for web; per-server, per-transport and per-tool for MCP; per-skill for skills), never the pipeline (§ *Permission model*);
2. **arbitrates between plugins** — registries, name resolution and collisions, reserved namespaces, load and rollback;
3. **is the shared vocabulary** — messages, the tool/command/provider contracts, events, the wire protocol;
4. **runs the loop** — the turn engine and *when* compaction triggers (a strategy is pluggable).

**The test, server and client alike.** Two questions place a piece:

1. Can core run without it — even if it adds value, makes things easier, or opens new workflows? Yes → plugin.
2. If not: is it interchangeable — could a user write their own (a provider, a chat view, widgets that redefine how the standard ones look)? Yes → a slot core defines, with a bundled plugin as the default; a *required* slot left empty refuses startup, as no provider does. No → core.

**Core is the mechanism; a plugin is the off switch.** Core is what everything else relies on — sessions, the loop, persistence, the permission pipeline, the context-contributor system — and is always on. A core setting may tune or bound a core mechanism, and `0` may mean off for a timer or a limit: `background_wake`, `server.idle_grace_ms`, `project_local.mode`, the compaction trigger. A capability that can be built from core mechanisms is a plugin, even when it ships enabled by default, and disabling the plugin is its off switch: nothing of it remains — no subscription, no state, no tool, no prompt text. A core setting that switches off what a plugin provides is misplaced. Cross-session messages are the worked case: the `sessions` subscription every top-level session holds is a default the `signals-message` plugin registers (`SignalService::AddDefaultSubscription`), not a core setting, so disabling the plugin removes it along with the only tool that sends (a child session holds what its starter wires: the `subagents` plugin links parent and child). What stays is core's mechanism — the reserved `sessions` source and `DeliverInternal`, idle until some producer plugin uses them (§ *Signals*).

**Plugins are trusted, in-process code built from source**: a plugin can do anything the host can (§ *Server plugins*: `dlopen` admits no sandbox). Core therefore enforces robustness and ordering — collisions, layering, fail-closed defaults, throw containment — never distrust. "A plugin could misuse or spoof X" is no argument for keeping X in core or for narrowing a seam; a seam that is awkward to use correctly gets an SDK helper, not less plugin control.

**Seams arrive with their first consumer.** An extension point, hook or feature is added in the same change as its first real consumer — the service registry came with `/restart-shell`, round guards with `repetition-guard` — never ahead of a use case. An idea with no use case is parked (§ *Deferred / open items*, `docs/EXTENSIBILITY.md` §7), not designed; § *Non-goals* lists what is deliberately not built at all.

Core never names a plugin, a plugin's tool, or a plugin's directory layout: a plugin that needs core to know something about it declares it through a seam (a reserved namespace, `ToolSource::ReconnectHint`, `Tool::Summary`, `minimal_plugin_describe_project_content`, the `DISABLED_BY_DEFAULT` marker, the `.rpc` handler PluginCall reaches).

**Text the model reads names no configuration.** Tool descriptions, tool results and errors, and the briefs core and plugins write into a session's prompt say only what the model can act on (retry, call another tool, tell the user); they never name a config file or its path, a setting, what a preset declares, a secret or its reference, or list the loaded plugins, backends or dialects. Operator-facing text — the server log, `/`-command output, config checks — may name anything. Core holds its own text to the same rule; the full statement is `docs/PLUGINS.md`, "What a tool tells the model".

**The SDK.** `scripts/sdk_headers.txt` (v0, unstable) lists the core headers a plugin may include: the ABI, the types its hooks take, and shared utilities. `scripts/client_sdk_headers.txt` is the client plugins' equivalent: one directory, `minimal/client/sdk/` (the ABI, the seam headers -- `host`, `render`, `views`, `widgets`, `prompt_editor`, `chat`, `registries` -- the render and widget contracts, the shared helpers, and `sdk/policy.hpp`), plus the wire types (the generated header, and `minimal/v1/fwd.hpp`, the forward declarations the SDK headers name them through) and a list of common utilities; nothing else under `minimal/client/` is SDK. The `plugin_conformance` test fails on any other include. The `plugin_matrix` test runs the real server binaries with no server plugins (`--check` must fail), with only `provider-openai` (must complete a turn), and with each other bundled server plugin that ships enabled disabled in turn (must still complete one).

| Subsystem | Placement | Why |
|---|---|---|
| Permission machinery (resolving defaults and presets, narrowing folds, run modes, grants -- no rules: those are each plugin's), config + frontmatter loader, the agent loop and child sessions (`core.child_sessions`: start and continue, the inherited stance, withheld tools; launched runs, their unit root and depth, ownership and the cascade that ends what a terminated session owns, launch announcements to every session above a run; the status hub a unit's or a group's live status is watched through), tool-calling machinery, tool namespaces/groups and tool-source activation, the signal router, session storage, gRPC transport, concurrency | **Core** | Mechanisms everything else calls into — the stable foundation, not customization points. |
| MCP client (`mcp`) + its picker (`mcp-view`) | **Bundled server/client plugin pair** | Everything MCP — servers, transports, `mcps.json`/`channels.json`, the per-server permission model, `/mcp`, the channel producer — reaches core only through generic seams (reserved tool namespace + tool source, permission model, `core.signals` external ingress, `mcp.endpoint`, shutdown hook). Disabled, nothing MCP remains on the wire, in the catalog or in the client. See § *MCP*. |
| `SessionSupportService` (`core.session_support`) | **Core-provided service** | The one pull seam a session-lifecycle plugin needs: transcript reads, the session's own provider, rename-and-notify (`SessionMetadataEvent`), and reopening a stored session with nobody attached (`ReopenSession`, the resume path; first consumer `scheduler`). Provided before `Seal()` so the name is collision-scanned; late-wired at serve stage. |
| `path_confinement` / `file_access` / `atomic_write` / `HttpClient` / `Logger` | **Core, exposed to plugins as utilities** | A plugin tool must call these, never reimplement path safety. Inbound ABI surface. |
| `PluginStorage` (per-plugin KV) + per-plugin `data_dir` | **Core, exposed to plugins as utilities** | The same rule one level up: plugins must not each reinvent SQLite's concurrency discipline in the data dir. The namespace is the boundary; state that needs its own schema gets its own database under `data_dir`. |
| `read`/`write`/`edit` (`tools-fs`), `grep`/`grep_files`/`glob` (`tools-search`), `bash` (`tools-bash`) | **Bundled plugins** | Not structurally privileged -- including their permissions: each plugin's `permission.hpp` declares its tools' defaults (the dotenv denies, path or command patterns, `out_of_workdir`), and core resolves them the same way it resolves a third-party plugin's spec; core names none of these tools. Bash is split out: distinct security profile, and the one with a plausible alternate implementation (container/remote executor) someone would actually swap. |
| checklist tools (`checklist_set`/`_update`/`_view`) + `checklist.rpc` service | **Bundled plugin** | The model's per-session task scratchpad. Exercises the PluginStorage seam and the PluginCall dispatch convention as a third-party plugin would; UI presentation lives in consumers, fetched over the generic channel. |
| `cost-tracker` (observer + `/cost` + startup rates auto-refresh + `.rpc` + `.endpoint`) | **Bundled plugin** | The cumulative-totals consumer of the token accounting above. Observer-only writing; `/cost` and the `.endpoint`/`.rpc` surfaces read the same store, so a report cannot disagree with itself. The `.endpoint` (PluginCall and the totals stream) is the UI data path — the checklist shape, command-free, because cost is the operator's business and no model tool belongs here. |
| OpenAI provider (`provider-openai`) | **Bundled plugin** | Two-method interface; the obvious thing to fork. |
| Anthropic provider (`provider-anthropic`) | **Bundled plugin** | Same rationale as `provider-openai` — two-method interface, obvious to fork. Its "@effort" variant wire shape (`thinking: {budget_tokens: N}`) is a second, sibling kind-keyed registry (`VariantParamsRegistry`, `llm/variant_params.hpp`) alongside `ModelCatalogRegistry`/`MetadataCatalogRegistry` — same additive, non-capability-query rationale, registered under the plugin's own kind string ("anthropic"). Core's dispatcher (`VariantParametersFor`) falls back to the generic `reasoning_effort` shape for any kind with no registered provider. |
| Built-in `/`-commands (`commands-core`, `commands-md`) | **Bundled plugins** | Built-in commands split across two bundled plugins by authoring shape — native C++ (`commands-core`) vs. markdown-declared (`commands-md`) — not nine one-off plugins. |
| `memory` (tools + `/memory` command + the `memory-view` client plugin) | **Bundled plugin pair** | Facts and learned skills the model saves for later sessions, as markdown files under one token budget. Everything saved is in every session's context (pinned facts in full, the rest as one line), so recall never depends on the model thinking to search; a save that does not fit fails and makes the model curate. Project entries live in the project and load only for a trusted one. |
| llama.cpp KV-cache commands (`llamacpp-kv`) | **Deferred to v1.x+** | Retained below as the worked example that drove the plugin design, not shipped in v1. |
| Scheduled prompts (`scheduler`: the tools, `/schedules`, its store, the cron grammar, the catch-up rule) | **Bundled plugin** | A producer on core mechanisms: an addressed signal delivers the prompt, a pending task holds the server, the resume path reopens a closed session. Disabled, nothing fires and nothing holds the server. |
| `spawn_subagent` tool (new child or continue, `task` forms per node preset), its allow-list, limits, model order, prompt prefix, result wording, hooks, `/subagent-model`, channel wiring | **Plugin** (`subagents`, enabled by default) | Policy built from core mechanisms: core starts, continues and constrains a child through the `core.child_sessions` service, and everything about when, how many and what for is the plugin's. Disabling it is the off switch. |
| Skills (`skills`: the `skill` tool, its permission model, the listing and preloads) | **Bundled plugin** | Prompt content a preset opts into; its gate is a plugin permission model, its listing and preloads are preset extensions. Disabled, no skill concept remains. |
| `PrefixMentionResolver` | **Core default**, plugin-overridable | The minimum default needed to function. |
| Themes, skill files (`SKILL.md`), agent presets, prompts | **Not plugins — config** | Pure data; a plugin would add ABI/build complexity for something that is already just a file. |
| Syntax-highlighting grammars | **Client slot**, bundled `syntax-grammars` plugin | Additive and language-keyed (EXTENSIBILITY.md §4.2): each grammar carries its node-type table, function-name positions and fence aliases; core keeps the highlighter. |
| Permission and confirmation modals | **Client prompt kinds**, bundled `consent-prompts` plugin | Required kinds (EXTENSIBILITY.md §4.2): the TUI can run without this look but not without these questions, so core builds the payload, keeps the layer topmost and fails closed, and a plugin draws the modal. |
| Prompt editor | **Client slot**, bundled `prompt-editor` plugin | Exclusive and required (EXTENSIBILITY.md §4.2): the TUI cannot take input without one, but a different editor (a vim mode) is the obvious replacement. Core keeps key decoding, the catalog, mentions, history and the submit paths. |

`ask_user` (`tool-ask`) is also a bundled plugin, not listed as its own row — see *Asking the user* above for its rationale.

### `llamacpp-kv` — the worked example (deferred to v1.x+)

Not shipped in v1, but recorded because it is what drove the plugin design and it is the template for any provider-adjacent extension.

llama.cpp speaks the OpenAI API, so it needs no dedicated provider; only its non-standard `POST /slots/{id}?action=save|restore|erase` is special. Making this a plugin **deleted an abstraction** (`ProviderExtension`/`QueryExtension`) rather than fixing it, and dissolved a real bug along the way: a per-provider `default_slot_id` combined with a shared provider instance meant every session thrashed slot 0, and `/save-session` from one session could snapshot another's cache.

The plugin would read `base_url`/`api_key` from `CommandContext`'s resolved `ProviderConfig` and issue its own HTTP calls via the exposed `HttpClient`. **It needs no global config**: the save directory is a llama.cpp server-side flag (`--slot-save-path`), the filename is the command argument, the endpoint comes from the active provider. Slot pinning, if wanted, is `parameters: {"id_slot": N}` in a `providers.json` entry — the existing pass-through already carries exactly this class of knob.

Two residual notes, both now visible configuration rather than hidden bugs. Two sessions sharing one provider entry share its slot and will evict each other — use a second entry. And compaction rewrites the prefix a saved cache was built from, which makes a restored slot **less useful, not incorrect**: llama.cpp prefix-matches and recomputes the divergent tail. There is no correctness obligation for `/compact` or `/clear` to invalidate anything, which is why this plugin needs no cross-plugin notification hook.

## Client plugins — `src/client/plugins/`

The source-compatibility argument applies to the client exactly as to the server (same tree, same toolchain, pinned FTXUI), so passing `ftxui::Component` (a `shared_ptr<ComponentBase>`) across the boundary is no worse than the `unique_ptr<Command>` already passed server-side. Same ABI tag, same provenance-based enablement.

**A UI plugin is usually a *pair*** — a server-side data source plus a client-side view. Adding a bespoke core RPC per plugin would defeat the purpose, so there is exactly one generic channel:

```proto
message PluginCallRequest  { string plugin_name = 1; string method = 2; string json_payload = 3; }
message PluginCallResponse { string json_payload = 1; }

rpc PluginCall(PluginCallRequest) returns (PluginCallResponse);
rpc PluginSubscribe(PluginCallRequest) returns (stream PluginCallResponse);
```

Core defines neither payload nor semantics; plugin authors define their own JSON on both ends.

**Core hosts; plugins present.** Under the test in § *Core vs. plugin surface*, client core is the machinery that hosts plugin-registered views — state, transport, composition (layout, modal layering, focus, keybinding dispatch), orchestration verbs and the plugin host. All presentation is plugin surface, reached through views and named slots, with bundled plugins as the defaults. `docs/EXTENSIBILITY.md` §4 is the full core-vs-pluggable split, with each slot's status, and wins where the two disagree.

| Kind | Mechanism | Support |
|---|---|---|
| New self-contained view (panel, side view or modal) | register a `View` — placement + default keybinding, remappable | **v1** |
| Fill a named slot | slot registry | **v1**: tool-result and display-kind renderers, message-kind presentation, status-bar segments, prompt renderers, markdown engine, syntax grammars, chat surface |
| Replace a default presentation (chat view, prompt editor, widgets, tab bar, pickers, the permission prompt) | an exclusive slot or a bundled view; disable the bundled default | **v1**, every one (EXTENSIBILITY.md §4.2) |
| Restructure the frame, the state, the transport | — | **No** — write a different client |

Slots:

1. **Tool-result renderers keyed by tool name — v1.** The strongest case in a plugin-first harness: a plugin shipping a `sql_query` tool wants a table, a `diff` tool wants colored hunks, not raw text. The plugin owns both the tool and its rendering. A renderer registered for a tool whose plugin is disabled falls back to default rendering rather than erroring. A renderer for a *core* tool (a diff view for `edit`) is equally legitimate — bundled tools are themselves plugins, replaceable via `plugins.json`, and rendering follows the same rule. *[Update: tools now also attach a typed display payload (`ToolResult::display`, `{"kind": ...}`) that is never sent to the model, and a second slot keyed by that kind — `DisplayRenderer` — draws it for every tool that emits it. The tool decides what its result is, the client decides how it looks, and a tool emitting a core kind (`diff`, `file`, `process`, `markdown`) needs no client plugin at all. A tool-name renderer still takes precedence. Contract and vocabulary: EXTENSIBILITY.md §4.2, "Tool-result display payloads".]*
2. **Message-kind presentation — v1.** Additive renderers keyed by message kind (agent text, thinking, tool activity, system); the bundled `chat-renderers` registers the defaults § *Message-kind rendering* specifies, as fallbacks any plugin's claim replaces. The data plane — event demux, scrollback virtualization, streaming buffer — stays core regardless of who renders a row.
3. **Chat surface — exclusive, required.** The chat view is a plugin (bundled `chat-view`): one pane per tab, fed each frame a `ChatFrame` built from core's data plane (EXTENSIBILITY.md §4.2); two claimants are fatal at startup, naming both, and replacing a bundled default means disabling it (EXTENSIBILITY.md §4.2, *Slot semantics*). The interface is deliberately big and deliberately the only one of its kind — message-kind slots cover the common case, a whole new chat UI is a whole different component.
4. **Status-bar segments — v1.** Plugins register segment providers (`{git_branch}`), each placing itself (a side and an order); the host composes the bar from what is registered, and `ui.json`'s `status_segments` hides or moves a segment by id. Plugins add content and say where; the user has the last word.
5. **Markdown engine and syntax grammars — v1.** The md4c adapter is a bundled plugin (`markdown-md4c`) in the exclusive slot, core rendering plain text without one; a replacement engine must carry the streaming contract itself (§ *TUI rendering*). Grammar registration is additive and language-keyed, the vendored set registering as the defaults.
6. **Tools-panel / session-picker columns — later.**

```cpp
// src/client/plugins/view.hpp
enum class ViewPlacement { Panel, Modal, Side };  // Side: the frame's left column
struct ViewSpec {
    std::string id;                  // stable; how keybindings.json addresses it
    std::string title;
    ViewPlacement placement;
    std::string default_keybinding;  // user-remappable
    std::vector<DeclaredAction> actions;  // its own keys, while it has the keyboard
};
class View {
public:
    virtual ~View() = default;
    virtual const ViewSpec& spec() const = 0;
    virtual ftxui::Component component() = 0;
};

// src/client/plugins/tool_result_renderer.hpp
class ToolResultRenderer {
public:
    virtual ~ToolResultRenderer() = default;
    virtual std::string_view tool_name() const = 0;
    // Takes the tool *input* as well as its result -- a diff renderer needs the
    // file path, not just the hunk text.
    virtual ftxui::Element Render(const nlohmann::json& tool_input,
                                   std::string_view result_text, bool is_error) const = 0;
};

// src/client/plugins/include/minimal/client/sdk/client_plugin_abi.h -- SHIPPED; abridged
// here (the header is authoritative; docs/EXTENSIBILITY.md §1 is the guide).
// Every hook takes (Registry&, const ClientPluginRegistrationContext&) from the
// first symbol: the context carries the per-plugin `config` slice, an
// `AttentionSink*`, and the `ClientApi*` data path (GetMessages paging plus the
// PluginCall/PluginSubscribe channel) -- the struct-argument rule the server's
// `PluginRegistrationContext` taught, applied from day one so no hook ever
// needs a second signature sweep.
extern "C" {
  const char* minimal_client_plugin_abi_tag();
  const char* minimal_client_plugin_name();
  const char* minimal_client_plugin_version();
  void minimal_client_plugin_register_views(ViewRegistry&, const ClientPluginRegistrationContext&);
  void minimal_client_plugin_register_renderers(ToolResultRendererRegistry&, const ClientPluginRegistrationContext&);
  void minimal_client_plugin_register_message_renderers(MessageRendererRegistry&, const ClientPluginRegistrationContext&);
  void minimal_client_plugin_register_status_segments(StatusSegmentRegistry&, const ClientPluginRegistrationContext&);
  void minimal_client_plugin_register_chat_surface(ChatSurfaceRegistry&, const ClientPluginRegistrationContext&);        // exclusive
  void minimal_client_plugin_register_markdown_engine(MarkdownEngineRegistry&, const ClientPluginRegistrationContext&);  // exclusive
  void minimal_client_plugin_register_syntax_grammars(SyntaxGrammarRegistry&, const ClientPluginRegistrationContext&);
  void minimal_client_plugin_register_observers(ObserverRegistry&, const ClientPluginRegistrationContext&);
}
```

Both registries follow the server's collision rules: a duplicate is fatal. View ids and status segments are names — alias-resolvable, and an aliased view is bound in `keybindings.json` (and opened by view hints) under its alias, while the plugin's own `HostUi` requests keep using its canonical id (each plugin's `HostUi` is bound to it). Renderer keys (`tool_name()`, payload kinds) are slots: not aliasable, so a duplicate is resolved by disabling a plugin. A renderer registered for a tool whose plugin is disabled falls back to default rendering rather than erroring.

**Shipped shape.** The host lives in `src/client/plugins/` (loader = the server loader's twin; `NameTable` lives in `src/common` so both loaders run one collision mechanism, each with its own namespaces and policy). Client plugins link the SHARED `minimal::client_core` -- the same one-copy-in-memory argument as the server core -- and are discovered from `client-plugins.json` (client-owned and rewritten, bundled dir `plugins/client/`, user dir `config_dir/client-plugins/`; a separate file from the server's `plugins.json` precisely so neither writer can stomp the other's entries). Two user-facing config files become plugin infrastructure here: `keybindings.json` (view ids) and `ui.json`, whose `status_segments` addresses status-bar segments by id. Render-time inputs travel with the call, `const Theme&` included: plugins load before the theme does (theme `sections` reference loaded plugin names), so nothing renderable can capture a theme at registration.

Three policies complete the surface:

- **The prompt layer is topmost.** Permission, confirmation and plugin prompts render above every view; no view can mask one or steal its input. It is a layering rule the host enforces whoever renders the prompt — permission and confirmation are prompt-renderer kinds like any plugin's, which the bundled `consent-prompts` fills (EXTENSIBILITY.md §4.2). Invariant, tested.
- **Client plugins own their data path.** A plugin view wanting live data subscribes itself through the generic `PluginCall`/`PluginSubscribe` channel; core transports and never interprets plugin payloads. A plugin *pair* binding a server command to a client view works the same way: the client side observes its own `CommandResult` — whose `view_hint` names the view — and opens or refreshes it.
- **Attention is raiseable.** Plugins receive an `AttentionSink` at registration and may raise or clear tab/global attention; core event derivation (§ *Tab states and attention*) remains the default source, and the `!` glyph stays the only color-independent signal.
- **`PluginSubscribe` is tri-state** (`SubscribeOutcome`: cancelled / ended / error) -- a single bool conflated the subscriber's own cancellation, a clean server close, and a refusal or transport death. Live subscriptions are cancelled at client teardown; the sink and data-path pointers a plugin captures at registration are host-owned for the process lifetime (the temporaries that once dangled them are the exact bug class the R harness tests now pin).

**Consequence:** `keybindings.json` and `ui.json`'s `status_segments` become **load-bearing plugin infrastructure**, not just user conveniences — they are how plugin-registered views and segments are addressed, so their schemas must accommodate names that don't exist at compile time.

**Caveat on the obvious first examples:** an "agent context info view" is a view over **core** data (token accounting is core) — it needs a core RPC plus a core view, which is far cheaper than the plugin machinery. The plugin system earns its keep when the *data* is third-party too: the MCP picker became a plugin view (`mcp-view`) exactly when the MCP client became plugin data.

## TUI rendering — `src/client/render/`

`MarkdownFTXUI` was considered and rejected — unmaintained. Instead **md4c** (`mity/md4c`, MIT, SAX-style C Markdown parser with GFM extensions, no transitive dependencies), with a hand-rolled adapter mapping its parse events onto `ftxui::Element`s — the same call made for `openai-cpp`: own the boundary rather than depend on someone's thin integration layer.

```cpp
// src/client/render/markdown_renderer.hpp
class MarkdownRenderer {
public:
    // md_parse() with MD_DIALECT_GITHUB plus MD_FLAG_LATEXMATHSPANS (tables,
    // strikethrough, tasklists, permissive autolinks -- chat text contains bare
    // URLs constantly -- and dim-styled $...$ math, which math-heavy models emit
    // without ever being renderable in a terminal).
    // enter_block/leave_block/enter_span/leave_span/text callbacks build ftxui::Elements.
    // MarkdownOptions (sdk/render.hpp, via MarkdownEngine::RenderWith): the
    // user's own typed message turns math spans off -- `$d: $(` is a shell
    // line -- and keeps a top-level paragraph line's leading spaces, read back
    // from the source through md4c's text pointers.
    ftxui::Element Render(std::string_view markdown_text,
                          const MarkdownOptions& options = {}) const;
};
```

**Streaming**: md4c has no incremental parse API, and more fundamentally *cannot* soundly parse partial input — `**bold` can't be interpreted before its closing `**` arrives, so chunk-parsing would produce wrong output, not just slower output. Resolved with a debounce:

```cpp
// src/client/render/streaming_markdown_view.hpp
class StreamingMarkdownView {
public:
    void AppendDelta(std::string_view text);  // O(1) amortized, per TextDeltaEvent
    void Finalize();                            // ContentBlockStop/MessageStop
    ftxui::Element Render() const;
private:
    std::string accumulated_text_;
    ftxui::Element cached_render_;
    std::chrono::steady_clock::time_point last_reparse_;
    bool finalized_ = false;
    static constexpr auto kReparseDebounce = std::chrono::milliseconds(120);
    // Re-parses only if !finalized_ && text changed && elapsed >= debounce;
    // Finalize() always does one authoritative reparse, replacing artifacts from
    // mid-stream unclosed spans.
};
```

Scrollback (`GetMessages` results) never touches `StreamingMarkdownView` — those messages are complete, so each gets one `MarkdownRenderer::Render()`.

**Syntax highlighting**: **tree-sitter** core plus a curated grammar set (`cpp`, `python`, `javascript`/`typescript`, `bash`, `json`, `yaml`, `rust`, `go`). A hand-rolled regex tokenizer was considered and rejected: regex cannot soundly handle nested/context-free constructs (Rust nested block comments, C++ raw strings, JS template-literal interpolation), so it fails exactly where correctness matters, and every language becomes a bespoke ruleset to keep debugging — with visibly ugly failures, since this is user-facing output. tree-sitter's cost is front-loaded and mechanical: each grammar repo ships a generated `parser.c`, so vendoring means compiling a small C file, not running the tree-sitter CLI/Node toolchain. Per-language work is one node-type → category table. The `FetchContent` vendoring path this needs already exists — built for the bash tool's command scanner, one track earlier — so a grammar here is a target declaration, not new plumbing.

```cpp
enum class HighlightCategory { Keyword, String, Comment, Number, Function, Type, Operator, Plain };

class SyntaxHighlighter {
public:
    // Returns plain text if `language` isn't in the curated set.
    ftxui::Elements Highlight(std::string_view code, std::string_view language) const;

    // The tested seam beneath Highlight: byte-range spans with categories, no
    // FTXUI. FTXUI render output is not unit-tested (visual, low yield), so the
    // node-type -> category mapping is asserted here instead. Plain spans are
    // informational defaults, not claims (a Plain parent covers the whole
    // input); "later wins" applies only among categorized spans.
    std::vector<HighlightSpan> HighlightCode(std::string_view code, std::string_view language) const;
};
```

The grammars are pinned and compiled by `cmake/TreeSitterGrammars.cmake` (FetchContent, each pinned to the commit its release tag resolved to and fetched as that commit's tarball under a SHA-256; each grammar is just its generated `parser.c` plus an optional external scanner, so the grammar repos' own CMake is deliberately not run). Note that keywords are *anonymous* nodes in tree-sitter grammars (`"return"`, `"if"` — string literals in the grammar), so the rule tables apply to anonymous node types as well; named-node-only matching would color no keyword at all.

The highlighter never hardcodes a color; the theme supplies one per `HighlightCategory`, keeping highlighting and theming separate.

**Both engines are slots, not privileged code paths.** The md4c adapter is the default registrant of an exclusive markdown-engine slot — a replacement engine must carry the streaming contract itself (partial input cannot soundly parse; the debounce and the authoritative `Finalize()` reparse are the implementer's obligations, not the host's). The syntax highlighter takes additive, language-keyed grammar registrations with the vendored set as the defaults. `docs/EXTENSIBILITY.md` §4.2 specifies both.

**Themes**: `themes/*.json`, bundled `dark`/`light` (and the ported opencode `lucent-*` variants), seeded like other config. Flat role/category → truecolor RGB:

```json
{
  "name": "dark",
  "colors": {
    "user_message": "#7dd3fc", "assistant_message": "#e5e7eb", "thinking": "#6b7280",
    "system_message": "#a1a1aa", "error": "#f87171", "attention": "#fbbf24",
    "border_focused": "#7dd3fc", "border_unfocused": "#3f3f46", "status_bar_bg": "#18181b",
    "syntax_keyword": "#c084fc", "syntax_string": "#86efac", "syntax_comment": "#71717a",
    "syntax_number": "#fbbf24", "syntax_function": "#7dd3fc", "syntax_type": "#fde047",
    "syntax_operator": "#e5e7eb"
  }
}
```

`src/client/render/color_downsample.{hpp,cpp}` maps truecolor to the nearest 256-/16-color entry, checked once at startup against `COLORTERM`/`TERM` — themes are authored once and degrade automatically. Bundled-theme contrast is validated per family: each bundled theme's text roles must hold WCAG 3.0 against the terminal background the theme is named for (dark against black, light against white). Requiring every color to work against *both* backgrounds would forbid exactly what a theme family exists to express — near-white assistant text in the dark theme, near-black in the light one. `slate` and `moss` are for *transparent dark* terminals, whose backdrop is whatever the wallpaper shows: their text roles hold WCAG 3.0 against both black and a mid-dark `#333333`, and against a typical `#1e1e1e` body text holds 7:1 and every other text role 4.5:1. They once had to hold against white too, which squeezed every role into one mid-grey luminance band (≈ 0.10–0.30) and left them muddy: body text, hints and accents became indistinguishable in brightness.

## TUI layout — `src/client/`

**FTXUI capability note** (verified against `component.hpp` / `component_options.hpp`): `Modal`, `Dropdown`, `Window` (titled + resizable), `ResizableSplit`, `Collapsible`, `Container::Tab`, `Menu`, `Toggle`, and `Hoverable` all exist, and `InputOption::multiline` exists and defaults to true. `Collapsible` implements the collapsed-by-default thinking/tool-activity design directly; `Window` gives the running-tools panel its title and resize; `ResizableSplit` gives layout proportions.

**A tab is a unit of work. Nothing else.** A unit is a root session and the sessions under it (its subagents, theirs), or a run group and its members (each with the sessions under it); the tab's chat shows one **member** at a time, and selecting another swaps it in place. Tabs are not the universal container: unit tabs are dynamic, plural, and carry state/attention semantics, while utility views are singletons with no meaningful "thinking"/"waiting" state. Differentiate by usage pattern:

| Surface | Mechanism | Why |
|---|---|---|
| Unit of work (the shown member's chat + the prompt) | **Tab** (`Container::Tab`) | Persistent, plural, stateful |
| Session picker | **Modal** | Transient — open, choose, dismiss |
| Permission / confirmation prompt | **Modal** | Transient, demands an answer |
| Running-tools view | **Panel** (`ResizableSplit`) | A *monitor* — wanted visible *while* working |
| Checklist, the unit's member tree | **Side view** (the left column) | Read beside the chat at full height; navigation only |
| Command results (`/help`, `/providers`, config changes) | view, status line, or transient error — **never a chat row** (§ `/-command system`) | `CommandResult.display` decides |

Frame: `tab bar / [optional side view |] active session view / optional panel / prompt editor / status bar`, plus a modal layer. There is no separate "agent view" — that *is* the tab. The panel is a capped region in v1; a `ResizableSplit` drag handle is polish that lands with the panel-column slots. The client redraws from state snapshots at a fixed cadence: gRPC reader threads mutate client state only and never touch components, so the bridge is a snapshot pump rather than per-event posts.

**The side column.** A `ViewPlacement::Side` view takes a column at the frame's left (`ui.json` `side_panel.width`, 32 by default), from under the tab bar down to the status bar; the session view, the panels and the prompt editor sit to its right, and the status bar keeps the full width. Core owns the column -- its width, its focus and its narrow-terminal fallback -- and the plugin only what is in it; it holds one side view at a time (showing one hides the other). `LayOutSide` (`view/frame_renderer.hpp`, unit-tested) decides per frame: docked when the terminal has at least `kSidePanelOverlayBelowColumns` (100) and the column leaves the rest `kMinMainColumnsBesideSide` (40); otherwise the side view is drawn over the chat's left edge (`clear_under`), and only while it has the keyboard -- an overlay that stayed would hide the conversation it covers, and a docked column would leave an 80-column chat 48. A side view is a panel to the focus rules (the focus cycle visits it first, being leftmost; a printable key it declines goes back to the prompt), and the frame decides its place before anything beside it renders, so what fits text to a width itself -- the editor's wrap, the logo's art -- reads the narrower one (`HostUi::MainColumns`). A docked view the last frame did not draw -- a hidden overlay, a panel with no room -- takes no mouse event (`PluginViewEntry::drawn`); the side view is offered a click over its box ahead of the chat it may cover.

```
+----------------------------------------------------+
| main  explore  build  api-fix  test                 |
+-----------+----------------------------------------+
| side view |        chat window (virtualized)        |
| (optional,+----------------------------------------+
|  toggled) | panels (optional, toggled)              |
|           +----------------------------------------+
|           | > multiline prompt editor               |
+-----------+----------------------------------------+
| minimal v0.1.0 | gpt-4.1 | 12.3k/128k | build | ask |
+----------------------------------------------------+
```

**Client state model:**

- **A tab is a container; its session is a nullable reference.** `OpenTab` mints a TAB only — no RPC, no server row — and the session comes into existence when the first message is submitted (`SubmitChatTurn` → `EnsureSession`, a single-flight create on the async RPC worker; queued sends all land on the one created session). This is the structural fix for 0-message junk rows: nothing is persisted until there is something to say, and a tab abandoned before that leaves nothing behind. Tabs are keyed by a client-generated `tab_id` (session ids cannot key a sessionless tab); the session-keyed senders remain the wire layer beneath the tab-keyed `Submit*` entries. `/model <ref>` and `/agent <name>` on a sessionless tab STAGE into the tab's pending create-options (validated by the server at `CreateSession`, reflected in the status bar immediately) instead of minting a session to switch on.
- `SessionState` per tab: **bounded sliding** scrollback window (against `GetMessages`; paging older beyond `ui.json`'s `scrollback_window_max_messages` evicts pages from the window's NEWEST end and flags the trim, which the view renders as a boundary marker -- the wire only pages descending, so newer pages return with the next turn refresh, never a silent gap), `StreamingMarkdownView` for the in-flight message (stream recreation keyed on `turn_seq`, not a buffer-size heuristic; `Finalize()` runs once per turn), derived tab state, pending prompt, per-session tool rows (output capped at append, head ¼ + marker + tail ¾).
- The frame renders the FOCUSED tab from a deep snapshot (`GetDetails`); the tab list and the tools panel read light snapshots (`TakeLightSnapshot`) -- a frame deep-copies one tab, not every tab. The 20 Hz pump posts only when `UiVersion()` moved, plus three conditional wake hints — a pending prompt-editor debounce, a dirty `StreamingMarkdownView` reparse (`PendingReparseHint`), and elapsed-bucketed running-tool redraws (50/100/1000 ms) — which replaced an earlier unconditional 5 Hz floor so an idle client posts nothing at all. The pump's posts are COALESCED: at most one unconsumed `Event::Custom` is outstanding, so a frame render that cannot keep pace cannot accumulate a one-full-frame-per-tick backlog (each queued post renders one full frame; posting per tick only lengthened a post-stall catch-up storm).
- **The chat column is row-windowed.** The element tree used to contain every row of the scrollback window, and FTXUI walks the whole tree every frame — requirement (word wrap), `SetBox`, and cell composition are each O(transcript), ~5 ms/frame at 1200 rows even with the ftxui overlay's write-side patches. `ChatView::Render` now builds only the rows whose content-coordinate span intersects the viewport (plus force-includes: the row cursor's target, a just-toggled row), eliding the rest into fixed-height fillers, so the walk is O(viewport) — measured ~0.3 ms/frame, flat in transcript size. Each row's span is measured from its `RowBoxSpy` boxes converted to content coordinates via `ScrollState` (one frame stale by construction — the same convergence every `ScrollState` read accepts; rows outside the last tree keep their stored span, which content coordinates survive). The pure seam — span list + visible range → window + filler sizes — is `SelectRowWindow` (`chat_model.hpp`), unit-tested; the elided geometry reproduces the full tree's content height exactly, so every scroll offset and the vscroll indicator behave identically. Windowing self-disables per frame whenever a prerequisite is unmet (no measured viewport, any row never laid out, a collapse-epoch change) and the full-assembly path runs instead — it is also what (re-)measures, so windowing converges back on its own. `MINIMAL_CHAT_VIRTUALIZATION=0` in the client's environment restores full assembly (the same convention as `MINIMAL_FTXUI_DIFF`).
- A chat-surface plugin's `OnEvent`/`Render` and status-segment / panel / start-view `Render` are guarded: a THROW shows an error line in the pane (there is no core chat view to fall back to), or hides the segment/view for the frame and disables it after three consecutive throws -- never process death. BLOCKING is a documented contract, not enforced (no dispatcher thread).
- **Refresh bookkeeping.** `transcript_version` means "re-render"; `fetch_generation` means "the server persisted rows the window does not hold" (a tool round finished, the turn completed, a resync, a rewind, a compaction). The refresh state machine keys on the generation and marks a success as covering the generation it was SUBMITTED at, so a trigger that lands while a fetch is in flight earns its own fetch; a live tool marker keeps its row's final state until the persisted row replaces it.
- `AppState`: the ordered tabs (each a unit and the member it shows), the session SLOTS behind them, the member index and the focused tab -- see *Units, members and slots* below; it demultiplexes each stream's `ServerEvent`s into its slot's own `SessionState` (`DispatchToSlot`) and owns the outbound senders (`SendOnStream`), the async RPC lanes (interactive / bulk) and the stream closer.
- `SessionClient`: the channel, the unary RPCs (every one deadline-bounded) and one bidi `Stream` per open session.
- The TUI's modal layer (`view/modal_stack.hpp`, its order and flags) and the client-side /-commands (`command_router.hpp`, listing and behavior in one table) are owned by `RunTui` (`tui_app.cpp`).

FTXUI's `Component` is already the composition primitive — core UI does not need a parallel `View` abstraction. Plugin-contributed views are the one exception.

Layout: `src/client/app.cpp` is `main`; `headless.cpp` the `minimal run` path; `sessions_command.cpp` `minimal sessions` and `minimal group`; `tui_app.cpp` builds the TUI; `view/frame_renderer.*` assembles the frame and `view/tab_ui.*` runs the per-frame maintenance; `src/client/view/status_bar.*` (the bar's composition); `src/client/session_client.*`. The views themselves are bundled client plugins under `plugins/client/` (chat-view, prompt-editor, tab-bar, session-view, tools-panel, …), built on the SDK in `src/client/plugins/include/minimal/client/sdk/`.

### Tab states and attention

Every state is derived client-side from events already on the wire — no server work:

| State | Derived from | Indicator |
|---|---|---|
| Idle | `MessageStopEvent`, nothing pending | dim |
| Thinking | `MessageStartEvent` / `TextDeltaEvent` | spinner (focused tab only) |
| Working | `ToolExecutionEvent{started:true}` | spinner |
| **Waiting** | `PermissionRequest`/`ConfirmationRequest` pending | `!` in `theme.attention` |
| Done | a member's task over | ✓ (a member's row) |
| Error | `ErrorEvent` | `theme.error` |

**Units, members and slots** (`src/client/unit_index.{hpp,cpp}`, `AppState`). A tab is `{unit, shown member}`; the unit's members come from the **member index** (`UnitIndex`), fed by the `SessionLaunchedEvent` / `SessionLaunchEndedEvent` the unit's streams carry (a launch is announced on every owning ancestor's stream, so the root's stream alone hears the whole tree), by the unit's `WatchSessions` status stream (what an unattached member is doing and that it waits on the user; one watch per unit top or group, started when the unit has members) and by listings (a unit or group whose tab opens lists its members once, live and ended alike -- the `kUnitListingMaxMembers` most recently active, the unit's top (or the member picked) always, and none whose launcher the cap cut off: an ended member is a member -- shown, stepped to, opened as its stored transcript). The index is bounded (`kUnitIndexCapacity`; an ended member is evicted first): the LIVE set is small by the server's run limits, and older history is ListSessions' to page (the tree does). A watch snapshot updates its scope's rows unless it was truncated: a member it leaves out is not live any more (ended, or before this server started) and is marked so, never dropped -- a removal is its own status. An owned run is a member, never a tab of its own; a run that is not owned (a `minimal run` the session's bash started) is not announced as one -- listed under its launcher it is a `run` row, never counted as the unit's work.

A **session slot** is one session this client may hold a stream to, whichever tabs show it (a popped-out member and its unit's tab share one: one stream, one `SessionState`); the per-session UI caches (chat pane, prompt modals, refresh state) are keyed by its **view id**. A slot holds its stream while a reason does -- a tab's root or shown member, a connect or backlog in flight, a question waiting on the user (the watch says WAITING: the member is attached, the prompt replays into its slot and the tab carries the `!`) -- and lets it go `kSlotDetachGrace` (30 s) after the last reason went (`SweepSlots`, from the maintenance pass; a reason that returns first keeps it); a closed tab's slots go at once. A member shown while live is attached (`Attach`); a stored one shows its transcript (scrollback reads the store) and a message sent there resumes it in place; an attach the server refuses degrades to that stored view. Each slot's stream dispatches into that slot's own state, so a detached stream's last events never reach a newer slot of the same session.

**Verbs** (core; `SelectMember`, `PopOut`, `StopMember` and `TerminateMember` reach plugins through `HostActions`): select a member (the chat swaps; never blocks -- the attach runs on the RPC worker), pop a member out into its own tab right after its unit's (sharing the slot), open a run group (its members from one listing, the newest live one shown). Opening a session (the picker, `--resume`) opens its unit: a tab already holding it shows it there; a run group's member opens in the group's tab; a run under a live unit top in the top's tab, shown there; anything else rooted at itself. **No focus steal**: a launch only adds a member. The one exception is **follow** (`tree.follow`, on by default): a blocking run (`focus`) is shown when the user is looking at its launcher -- the focused tab shows it -- and the prompt is empty (`ApplyFollows`, on the UI thread, which owns the editor).

**The member tree** (session-view's `unit.tree` side view and `unit.find` finder, on the list widget; plugins/client/session-view/README.md). Core holds the LIVE set and the plugin pages the HISTORY: `TabActivity` carries the unit (`unit_id`, `unit_members` -- the member index's rows as `MemberRow` reads them, the slot's own stream outranking the index) and the tree lists the store per node (`ListSessions` `children_of`, a group's `group_id`; flat by `root_session_id` once filtered), each node's live rows first (a bounded live-state query) and ranked waiting > running > idle > finished, then the stored ones by cursor; the live set overlays each row and, moving, refetches what is shown. A branch with something live under it is open by default (`ListRow::open_by_default`), a finished one folded, the user's fold remembered per unit. Its verbs are core's (`HostActions::SelectMember`, `PopOut`, `StopMember`, `TerminateMember`): a member the TUI holds no stream to is attached for an interrupt or an end (`AppState::StopMember` queues it behind the attach), and an ended one becomes its slot's stored view, resumed by a message. It opens on its own at a unit's second session (`Observer::OnUnitMembers`).

**Navigation** (`member.*`, `jump.*`; keybinding_dispatch.cpp over the pure `MemberMoveTarget` / `NextMemberWhere`): up to the launcher, down to the first child, to the root, sibling steps (a convenience), and the jumps -- the next member waiting on the user, the next failed one -- which cross every tab and show the member there. None sits on `alt+←/→` or `alt+b/f` (the prompt's word motion on macOS). Tab keys (`tab.next`/`previous`, `tab.goto.N`) move between units.

**Approvals across a unit.** A tab answers the questions of every member of its unit (`TabMaintenance::MaintainModals` over `AppState::UnitPrompts`): a member that waits is attached for it (the watch's WAITING, above), its question replays into its slot, and the tab gathers every attached member's -- each session's FIFO, merged oldest first by a process-wide arrival sequence (`PendingPrompts::Entry::arrival`). One modal at a time, the oldest question first, never stealing the chat: the user answers from wherever they are in the unit. Few, meaningful approvals is the design goal -- prompting often pushes people to bypass, not to review -- so:
- **Marked.** `PromptView::origin` says who asks: the session, its path in the unit (root first, `MemberPathOf`) and `elsewhere` (not the member the chat shows). A renderer must mark another member's question so it is never read as the shown session's own -- the bundled consent modals and ask-view lead with a `⤷ from <preset> › "<title>"` badge on the tool color (`ToolBadgeStyle`: the theme's `on_tool` text) and its place (`in <root> › …`).
- **Batched.** Several permissions waiting at once are ONE `permission_batch` prompt, never N modals in a row: each item allowed or denied on its own or all at once, each with its own "allow for this run" toggle; an item that needs more (deny with a message, deny and stop, its whole preview) is opened in its own `permission` prompt, as the list has no text field (the prompt editor stays the one text input). Items are keyed `session/request` (`UnitPrompt::key`): a request id is only unique within its session. The list stands while every waiting permission is one it holds and nothing it held went except through it (answered, or opened); a new request or one answered elsewhere rebuilds it. A rebuild of a list the user was answering in (shown, a key taken) comes up at once (the payload's `engaged`), and the bundled list carries the old one's state into it -- armed on the item its cursor was on, typing rule kept: a key meant for the list is neither spent re-arming it nor held back for a reveal. If that item went, or the old list was never armed, it starts unarmed. An opened item stays open across a rebuild until it is answered; the new list asks the rest. A prompt the user has worked in is not rebuilt only to name its asker, and a list no renderer could draw denies each item once. A confirmation or a plugin prompt is its own modal, in turn. A fault or a dismissal denies every item not answered yet.
- **One approval per run.** A grant ticked for a session unit's member is the unit's (§ *Consent scoping*), so the same ask in a sibling does not come back. A run group's tab gathers several units -- each member tops its own -- and a grant there covers the member it was given in and the sessions under it, not the group's other members.
- **Order.** The oldest question leads. Permissions waiting together are one list, shown when the oldest question is one of them: a newer permission rides in it ahead of an older confirmation behind it, rather than one modal per permission in arrival order.
- Per tab, not per shown session (`UnitPromptUi`): showing another tab and back keeps a half-answered list or a half-typed deny message. Showing another member re-marks its questions (`PromptOrigin::elsewhere`), and a marking change rebuilds them.

The shown member's place reaches the other surfaces the same way: `ChatFrame::breadcrumb` (chat-view's row above the chat, while the chat shows a member other than the root) and `TabStatus::member_path` / `unit_counts` (session-status's `{member}` and `{members}`).

**Rendering is deliberately minimal** (the bundled `tab-bar` plugin; the bar is an optional client slot): the unit's name (truncated), `› member` when the chat shows a member other than the root, `+N` for its sessions besides the root (a group's: all its members), plus the active-tab highlight, with the shown member's state carried by **color**, which costs zero width. The one exception to color-only encoding is `Waiting` -- any member of the unit waiting on the user -- which gets a literal `!`: it is the single state demanding human action and must not depend on color alone (colorblind users, low-contrast terminals). Richer detail lives where there is room: the status bar for the shown session, the running-tools panel for cross-session detail. The tab bar's job is identity and attention, nothing more.

**Unit lifecycle**: closing a tab DETACHES its streams -- the sessions keep running server-side (`/sessions` reattaches). With work in flight in the unit it asks first: a session unit offers detach / stop all (`EndSession{TERMINATE}` on the ROOT; the server cascades it over the runs it owns) / cancel, a run group detach / cancel -- its members are other processes' runs, never this tab's to stop; a popped-out member's tab drops only its own reasons, without asking. Quit asks close anyway / detach / cancel over every tab, with the same per-unit rule for what "close anyway" ends. Finished members stay (✓) in their unit and stay ordinary sessions: a person's turns and commands run there. There is no read-only transcript tab. **Tab-bar overflow**: when every tab's cell doesn't fit the terminal width, `RenderTabBar` shows a contiguous window of tabs around the focused one and a `«N` / `N»` count on whichever side has tabs hidden — the focused tab is never scrolled out of view, and a marker's reserved width is reclaimed the instant its side reaches the end of the tab list (`ComputeTabBarWindow`, `plugins/client/tab-bar/tab_bar.{hpp,cpp}`, unit-tested).

### Running-tools panel

Cross-session (that is what distinguishes it from chat): command summary, agent/session, status, started-at, live stdout. A bundled client plugin (`tools-panel`, the `tools.panel` view) over `HostUi::Activity` (EXTENSIBILITY.md §4.2).

- `ToolExecutionEvent` carries `summary` and `started_at_unix_ms`.
- `ToolOutputDeltaEvent{tool_use_id, chunk}` carries live output, produced via `ToolContext::emit_output`.
- **Bounded at both ends**: the client keeps a capped live buffer per tool and the bundled `tools-panel` shows its last `output_lines` (default 100); the server coalesces on a ~100 ms timer and sends **only the tail that fits**, so a 50 MB `make` neither floods gRPC nor competes with turn traffic.
- The live view is **lossy by design** — a tail, answering "is this progressing?". The authoritative record is the capped, persisted `ToolResultBlock`. Two artifacts, two jobs.

With parallel tool dispatch (width 4 by default) the multi-row case is the common one, not just subagents and long bash commands; rows correlate on `tool_use_id`, so interleaved events from concurrent executions of one session render correctly.

**Background bash rows** ride the same stream: a `BackgroundTaskEvent{started}` opens a row (labeled by `command`, keyed by the `tool_use_id` the event carries), output deltas arrive under that same id, and the terminal event closes it — possibly many turns after the `ToolExecutionEvent{finished}` that acked the original call. A client that keys rows by tool_use_id alone must therefore tolerate a row REOPENING after its finish event; that is the background mode, not a bug.

### Session picker

Since attached sessions are all visible as tabs, the picker is primarily a browser of **past (terminated)** sessions: filtered to the current `project_root` by default (`ctrl+a` to widen to `include_all_dirs`), the top level only (`roots_only`: subagents, and the launched runs and group members that fold under their launcher or group in their own project, are left out), showing name / message count / last-activity, a retention badge (blank for `keep`, the time left, `end` for a class-0 session, `?` for a class the settings no longer define) and `+N` children. The project's run groups come first after the "+ new session" row, one summary row each (`review-main · 22 sessions · 1 failed · partial · report.md`, led by the group's display title when it has one); `enter`/`→` unfolds a group to its members (fetched on demand, from any project, labelled with theirs), `←` folds it. `→` on a row with children opens the children view (subagents and launched runs, with their outcome). `ctrl+k` sets the retention class of a session or a whole group. A type-to-filter box matches name, session id, or `project_root`; `tab` toggles the sort between most-recently-updated and name; arrowing past the last loaded row (unfiltered) pages in more via the wire's keyset cursor (`before_updated_at`/`before_id`). Deletion is `ctrl+d`, confirmed — plain characters type into the filter instead. The first row is always a synthetic "+ new session" entry, `Enter`'s way of reaching `OpenTab` from inside the modal.

Startup opens a **sessionless tab** rather than creating a session directly (§ *TUI layout*, "Client state model") — the picker is opened on demand (`ctrl+o` or `/sessions`), not automatically: the common case is "start working," and paying a modal (plus a round trip just to check whether one is needed) on every cold start regardless was pure friction. The no-session-until-first-message property is what the sessionless tab was built to guarantee in the first place; there is no longer a distinct "create a session directly" path to describe.

### Message-kind rendering

A client-side presentational categorization, broader than the wire `Role` enum (which stays `User`/`Assistant`):

| Kind | Source | Treatment |
|---|---|---|
| User | `Message{role: User}` text | Markdown through the engine, like the assistant's, with typed line breaks kept; the raw text is what rewind, editing and history read. Labelled `you`, or `task from <sender>` when another session's model sent it (`StoredMessage.sent_by_session_id`: a child's task, at its start and each continue), shown without the budget line the harness appended for the model |
| Signal | `Message{role: User}` of one text block in the signal router's frame (`<signal source="…" …>`, `common/signal_frame.hpp` writes and parses it): a schedule firing, another session's message, an MCP channel event | A labelled notice, not `you` -- nobody at this prompt typed it: `↯ <source> · <signal>` (a session message has no signal name: `↯ sessions`) bold in the system colour, the frame's attributes muted beside it (a session message's `from` named as a task's sender is, else a short id), and the unescaped body as markdown under it. The rewind picker and echo retirement pass over it. A frame that does not parse stays a User row |
| Agent | `Message{role: Assistant}` text | `MarkdownRenderer` / `StreamingMarkdownView`, labeled `agent (model)` from the message's persisted attribution (`StoredMessage.agent_preset`/`model`) |
| Switch | synthetic, between assistant messages | A muted rule (`── agent build → plan · model a/x → b/y ──`) before the first assistant message whose agent or model differs from the previous one's — `/agent`, `/model` and per-turn overrides all surface where they took effect. Unknown attribution never draws one |
| Thinking | `ThinkingBlock` | `Collapsible`, dimmed, collapsed by default |
| Tool activity | `ToolExecutionEvent`, `ToolUseBlock`/`ToolResultBlock` | `Collapsible` one-line status. A result row tries a renderer for that tool name, then one for its display-payload kind (`diff`, `file`, `process`, `markdown`), then this default |
| System/harness | `ErrorEvent`, subagent-completion injections | Muted, distinctly prefixed — separates "the harness told you something" from "the model said something". Command results are **not** in this row: they surface as views/status lines and never as chat messages (§ `/-command system`) |

### Customization surface

Three tiers:

1. **Config** — no code: `themes/*.json` (now with namespaced plugin sections — `git_plugin.branch` — merged after core roles so a plugin can never shadow one); **`keybindings.json`** (not optional: terminals disagree on what they can even *encode* — `Shift+Enter` is indistinguishable from `Enter` without the kitty keyboard protocol / CSI-u — so remapping must be user config; default newline-in-prompt is the more portable `Alt+Enter`); a status bar composed from what its segments place (every one a plugin's — the usual ones are the bundled `session-status`), core owning only the layout and `ui.json`'s `status_segments` overriding by id; layout ratios and collapse/timestamp toggles.
2. **Server plugins extend UI *content* without touching UI code** — a plugin command appears in `/`-autocomplete via `ListCommands`, and its results surface as a view or status line, never as a chat message (§ `/-command system`); a plugin tool appears in chat and the tools panel automatically.
3. **Client plugins** for all presentation — additive views, renderers and status segments, and exclusive slots for the chat surface, markdown engine, prompt editor, widget kit, tab bar and notice line (EXTENSIBILITY.md §4); for anything beyond (frame, state, tab model, transport), **write a different frontend** against `SessionService` — language-agnostic, process-isolated. This is also why @-mention resolution lives server-side: every frontend inherits it.

## @-mention file references

Typing `@` triggers path autocomplete; selecting inserts `@<relative-path>`.

- **Suggestion** goes through the `SuggestPaths` RPC (debounced ~100–150 ms), resolved by the server's `MentionResolver` so the strategy is pluggable and every frontend inherits it. `PrefixMentionResolver` is the core default: case-sensitive prefix match listing exactly one directory, directories suffixed `/`, dotfiles invisible unless the typed fragment starts with `.`. Suggestions answer from the live session's `project_root`, or from the stored row when the session has terminated — the same rule `GetMessages` follows — and an unknown session is `NOT_FOUND`, never an empty list that reads like "no matches here". A tab that has not sent its first message yet owns no session row (tabs are sessionless until then), so its request scopes to `project_root` directly instead of `session_id` — the root its first session would be created with; the two fields are mutually exclusive, and an unknown root is `NOT_FOUND` under the same rule.
- **Expansion is server-side and produces blocks, not a rewritten message.** On receiving a `UserChatTurn` for a top-level session (not a seeded turn: a child's task is model-generated prose — expanding `@` in it would misfire on emails), the server scans for `@<path>` tokens — `@` at the start of the text or after whitespace, running to the next whitespace; a bare `@` is not a token — and returns one `User` message whose first `TextBlock` is the original text **verbatim** plus one framed block per resolved mention: `<file path="...">…</file>`, or `<file-tree path="...">…</file-tree>` for a directory. **Blocks in one message, not one message per file** — a multi-block `User` message is native on both wire formats (the OpenAI provider concatenates them into one content string, which is harmless because the framing is self-delimiting), whereas consecutive `User` messages would be refused by the Anthropic Messages API's role alternation. Resolution reuses `path_confinement::confine` + `file_access::read_window` from the Read tool.
- **Capping is per file, never a split.** A file mention inlines the first window (1000 lines, 2000 chars/line) with a visible truncation note pointing at the read tool; directory listings are depth- and entry-bounded. Splitting one file across blocks would hand the model fragments it cannot reassemble; the window plus `read` is the whole contract. No dedup — a mention means "read this now", so re-mentioning picks up edits.
- **Tree listings are project-root-relative, with the note inline.** The `path` attribute carries the reference as typed, but the listing lines are prefixed with the mentioned directory's project-relative path (`@src` lists `src/util/helper.cpp`, not `util/helper.cpp`), because read/write/edit resolve against `project_root` — a listing line is a literal tool argument, not a path the model must re-anchor. The frame's first line states this (`[paths are relative to the project root -- use them as-is]`), so the frame is self-describing even though the attribute and the lines deliberately disagree for a nested mention.
- **Not** `PermissionChecker`-gated: the human explicitly asked for that content, exactly as if they had pasted it. Paths that resolve outside `project_root` are still left verbatim (a mention never inlines what the read tool would gate), and paths the filesystem cannot safely resolve fail closed. An unresolvable mention (typo, binary, non-regular file) produces no block and its token stays verbatim: the model sees the reference and can say it does not exist. There is no error channel and no partial failure.
- **Client-side**: a hand-rolled inline suggestion list in the prompt editor. `Dropdown` exists but is a click-to-open selector; type-ahead completion reads better inline.

## Non-interactive client (`minimal run`)

A second, headless client against the same `SessionService` — a mode of its own (`minimal run`), not a TUI flag. It ships in v1 for three reasons: `PermissionRunMode::AllowOnly` was designed precisely for it (without a headless consumer that mode has no user and no test); it is the smallest real client, so it is what proves the proto is a genuine boundary rather than a TUI-shaped hole; and `--output-format jsonl` is nearly free given the event stream is already structured.

Session management lives beside it: `--parent`/`--no-parent` and the `MINIMAL_*` environment link a run to its launcher, `--group` creates or joins a run group, `--retention` picks the class, and `minimal sessions …` / `minimal group …` (`sessions_command.cpp`) list, inspect, retune, prune and delete stored sessions and groups -- through core RPCs only (a listing pages, `show` adds the children), since the server is the store's only writer. A delete that would take launched runs or a group's members says how many and wants `--yes`. `--list-sessions` is gone (`minimal sessions list`). `group create` and `group rename` print exactly `<ulid> <public-name>` (`--json`: `{"id","name","project","title"}`), a contract scripts parse. `group title` (or `group create --title`) sets the display title lists show instead of the name, which it leaves alone; the `--json` of `create` and `rename` carries `title`. `group create --plugin-option PLUGIN.KEY=VALUE` and `group options GROUP [PLUGIN.KEY=VALUE]... [--unset PLUGIN.KEY]...` set the plugin options every member's run inherits (parsed by the same `AddPluginOption` as `minimal run --plugin-option`); `group show` lists them.

Scope: one turn in; `text` or `jsonl` out; `AllowOnly` by default with an explicit `--dangerously-bypass`; exit code derived from `stop_reason`/`ErrorEvent`. No tabs, themes, or Markdown rendering.

```
minimal run [--server TARGET] [--agent PRESET] [--model PROVIDER/MODEL]
            [--resume SESSION_ID] [--output-format text|jsonl|result]
            [--dangerously-bypass] ... PROMPT | - | --prompt-file PATH | -- TEXT
```

**The command line is split by mode** (`client/cli_args.{hpp,cpp}`): bare `minimal` is the TUI, `minimal run` one headless run, `minimal watch` an observer, and `sessions`/`group`/`plugin`/`status-bar` the subcommands. The flags both the TUI and a run take -- `--server`, `--no-autospawn`, `--allow-version-mismatch`, `--workdir`, `--agent`, `--model`, `--resume` -- go before the mode word or after it; the flags that only shape a run (`--prompt-file`, `--output-format`, `--max-steps`, `--plugin-option`, `--retention`, `--group`, `--parent`/`--no-parent`, `--signals`, `--dangerously-bypass`) on the TUI's line are refused by name (``--max-steps belongs to `minimal run` ``, exit 64) rather than ignored. Run's prompt is its one positional: `-` is stdin, a leading `/` a command, and after `--` the prompt is text whatever it starts with. Each mode has its own `--help`; `minimal --help` is the overview. The mode split replaced a prompt flag whose presence alone turned the same line headless -- so a run-only flag beside a TUI launch did nothing without a word.

`--server` defaults to `unix://<data dir>/server.sock` and accepts **either a bare socket path or a full gRPC target** — `minimal-server --listen` takes a path, and two halves of the same pairing that disagree is a trap rather than a preference (`--server /tmp/x.sock` produced a gRPC resolver error naming neither flag). A value containing `://`, or shaped like `host:port`, is passed through untouched.

**Auto-spawn** (`client/server_spawn.{hpp,cpp}`): when nothing is listening on a **unix-socket** target, the client starts a server itself — `--no-autospawn` restores the "cannot reach" error, and a non-unix target never spawns (a remote server is outside the local-only trust model and is the user's to start). Binary resolution: `$MINIMAL_SERVER_BIN`, then the client's own directory (installed layout), then the build-tree layout. The spawn is a double-fork + `setsid` — the server is a peer of one started by hand, not a managed child, so its diagnostics go to `<data dir>/server-spawn.log` and its lifetime belongs to the same reaper policy as any other server's: a session the client leaves behind (a headless run's, a TUI quit's) stays resumable for `sessions.detached_idle_ttl_seconds` (default 30 min), and the idle exit fires once nothing is left (§ Session lifetime). Concurrent clients spawn one server: the spawn is serialized on an flock of `<socket>.spawn.lock`, and a client that waited re-probes before spawning (unserialized, the second server died on `plugins.db`'s lock and its client reported a failed start). An exiting server holds the same lock until its process is gone, and a client its closing gate turned away waits on it, then reaches or starts the next server the same way (§ Session lifetime, "Server lifetime"). Readiness is probed with a raw `connect()` to the socket first and a gRPC handshake only once it accepts: gRPC alone cannot tell a missing socket from a slow one and retries until its deadline, which every cold start used to wait out (twice with a stale socket file). A socket left by a *crashed* server refuses the connect, so the client spawns at once, and `rpc::Server`'s connect-probe (`SocketIsDead`) cleans it before binding. The spawn-lock wait and the spawn poll share one startup budget. The double fork hides the server's pid and exit status, so the server holds the write end of a liveness pipe (`--spawn-status-fd`): its exit is an EOF, and the client reports the FATAL lines of the spawn log at once instead of after the probe timeout (~25 s, covering config load, plugin load and the sanity check). A server that *hangs* before listening is bounded by the server itself: `startup::StartupDeadline` (60 s, `startup::kStartupDeadline`) writes a FATAL line and `_exit`s, because a stuck pre-listen server is invisible to the idle reaper and would otherwise hold `plugins.db`'s lock, locking out every later start. A spawned server is held by "awaiting first client" until its spawner's first call, so it cannot exit before the client that started it connects. The E2E tests run the real lifecycle against the real binary: spawn, serve, back-to-back reuse within the grace, idle self-exit, and the handover from a server exiting mid-connect to a freshly spawned one.

**Build handshake.** A server reaped only on idle outlives the rebuilds in between. A client that finds one already listening would otherwise speak a protocol neither side was compiled against. So every connect (`ConnectOrReport`, behind the TUI, `minimal run`, `minimal watch`, `minimal sessions` and `minimal group`) calls `GetServerInfo` first and compares `abi_tag`, the same toolchain + git-revision tag the plugin loaders use to refuse a stale `.so`. It doesn't compare the release version: the stale server that actually happens is the one left over from a rebuild at the same release. A mismatch refuses, naming both builds and the server's pid. `--allow-version-mismatch` connects anyway, after printing the same diagnostic. A server older than the RPC answers `UNIMPLEMENTED`, which proves it is stale. The plugin CLI's running-server path (`minimal plugin set …`) treats a mismatch like no server and edits the file directly, so the next server start reads the change.

`--resume SESSION_ID` continues a stored session instead of creating one — the headless expression of `CreateSessionRequest.session_id` (§ *Session storage*, "Resume"). The resumed session keeps its stored `project_root` and the preset and model it last ran; `--agent`/`--model` replace those durably (the way back into a session whose preset was deleted), and the run-mode default (`AllowOnly`) applies to the resumed turn exactly as to a fresh one. On the TUI's line (`minimal --resume ID`) the flag opens the session in the TUI, where `--agent`/`--model` are refused in favour of `/agent` and `/model` in the opened tab.

**`--resume` on a session another client has open attaches to it and queues the turn.** The resume is refused with `ALREADY_EXISTS` when a driver is attached or the session is busy (a TUI watching a headless run as a driver, a second `minimal run` continuing it, a run still working); failing there left a tool's `minimal run --resume ID` unable to continue a session someone merely had open. So the client attaches as a driver (`SessionClient::RunLiveTurn`) and submits its turn there with a `request_id` and `own_turn` (`UserChatTurn`): queued behind a running turn, never steered into it -- a steered message has no start or end of its own to report. `OwnTurnScope` then picks the run's events out of the shared stream: its `TurnQueuedEvent` by request id (the text cannot tell two clients' identical prompts apart; ids carry the pid and a random tag, since two processes' counters would collide), its turn from the `TurnStartedEvent` naming that id to the `TurnCompletedEvent` after it, the server's wake turns its own detached work brings (a background task or owned run its turns started has ended since the last turn started, and the rewake after such a wake turn failed) and the settle, and a refusal (`ErrorEvent.request_id`), a withdrawal by another client (`TurnCanceledEvent`, exit 4) or the session's end. A gap in the stream (an overflow resync) before the run's turn ended ends the run with an error (exit 69, the outcome is in the transcript): the edges it may hold -- the run's acceptance, start, end -- cannot be told apart, and guessing would either take another client's turn for the run's or wait on an edge that is gone. After the turn ended, a wake turn the notice says is running (`ResyncRequiredEvent.running_turn_id` 0) is taken as the run's when its own work was still out or owed a wake -- a guess, since what woke it went by in the gap -- and the settle ends the run as usual. Output, the exit code and `--output-format result` are that turn's; another client's turns, prompts and errors are not the run's and are never answered by it (its own turn's prompts get the usual headless answers). Ctrl-C withdraws or cancels the run's turn -- queued (`CancelQueuedTurn`, sent once the turn's id is known), or running (`CancelTurn` naming it, so a cancel crossing the turn's end never reaches the next client's) -- waits for that, and *detaches*: the session is the other client's to end; a cancel before the turn went out sends none. Options: `--agent`/`--model` are applied before the turn with the core `SetAgentPreset`/`SetModel` events, each awaited (they land at the turn boundary, so a busy session's switch waits for its running turn; a refused one fails the run before the turn is sent, exit 69); `--group` joins a session in no group (`UpdateGroup`, as `minimal group add`); `--max-steps`, `--signals`, `--plugin-option`, `--dangerously-bypass` (the run mode is the open client's) and a `/command` only take effect where the run starts the session, and are refused, exit 64 -- never dropped. Two concurrent resumes of one live session both attach and run in queue order. With only observers attached a finished run is released and resumed as usual.

**`minimal watch SESSION_ID`** is the headless observer (`SessionClient::Observe`): text or jsonl per `--output-format` (text's notes go to stderr: a join mid-turn, read off the resync's `turn_in_flight`; on a follow, the turns the resumed instance finished before the stream joined it, read off the "resumed" resync's `turns_completed` -- a watcher far behind on its stream follows late, and a quick turn's words never reach it -- never on a first join, where every earlier turn is the session's history; and each run launched under the session, by the id to watch it with), nothing sent, no prompt answered, following the session through a resume elsewhere, ending at the session's end (exit 0) or on Ctrl-C, which detaches. The TUI opens a session it did not start the same way: a tab on a live session, from the picker or `--resume`, attaches as an observer (`AppState::AttachTab`), as does a member under a unit top it does not drive, and shows `watching`; its first write -- anything but an attach or a detach -- goes out behind an `Attach{DRIVER}` on the same stream (`Stream::Send`). A fork, a tab it created or resumed, and the runs under a session it drives attach as drivers.

**Looking at a run from a shell** takes two commands: `minimal watch SESSION_ID` for what it does from now on, and session-export's partial export for what it has done -- `minimal plugin call session-export export '{"session_id": "…", "format": "text", "tools": "brief", "last": 50}'`, the newest 50 messages alone, read from the server, one line per tool call.

**Argument parsing rules, because the failure mode was silence** (`client/cli_args.{hpp,cpp}`): a value-taking flag never accepts a flag-shaped value — write `--flag=value` when the value legitimately starts with `-` — and an unrecognised argument is an error rather than being dropped. Both matter together: the prompt flag of the time, given before `--server unix:///x "do the thing"`, used to send the model the prompt `"--server"`, discard the target and the real prompt, and then report that it could not reach the *default* socket.

Exit codes are interface, because a script piping `minimal run` has to tell "the model finished" from "it was cut off" from "the call failed": `0` ok, `2` truncated (`max_tokens`/`stop_sequence`, or the turn hit its `steps`/`--max-steps` budget), `3` an `ErrorEvent` -- a model or provider error, a refusal, or a `/command` that failed or does not exist, `4` cancelled -- an interrupt, or a `/command` declined (no one is there to confirm it: a run answers a confirmation with the asker's safe option, the first option under `--dangerously-bypass`), `5` paused, `6` no structured result (`--output-format result`: the turn ended without a tool's `turn_result`), `7` failed (a tool's `turn_failure`, e.g. a node's `report_failure`; the reason on stderr, or in band as `failure` in jsonl), `8` stopped by a plugin (`STOP_REASON_GUARDED`: a round gate refused the next request, e.g. a budget reached, a stream guard cut a looping response off, or a round guard stopped a turn repeating the same tool calls; the reason on stderr, then the plugin's stable stop code on a line of its own, `[stopped <plugin>.<code>]` (`[stopped <plugin>]` when it gave none) -- jsonl: `stop_code` on the `error` and `turn_completed` lines; `agent/stop_code.hpp`), `64` usage, `65` prompt rejected (`STOP_REASON_REJECTED`: a `core.user_prompt_submit` hook or a plugin turn gate, e.g. a node's input contract), `69` no reachable server, `70` internal error.

**SIGINT/SIGTERM during a turn cancel through the protocol, not by dying.** The handler does only async-signal-safe work (set a flag, write one byte to a self-pipe); a watcher thread turns that into a `CancelTurn` ClientEvent on the live stream — the same path § *Cancellation* describes — and the process exits `4` once the server reports `turn_completed` with `StopReason::Cancelled`. The signal handlers are installed only while a turn is in flight: before the turn exists there is nothing to abandon, and after it ends a late signal should kill, not defer. A second signal after the cancel was issued restores the default disposition rather than waiting out a wedged server.

**Attaching to owned runs is a client protocol obligation, not a TUI behavior.** Any conforming client must attach on a `SessionLaunchedEvent` with `owned` set — one with nobody attached ends up collected by the initial-attach guard once its task is done, its output lost to the client. Every owned run below a session -- a child's children included, at any depth -- is announced on that session's own stream (the server tells every live session above a run in its unit), so `minimal run` attaches them all from its one stream: one thread per owned task, until its task's turn completes; a run that is not owned has a client of its own. In jsonl the launch lines come from the root's stream only (a child stream's copies are skipped). Attaching is expressible without submitting work through a dedicated no-op `Attach` `ClientEvent` payload (the stream is named by its first event, and before `Attach` existed every payload did something). The headless client merges child output into its stream, or discards it under `--output-format text`.

**A `minimal run` lasts until the session is idle.** A turn that started detached work -- bash `detach: true`, a non-blocking subagent -- ends while that work runs, and each result wakes the session for a turn of its own (`background_wake`). Ending the run with the first turn returned exit 0 and nothing while the real work went on unobserved (a review-lead's review-node launches). So once the stream has shown detached work start (`BackgroundTaskEvent`, an owned `SessionLaunchedEvent`), the client keeps reading past a turn's end (`RunTurn`'s `until_idle`, and `RunCommand`'s for a prompt command's submitted turn) until the server sends `SessionIdleEvent`. The server decides because only it sees every way work ends: the registry's sweep emits the event to an attached session that is settled -- no turn running or queued, no live background task or owned run, no staged result or steering text the worker would wake for (`Session::settled`) -- at the first sweep that finds it so: a task stages its result before its live count drops, so no settled read falls between the two. It is sent once per settle and re-armed when the session is busy again. A client-side guess (counting starts and ends, waiting a fixed settle time) hung on ends the stream never saw and left early when a provider was slow to start the woken turn. Output is every turn of the run's; the exit code and `--output-format result` are its last turn's: an error in an earlier turn (a wake turn whose provider call failed, then a rewake that answered) does not fail a run whose last turn succeeded, and `result` mode prints a result an earlier turn submitted even when the run then failed (exit 3). With `background_wake` off the run ends once the tasks have, without a wake turn. A run that started no detached work ends with its turn, as before. The session is the run's, but another client may join it while the run waits (a `minimal run --resume`, which attaches): the run reads its own stream through the same `OwnTurnScope` as an attached run, as the session's owner (`kOwner`) -- its turn by request id (a `/command`'s turn by the command's, which the server echoes on the turn's `TurnQueuedEvent`), any wake turn (id 0) but one another client's work brought -- its own detached work's (a background task or owned run its turns started has ended), the rewake after such a wake turn failed, a signal it subscribed to; another turn starting in between takes the staged results with it -- and what happens outside any turn; never another client's turn, prompt or error. A gap that may hold its turn's end ends it with exit 69, as on the attached path. Its output and exit code are its own turns'. In text mode each turn starts on a line of its own. SIGINT/SIGTERM cancel the running turn and end the session (`EndSession{TERMINATE}` -- a bare stream close only detaches it), killing what it still runs (SIGTERM first); the exit is 4. A `/command` run is wired the same way: `RunCommand` publishes the same handle, so a signal cancels the command's submitted turn and ends the session in whichever phase it lands.

## Agent loop — `src/server/agent/agent_loop.{hpp,cpp}`

Core, and the thing every other component in this document plugs into. Runs on the session worker thread (see Concurrency model), one turn at a time.

```
RunTurn(session, seed_message):
  flush queued completions              # TURN START: injections precede the seed and
                                        #   the first provider call -- a completion that
                                        #   landed while idle must not miss this turn
  append + persist seed_message
  loop:
    if next round is a bounded turn's last:  # once; see "last round reports" below
      wait for the background tasks this turn started; flush their results
    if cancelled: break
    if auto_compact && context_occupancy > trigger: compact()   # occupancy = last response's input + cache read/creation + output
                                        # (the status bar shows it without output);
                                        # trigger resolved per session — §Context compaction
    request = BuildChatRequest(session)
    response = provider.StreamComplete(request, sink)    # sink emits StreamEvents; false => cancel
      on LlmError e:
        if e.is_retryable() && attempts < max: backoff; continue  # exponential,
                                        # equal jitter, polls the cancel flag
        emit ErrorEvent; break
    append + persist assistant message
    if stop_reason != tool_use: break
    gate each ToolUseBlock, in block order, on this thread   # permission decisions
                                                              #   resolve one at a time;
                                                              #   grants propagate in order
    execute: parallel-safe calls on the session pool (width-capped),
             parallel_safe()==false calls one at a time here; join
    append + persist all ToolResultBlocks in BLOCK order       # not completion order
    flush queued subagent + background-task completions    # the turn boundary; never
                                                           #   between a tool_use and its result
  observers.OnTurnCompleted(...)
```

There are three flush points and one loop: turn start (before the seed), after each tool cycle, and turn end. The turn-start flush is what makes an injection land when it should — before the flush existed there, a completion arriving while the session was *idle* missed the very next turn: the loop built its request, called the provider, and only then appended the message. When `background_wake` is on (§ Background execution), an idle session also runs the seedless `RunTurn()` whose user content is the injected messages themselves — the loop body is shared, only the seed differs, so there is still one loop implementation, not two.

`BuildChatRequest` is rebuilt **every turn**, because tool-source liveness (MCP servers) and `/agent` can both change the set mid-session:

- **system** = the starter's prefix (a subagent's `prompts/subagent.md`: the child's row keeps the prompt's name, and core reads the file when the child starts, reopens and `/reload`s; `/agent` keeps it) + the preset body and its plugin appendices (preloaded skills) + the session's context sections (below). The allowed-skill listing rides the `skill` tool's preset-scoped description, not `system`.
- **messages** = the compacted view, never the raw persisted history.
- **tools** = registered tools ∩ the tools of each `plugins:` entry (its `enabled_tools`, else every tool the plugin registers, expanded at resolve from `ToolRegistry::PermissionKeysByPlugin`), + the active tool groups of the members each tool source reads from its plugin's options (`ToolSource::MembersFor`: the `mcp` entry's `servers`, the `sdk-tools` entry's `toolsets`), + the tools a plugin implies for the preset at resolve (`PresetExtensionRegistry::AddImpliedTools`: the node plugin's `submit_result` and `report_failure` for a preset with an output schema, which cannot end its task without them), + the skills plugin's `skill` tool unless its per-preset definition withholds it, − the session's withheld tools (`LoopConfig::withheld_tools`: a child at the deepest level allowed never gets `spawn_subagent`). An implied tool is offered, not permitted: its calls go through the permission rules like any other, so a `deny` still refuses them.

**Prompt text that changes only with plugin or settings config is rendered once.** It is a context contributor's section, asked for when the session is built (creation, resume, spawn) and when its preset changes (`/agent`, `/model`, `/reload`: a section may describe the preset, as the permissions brief does), and otherwise frozen — a plugin's standing instructions, the memory index, project instructions (the *Project context* paragraph below) — never text a request path rebuilds every turn. Freezing is the point: a section re-rendered mid-session would move the start of the prompt every backend caches, and re-send the whole context uncached; a file it read that changes mid-session reaches the next session, or this one at `/reload` (§ *Config*, hot reload). Text scoped to a preset is not a contributor's: it resolves onto the preset (preloaded skill bodies as prompt appendices, the skill listing and other preset-scoped tool definitions), and changes only when `/agent`, `/model` or `/reload` replaces the preset, which drops the cached `system` and `tools` (`RequestBuilder::InvalidateSystemAndTools`).

Two requirements that are easy to miss and expensive to get wrong:

**Tool lifecycle events.** The loop brackets each `ToolExecutor::run` with a `ToolLifecycleEvent` (started, then finished-with-`is_error`), surfaced as `ToolExecutionEvent`. The finish is emitted even when the tool failed: a client that showed a tool as started must always see it finish, or its running-tools panel accumulates entries that never clear. It deliberately carries **no summary line** — producing one means calling `Tool::Disclose()`, which for bash resolves `argv[0]` against the session `PATH`. That is worth paying when a human is about to be asked a question, not on every call of an already-allowed tool; rendering from `tool_name` + `input` is the client's job.

**Project context — AGENTS.md / CLAUDE.md** (the bundled `project-context` plugin: a context contributor at priority 0, ahead of signal-channel instructions at 50 and plugins at the default 100; config in `plugins.d/project-context.json`). The session's system prompt carries the instructions from the first of its `files` (default `AGENTS.md`, `CLAUDE.md`) found in the session's `project_root`, framed like every context section: `<context-section title="Project instructions" source="AGENTS.md">` … `</context-section>`. Core owns the frame (`llm::RenderContextSection`), and uses it for every block that is not the preset's own body: context sections, core's signal-channel instructions (capped like a section) and preset prompt appendices such as preloaded skills, each with its SKILL.md as source; a supplier gives only the title, body and source. The frame exists because the boundary was otherwise a guess: the file's own `##` headings made the sections after it read as more of the file, and chat templates that splice the system prompt into the user's turn (Mistral's) ran its tail straight into the user's words. A body can neither close its frame early nor forge one: every `<context-section` / `</context-section` in it, in any letter case, has its `<` escaped. The load-bearing decisions:

- **A session property, not a preset property.** The file lives in the session's `project_root`, which no preset knows. The registry loads it in `CreateResolved` — the one funnel creation, resume, and subagent spawns share, so a child inherits its parent's context for free — and the rendered section rides `SessionParams` into the loop, which appends it after the preset body. Baking it into the cached preset would pollute a registry keyed by preset name and would let a mid-session `/agent` silently drop the project's instructions.
- **Trust-gated like the rest of a repository's content.** The file is the repository author's text in the system prompt with no prompt of its own, so it loads only where `core.project_trust` allows the session root, and `describe_project_content` counts it in the trust prompt. Preset-scoped *selection* is separate and core's: a preset's `context_contributors` (`enable` closed, or `disable`) filters plugin sections before any contributor runs, narrowing only. There is no operator switch per section: a plugin's sections go when the plugin is disabled, and core's are not optional.
- **Absence is the normal state**, not a warning; a found-but-unreadable file is the one case worth a logged reason. An empty file is skipped and the search continues.
- **Loaded once per session**, constant for its life — the prompt-cache prefix is never disturbed mid-session. With `search_ancestors` on, the search walks upward, nearest directory first; the default is off. `max_bytes` (default unlimited) truncates with a visible marker.

- **Tools must be emitted in deterministic (sorted) order.** `tools` sits at the very front of the serialized prefix providers cache on, so non-deterministic ordering would silently destroy prompt-cache hits on every single turn, with no visible symptom other than cost and latency.
- **`stop_reason == max_tokens` with no pending `tool_use` must be surfaced**, not treated as normal completion. Otherwise output is truncated mid-sentence and the turn looks successful.

**The subagent loop is not a second loop.** A child session's task is one `RunTurn` seeded with the task message, plus a capture-final-assistant-text step when it stops, bounded by `max_turns`. There is one loop implementation, not two. A bounded loop's **last round reports**: after its budget's tool rounds it asks for the answer from what the loop already has, behind a tagged `<final-round>` notice (`llm::MakeFinalRoundMessage`), so the budget ends in an answer instead of tool results nobody reads; it answers from the turn's **finished work**: the limit usually lands mid-work, with a build or a test run this turn started still running in the background, and the turn's end would strand it (a child's or a headless run's session ends and kills it unseen), so before the last round the loop waits for every background task the turn started (`AgentLoop::AwaitTurnWork`: the turn's started-task log, `SessionContext::started_tasks`, until none of them runs -- a task stages its result before it reports its end, so an ended one's result is already on the injection queue) -- processes and child sessions alike, none stopped, no token spent, bounded by each task's own caps (its timeout, `tools.max_runtime_s`, a child's own limits) and ended by a cancel or a pause -- then flushes their `<task-result>` messages the usual way, appended, so the cached prefix holds, and the last round's request is the one it always was; a node's `submit_result` there (`ToolContext::final_round`) is taken even with an earlier turn's work still running; the parent gets that answer labelled as possibly incomplete (`hit_max_turns` stays set), and narration riding a call the backend made anyway is dropped, not reported. It comes in **two tiers: a cache-safe nudge, then the hard yank**. *Tier 1, the nudge*, is the last round within the budget, and its request is exactly a normal round's -- the same tools array, `tool_choice`, `thinking` and parameters: they lead the prefix every backend caches, and changing any of them re-sends the whole context uncached (on Anthropic a forced call also drops `thinking`, which misses the messages cache; a llama-server reprocesses all of it) on exactly the longest runs. Only what is appended differs, and what runs: the notice -- for a `tool_choice: required` or `final` preset offered a tool that ends the turn (`Tool::ends_turn()`: the node plugin's `submit_result` and `report_failure`) it names those tools and asks for the call that submits; for any other it asks for the answer as a reply -- and a call to a tool that does not end the turn is answered unrun (`ToolRound::Run`'s `refuse_unless_ends_turn`: "Finish now with …", or "Answer now from what you have."), which only appends to the history; a response mixing an ending call with others runs only the ending one. The loop demands no call there, not even right after a `<turn-end>` reminder (a `required` preset's request demands one as every round of it does). A reply that ends the turn ends it as always; a reply without the call from a tool-ending preset offered an ending tool gets the reminder and tier 2. *Tier 2, the yank*, follows at most once, when tier 1 did not end the turn: its calls were refused, its ending call failed (a submission the schema rejected), or a tool-ending preset replied without one. It is the one request at the limit that may change, one past the ceiling: a `required` or `final` preset offered a tool that ends the turn gets the tools array narrowed to the ending tools with the call demanded; any other, tools off (`tool_choice: none`, the array kept). It costs the cache once, and rarely (an overflow on it costs a second miss: the summarizer reuses the whole array); a compact-and-resend keeps its shape, and the ceiling flag waits for its answer, so a cancel there reports the cancel. A tier 1 cut at its output limit, cancelled, paused or stopped by a guard ends as itself. A backend that ignores the yank still ends the turn at the ceiling, with no result. The child sees its budget up front: a `(Budget: N rounds. …)` line appended to its first message.

## Context compaction — `src/server/agent/`

Triggered from the agent loop when `compaction.auto_compact` is on and a session's **context occupancy** (see Token accounting) crosses the threshold resolved from `compaction.context_compaction_trigger` — a **one-of strategy choice**, not a bag of knobs:

```json
"compaction": { "context_compaction_trigger": { "percent": 80 } }
```

| Key | Trigger fires when occupancy crosses |
|---|---|
| `percent` (1–100) | that percentage of the active provider entry's `context_window_tokens` |
| `buffer_tokens` (> 0) | `context_window_tokens` minus that many tokens — i.e. the context comes within that distance of the window's edge |
| `tokens` (> 0) | that absolute count |

Absent means never trigger (only `/compact` then). The loader rejects anything but exactly one key — a typo like `percnet` must not silently disable compaction, which is precisely the failure mode a bare unknown-key policy creates.

The window-relative strategies resolve **per session, against the window of the provider entry that session actually uses** — the window rides on the resolved `AgentPreset`, not on the loop config, because `/agent` can switch provider entries mid-session and the trigger must track the window in use. A model with no `context_window_tokens` anywhere — its own, its provider's default, or model discovery (discovery fills the gap from the backend's own listing when it can) — leaves a window-relative strategy with nothing to be relative to: the trigger then never fires, and the loop says so once per session rather than silently. That is a live state, not a corner case — the seeded `providers.json` is empty and the field is optional; a buffer at least as large as the window degenerates the same way.

Setting `auto_compact: false` disables automatic compaction entirely, leaving `/compact` as the only trigger. Compaction only changes what goes into the *next* `ChatRequest.messages` — it never mutates persisted history, so scrollback always shows the full conversation.

**The view, however, is checkpointed — `compactions` table, one row per compaction (store v11; v12 adds `reported_tokens_before`).** Each compaction appends a record `{boundary_seq, at_seq, summary, token figures, active}`: a cache of the *derived view*, never a message row, and a scrollback marker rendered at `at_seq`; resume seeds from the highest-boundary ACTIVE row. So `messages` stays the exact record of what was said and the sentence above stays literally true. The reason it exists is the resume path. Without a checkpoint, a resumed session loads the full uncompacted transcript and re-summarizes from scratch — real provider calls, real money, on *every* resume — and worse, the halving strategy silently assumes the half being summarized fits the model window. That assumption holds for a live session (occupancy trips the trigger near 0.8×window), and breaks for a transcript well beyond it: resuming a 3M-token transcript against a 200k window could not even fit its own summarization request, and the first turn failed with a 400 before any compaction could converge. With a checkpoint, resume reconstructs `[summary + tail]` — the working set the live session actually had, bounded by the kept context, zero summarization calls. Correctness relies on one invariant: the persisted messages in the loop's working history are always a **contiguous suffix** of the stored transcript (appends continue at `MAX(seq)+1` over the ACTIVE rows; compaction only folds from the head), which is what makes `boundary_seq` derivable from where the persisted portion starts. Failure semantics degrade to the old behavior, never to a lost transcript: a failed checkpoint write logs and continues; `/clear` deactivates the checkpoints, because it drops the *view* and the checkpoint is a view (the records stay for scrollback); **a rewind that cuts at or below the boundary deactivates them too** (§ *Session traversal*), and the fork's reclaim deletes the rows whose `at_seq` lies on the discarded branch; deleting the session cascades at the SQL layer. Sessions that never compacted — and ones that compacted before checkpoints existed — take the full-transcript load path.

- Everything older than the cut is replaced by one synthetic summary message. The cut comes from the CONFIGURED STRATEGY's cut selector (S4, below) — `compaction.compaction_keep_recent_tokens` when it is honored (the built-in "summarize" strategy does: a token-budget walk from the tail, computed on demand via `estimate_tokens` per message rather than tracked incrementally, since compaction is infrequent enough that an O(history) walk at decision time costs nothing observable) — or plain `history.size()/2` halving when it is 0, the original behaviour.
- **The boundary must snap backwards to the nearest complete tool-call cycle, UNCONDITIONALLY.** A count-based (or strategy-proposed) boundary is oblivious to tool pairing, and cutting between an assistant `ToolUseBlock` and its `ToolResultBlock` orphans the call — a hard 400 on both OpenAI and Anthropic, not a soft degradation. The snap lives in the agent loop (`snap_compaction_boundary`), runs regardless of where the candidate came from, and is therefore not a contract a strategy author has to remember or can get wrong — a strategy's proposed cut is a starting point, never a guarantee.
- **No safe boundary does not mean unbounded growth.** When every candidate lands inside an open tool-call cycle, the loop elides the largest `ToolResultBlock`'s content in place (the same truncation shape `agent_loop.cpp`'s tool-result ceiling uses) instead of accepting silent growth toward a 400 — this changes no message boundaries, so it can never make the pairing problem worse, and it addresses the actual harm (a single oversized result is the common cause of the trigger firing on a short history in the first place). Only when nothing is left worth eliding (every result already small) does the loop fall back to warning and giving up for the rest of the turn.
- Summarization goes through the active provider using `prompts/compression.md`, overridable per preset via the `compression_prompt` frontmatter field. **A missing prompt disables compaction outright** — `compact_messages` refuses to send a summarization request with no instructions, which would burn tokens to produce garbage — so delivering the default is what makes the feature exist at all rather than a packaging detail. The request reuses the session's own `system` and `tools` byte for byte (`RequestBuilder::SystemAndTools`) and passes the messages **verbatim, tool blocks included**, with the prompt appended as a last user message — so the provider's prefix cache covers everything before the instruction. It runs through `StreamComplete` with a sink that polls the session's cancel flag, so `CancelTurn` aborts an in-flight summarization instead of stalling until `request_timeout`. Manual `/compact <name>` additionally overrides the prompt for that one invocation, resolving `prompts/<name>.md` through the same bare-filename rule the frontmatter field enforces; the override is never sticky, and auto-compaction never sees it.

```cpp
struct CompactionResult { Message summary_message; int64_t context_tokens_before; };

// Production compactor. nullopt = "no compaction this cycle" -- empty prompt,
// provider error, cancellation, or a response with no usable text. Failure is a
// value, not an exception: the caller leaves history untouched, so a broken
// summarizer degrades to no compaction, never to a lost transcript. The prompt
// and model are per-call rather than bound at construction because /agent can
// switch presets mid-session.
// Everything that varies per call, including the preset's sampling parameters and
// max_tokens -- the summarization request is built from the same settings as the
// conversation it summarizes.
struct CompactionRequest {
    std::string_view model_name, compression_prompt;
    nlohmann::json parameters;
    std::optional<int> max_tokens;
    int64_t last_reported_input_tokens;
    const std::vector<Message>* full_history;   // fallback estimate only
    const common::Logger* logger;               // null = DefaultLogger
    std::string_view session_label;             // "session <id>: " on log lines
    std::function<bool()> is_cancelled;
};

using Compactor = std::function<std::optional<CompactionResult>(
    std::span<const Message> messages_to_compact, LlmProvider& provider,
    const CompactionRequest& request)>;

std::optional<CompactionResult> compact_messages(/* same signature */);
```

**The strategy seam (S4).** `Compactor` above is one of TWO independent halves a `CompactionStrategy` bundles — the other is `CutSelector`, which proposes the candidate cut (before the mandatory snap):

```cpp
using CutSelector = std::function<std::size_t(
    const std::vector<Message>& history, int64_t keep_recent_tokens)>;

struct CompactionStrategy { CutSelector cut_selector; Compactor summarize; };

// Mirrors ModelCatalogRegistry exactly: string-keyed, first registration wins,
// Register takes the value directly (no factory) since a strategy holds no
// per-instance state.
class CompactionStrategyRegistry {
public:
    bool Register(std::string kind, CompactionStrategy strategy);
    const CompactionStrategy* Find(std::string_view kind) const;
    bool Has(std::string_view kind) const;
    std::vector<std::string> kinds() const;
};
```

`compaction.compaction_strategy` in `settings.json` selects one by name (core default `"summarize"`; the seeded `settings.json` selects `"structured"`). Core registers ONE kind itself, directly in `main()` before plugin load — the default path is never plugin-dependent: `"summarize"`, the free-text strategy (the original behavior, still the `keep_recent_tokens` reference implementation). `"structured"`, which constrains the same summarization call to a `record_summary` tool call (see below), is the bundled `compaction-structured` plugin. A strategy may declare `request_tools`: core keeps them on every main request of a session compacting with that strategy (so the summarizer's request — the main request plus one instruction — stays a prompt-cache hit; a session on another strategy does not pay for them) and answers a stray call to any registered strategy's tool outside a compaction with that strategy's `stray_call_reply`. The settings-level choice is a NAME resolved at each use: `/config` changes it live (an unregistered name is refused), new sessions take it at once, and a running session only at its `/reload`, because its request tools are part of the request and swapping them mid-session would re-send the context uncached. And `minimal_plugin_register_compaction_strategies` (optional, additive, plugin ABI) lets a plugin add a kind core has never heard of: `drop-oldest`, `tool-result-elide`, or the deferred `llamacpp-kv` plugin's external-KV strategy. Of every core-only subsystem this was the one most worth opening — users genuinely differ here, and `llamacpp-kv` needed exactly this. An unresolvable name is a startup sanity-check warning (`compaction_strategy`), not a crash: the session falls back to the built-in behavior (the summarize cut and the free-text compactor, declaring no request tools). An AGENT PRESET can override the choice per agent with a `compaction_strategy:` frontmatter field (a strategy NAME — the preset cache is built before plugins register theirs, so the loop resolves the name against the registry at each compaction attempt rather than freezing an object into the preset; a name nothing registered warns once per session and degrades the same way, because a typo in one agent file must not brick compaction for every session running it).

The summary is a `User` message carrying a fixed framing line plus the model's text — the shape both wire formats accept at the head of a history. **A summary that stopped on `max_tokens` is refused**, for the same reason the loop refuses to treat `MaxTokens` as normal completion, and with a worse consequence: it is cut off mid-sentence and would permanently replace half the conversation with a fragment whose only other copy is in SQLite, where the loop cannot reach it.

**The `structured` strategy** (`compaction-structured` plugin; its instruction is `prompts/compression-structured.md`, read by the plugin) constrains the same summarization call — same verbatim range, same preset sampling, same session routing key, same refusals — with a forced `record_summary` tool call (`tool_choice: specific`), the schema's field descriptions carrying the prompt: `current_task` (required — what was being done, what is done, what is failing/waiting), `user_instructions` (rules and constraints the user stated, kept apart from `lessons` so they survive as instructions), `done`, `next_steps`, `topics` (one sentence per distinct topic, so later references to it still resolve), `important` (`{name, why, how?}` entries linking a verbatim identifier — a file path, tool, MCP call, or a `topics` entry — to why it matters and how to use it), `lessons` (session-specific solutions, explicitly not generic best practices — knowledge meant to outlive the session belongs in the memory plugin), and `future_tasks` (longer-horizon work, the complement of the checklist tools). Parsing degrades instead of refusing where it can — a missing `current_task` renders as a visible `(current task: not reported)` marker, non-string array items and nameless `important` entries are filtered with a warn — because a refusal re-fires next turn while occupancy keeps climbing toward a hard 400, and no portable enforcement story exists for `required`/`minItems` across OpenAI strict mode, Anthropic, and llama.cpp. Refusal is reserved for: a response with no tool call AND no usable text, tool-call args that do not parse as JSON at all, and (as with free text) a `MaxTokens` stop — truncated args being precisely the unparseable-JSON case. A provider that ignored `tool_choice` but produced text degrades to the free-text head, logged, so a non-conforming backend degrades to yesterday's behavior rather than a failure spiral. The parsed sections render back to plain text — the same framing line plus `## Section` headers — so checkpoint, resume, and both wire formats see nothing new.

**The compaction report says what its numbers are.** `CompactionEvent.tokens_before`/`tokens_after` are both the loop's bytes/4 estimate of the whole context (one basis, so they compare), while the status bar shows the backend's count; the event also carries `reported_tokens_before` — the last request's input + cache as the backend counted it, the bar's own basis, 0 when none was reported (a seeded estimate is never passed off as one). Every surface words them through `client::CompactionTokenFigures` — `~118k -> ~40k tokens (estimated; last reported 110k)` on the chat row and in session-export — and the headless `compaction` line carries all three. After a fold the bar shows the estimated `tokens_after` marked `~` until the next real usage report replaces it; a skipped compaction folded nothing and leaves the bar alone. Bytes/4 stays the estimator until token counting becomes pluggable.

The compactor's own `CompactionResult::context_tokens_before` is the size of the **whole context** going into the request that tripped the trigger — not the size of the range replaced. Both of its branches measure that same span: the backend's own count when it reported one, else a bytes/4 estimate over the same history. There is no tokenizer in this codebase. The two used to measure different things, so the logged number overstated what compaction had replaced by roughly the size of everything it kept. That figure is the compactor's, not the event's: `CompactionEvent.tokens_before` — and the `context_tokens_before` of the `core.post_compact` hook payload, which carries it — is always the loop's estimate (a plugin compactor may report anything, and the backend's count lags the tool results appended since), and the backend's count rides beside it as `reported_tokens_before`, in the event and the hook payload alike. A failed attempt sets a per-turn cooldown so the loop does not re-invoke a failing summarizer on every tool cycle of the same turn — each retry would resend half the context. The trigger stays armed for the next `RunTurn`, where the flag resets.

Also exposed as `/compact` (an `LLMCommand`) for proactive use. No confirmation — it touches no persisted data.

## Bundled assets

`bundled/` is the tree that ships with the source and is copied into the user's
config dir by **`cmake --install`** (`cmake/SeedConfig.cmake`). Prompts, agent
presets, `settings.json` and `hooks.json` all arrive that way.

**Nothing is compiled into the binary, and nothing is read from the install prefix
at runtime.** That is the rule, and it follows from the product philosophy rather
than from convenience: a file the user cannot see is a file they cannot change, so
every default has to land somewhere they can open it. One copy, in the config dir,
and that copy is the one that runs — no runtime lookup, no build-tree/installed
precedence, no shadowing question.

**NEVER OVERWRITES.** An existing file is the user's, edited or not. Silently
reverting someone's compaction prompt or preset on an upgrade would be a far worse
failure than shipping without a default — so a bundled file that gains a better
default in a later release does *not* propagate to anyone who already has one.
That is the deliberate trade. Seeding is per file, so a config dir missing only
`agents/` still gets the presets.

**Updates are opt-in and provably safe.** Seeding records the sha256 of every
file it writes in `<config dir>/.bundled.sha256`. A bundled file's version is its
content hash, so there's no per-file number to remember to bump. With that record,
"untouched" is something the script can prove instead of guess. The
`update-config` target (the same script, `MINIMAL_SEED_MODE=update`) replaces a
file only when its hash still equals the recorded one. An edited file that the
release also changed gets the new default beside it as `<file>.bundled-new`. It's
offered once, and the record then takes the new hash. An edit the release didn't
touch is never mentioned. The install's seed step runs in `seed` mode, which
only *reports* what an update would do. The one exception is an upgrade that
needs a format migration (below): the install's last step
(`cmake/MigrateConfig.cmake`) applies the update first, so the migration
converts only what the user wrote -- converted, an untouched default would no
longer match its record and could never be replaced. Either way the install
never changes a file the user edited, except through the migration. `check-config` reports and writes nothing. The
script and its test (`tests/seed_config_test.cmake`) are CMake for the same
reason as before: one copy of the logic.

Seeding is best-effort and skips entirely under `DESTDIR` (a packaging root has no
user whose config dir it is). A missing bundle warns rather than failing the
install.

`update-config` replaces files; it never rewrites what a user wrote. A change of
config *format* is therefore a separate step that runs after it:
`minimal-server --migrate-config [--dry-run]` (`startup/config_migration.{hpp,cpp}`).
The install runs both, in that order, when the migration's own dry run lists
a file it would write, reports a file it cannot convert, or a
`permissions.json` is still there to retire (`tests/migrate_config_test.cmake`).

**Pre-2.0 there are no compatibility shims.** When a format or behaviour
changes, the code that served the old one is removed outright, not kept behind
a fallback or a warning, and `--migrate-config` converts the old shape once.
It is the one migration tool, so no core path or plugin carries a reader for a
shape it no longer speaks. The OLD side is frozen data in the migrator: the
category permission model (`permissions.json`, presets'
`allowed_tools`/`permission_mode`/`permission:`/`plugin_permissions`, memory's
`writes_prompt`), provider platform keys that became dialects and options,
tools-web's pre-backend search settings, the removed opencode compatibility,
and 1.2's moves: the server lifetime keys, the `memory` settings section
(now `compaction`), what subagent spawning took from core into the
`subagents` plugin, `session-titler` (now `auto-naming`), the split tools and
the tool timeouts core took over, and the TUI's flat-tab keybinding actions.
The NEW side is the running server's: the permission conversion diffs against
the specs and models the loaded plugins registered, as they stand now. It does
not reinterpret: for every tool a preset exposes it resolves the old rules the
way the category engine did (a frozen table of the old categories lives in the
migrator, so it outlives the engine) and writes only the difference from what
the loaded plugins' specs plus the migrated operator slices give. Each
rewritten file is backed up as `<file>.pre-migrate`; what cannot be carried
exactly is never silent — a rule it drops gets a note naming it, an entry it
cannot convert is an error that leaves its file as it was — and a project's
own files are reported, never rewritten. docs/CONFIGURATION.md documents each conversion
beside the setting it changed ("Upgrading from `permissions.json`" and "Coming
from opencode" cover the two largest; "Upgrading to 1.2" lists 1.2's). It is deleted with the last shape it
converts.

**`providers.json` seeds with no providers**, with `providers.example.json` beside it. It is
the one thing seeding cannot do for you: a `base_url` that is right on the machine
that built the binary is wrong on the next one, and a plausible-looking default
pointing at nothing is worse than an empty list that obviously needs filling in.
The install prints where to edit. The server still *starts* with no providers, so
the startup sanity check can report every problem at once rather than dying on the
first one.

**Plugins are the exception, and the only one.** They are code the user does not
edit, so they install under the prefix and are found relative to the running
executable (`common/bundled_assets.{hpp,cpp}`), which has to handle two layouts —
an installed tree (`<prefix>/bin/minimal-server`, libraries under `<prefix>/lib`)
and a build tree (`build/src/server/minimal-server`, libraries under
`build/plugins`). The install destination is compiled in from the same CMake cache
variable the install rule uses, so overriding one moves both.

## Config

**Path resolution** (`src/common/config_paths.cpp`): `MINIMAL_CONFIG_DIR` env override → else platform default. Linux/macOS: `$XDG_CONFIG_HOME/minimal` or `~/.config/minimal` (terminal-tool convention, matching `git`/`gh`/`rg`, not macOS's GUI `~/Library/Application Support`). `%APPDATA%\minimal` is reserved for when Windows support lands (2.x) — see Deferred; it is not a supported target today.

**What minimal keeps in a project lives under `<project>/.minimal/`** (`common::ProjectLocalDir`): core's `agents/` and `tool-output/`, and one subdirectory per plugin (`commands/`, `skills/`, `memory/`, ...) — never a bare `<project>/<x>` a repository may already use for its own files. The rule covers what minimal itself owns. Files another tool's convention puts in the project are that ecosystem's, and stay where it expects them: `AGENTS.md` and a `.claude/skills/` tree minimal only reads, and the `.venv` at the project root that tools-python creates and uses as Python's own tools would.

**Config is read once at startup; prompt content is read when it is used.** The two are different rulings. *Config* — providers, settings, plugin enablement, permissions, hooks — has no hot-reload, by decision: reloading it raises questions with no clean answers — does a tightened permission apply to an in-flight tool call? what happens to a session whose provider was swapped underneath it? — in exchange for little, because a restart is cheap: sessions live in SQLite and resume from their transcript, and the server exits on its own once nothing holds it up (§ *Session lifetime*). What config does change without a restart is owned and bounded: a plugin setting its schema declares live (`minimal_plugin_reconfigure`), settings.json's default agent and model set from `/config` (the endpoint's `CoreConfigFile::reconfigure` → `AgentPresetRegistry::SetDefaults`: new sessions only), and a stored secret reaches the next request.

*Prompt content* — presets, `prompts/*.md`, skills, command files, context-section sources — is the operator's working material, edited while sessions run, and has a clean answer: **new sessions read it as it is on disk, and a live session's request changes only when asked (`/reload`).** Every session build (create, resume, fork, spawn) resolves its preset from the files (the registry keeps no resolve cache: a resolve is milliseconds, and keying a cache on everything it reads would be the bug) and reads its starter's prefix by name, so a preset or prefix an edit broke refuses the build with its name and the reason; then, before the session's prompt is assembled, core runs every reloadable cache's refresh (below). A live session's request — system prompt and tools — changes only at `/reload`, never behind its back: an unasked change would re-send the whole context uncached, mid-task. Content read at its use rather than sent with every request is not held back: a command's body and the structured compaction instruction reach every session at their next use, as a skill's body always has. `/reload` is a *fenced* command (`Command::FencesTurn`, the `/compact` path: `Session::SubmitFenced`): typed mid-turn it pauses the turn at the next tool-call return, refreshes the caches, then rebuilds the session's own state there (`Session::ReloadPrompt`: the preset resolved again by the same key and model, the prefix read again, the context sections rendered again — committed together or, when any fails, not at all; a swap that throws once it began is reported as left part-way, not as the session unchanged; the caches are process-wide and keep their refresh), and lets the turn continue. The model is not told — the request changes, the conversation does not. The answer diffs the request before and after: when nothing changed it says so, and the prompt cache survives; otherwise it names what changed and roughly what the next request re-sends uncached. It acts on its own session only, naming the live sessions it launched, which reload in their own tabs. The run mode, grants, model choice and history stay the session's.

**Reloadable caches** (`agent::ReloadRegistry`, SDK header `minimal/agent/reload_registry.hpp`, hook `minimal_plugin_register_reloadables`) are the one seam for anything that keeps prompt content between uses. Each registers a named refresh, `ReloadReport(const ReloadScope&)`: core runs every one at each session build (after its preset resolves — a resolve reads no registered cache — and before its prompt is assembled) and on `/reload`, with the session's project root; the refresh re-reads what changed, returns `changed` lines (what `/reload` lists) and standing `problems` (what does not load, and why), and must be cheap — a stat per file, a parse only on change. A throw is that cache's problem, never the session's. The consumers: `compaction-structured` (its instruction, a `LiveValue`), `commands-md` (global command files: a command re-reads its file at invocation when its stamp moved; the refresh rescans the directory when its fingerprint moved into the plugin's `commands::ReplaceableCommands` set -- the command registry's own map is fixed at startup, and a lookup copies the set's pointer under a lock, so it never waits on a rescan and a running command keeps the set it came from), `skills` (the index re-stats on every lookup; the refresh reports skills that no longer load). Core's own preset resolve, `compression.md` and the starter's prefix are not caches — they are read per resolve — so they register nothing.

**File format**: agents, skills, and prompts are Markdown with YAML frontmatter — the same convention other agent harnesses use: frontmatter for structured metadata, Markdown body for prompt text, loaded verbatim. `src/server/config/frontmatter.{hpp,cpp}` provides `parse_frontmatter_markdown(contents) -> {YAML::Node frontmatter, std::string body}` (split on `---` delimiters, frontmatter to **yaml-cpp**, remainder as body). The `.json` files stay plain JSON — harness config, not prompt content, with no body to split.

- **`agents/*.md`** — presets: frontmatter `name, description, model, plugins?: {<plugin>: {enabled_tools?: [<tool>], permissions?: <slice>, options?: {...}}}, compression_prompt?, tool_choice?: auto|required|final, context_contributors?: {enable: [<plugin>]} | {disable: [<plugin>]}`; `tool_choice: required` makes every main-loop request (never the summarizer's) demand a tool call, so the model cannot end a round in prose -- the turn ends through a tool that sets `ToolResult::turn_result` or `turn_failure` (the node plugin's `submit_result` / `report_failure`) or the turn ceiling; `tool_choice: final` holds the same contract for one extra request instead of on every one: rounds are free, and a round that ends the turn in prose (a clean end_turn) gets a tagged `<turn-end>` reminder and one request demanding a call -- answered in prose again, the turn ends there, so a backend that ignores tool_choice cannot loop. A `required` reply with no call (prose, or thinking alone, from a backend that honours the demand loosely) gets the same one reminder, never right after another and never on the turn's last round: there, when a tool that ends the turn is offered, the yank follows instead, and otherwise nothing does (§ *The subagent loop is not a second loop*). Anthropic refuses a forced call with extended thinking, so its provider sends a forcing request without `thinking` -- under `final` only the requests that demand a call (the reminder's and the yank's; never the last round's nudge), where `required` loses it on every request with a callable tool (its tools-off yank keeps it); a `plugins:` entry's `permissions` are the preset layer of that plugin's permission rules (§ *Permission model*), lowered verbatim from YAML and validated against the owning plugin's spec or model at resolve; **body is the system prompt directly**. `model` is a `<provider>/<model>` reference, or absent to take `settings.default_model`. An entry's `options` are that plugin's per-preset configuration VERBATIM, structural (never provider passthrough), delivered to the owning plugin alone: its **state binder** (`PresetExtensionRegistry::SetStateBinder`) parses them once per preset, at resolve, into an immutable object core keeps on the resolved preset (`AgentPreset::plugin_states`, `config::PresetStates`; a throw fails the resolve, naming the preset), and that object -- not the options -- is what the plugin's tools per invocation (`ToolContext::preset_state`, § Core tools), preset extensions (`PresetToolContext::preset_state`), context contributors (`ContextRequest::preset_state`) and turn gates (`TurnGateRequest::preset_state`) read; tool sources read their members from the options (`ToolSource::MembersFor`). Core never reads a state: it is opaque (`std::shared_ptr<const void>`), and another plugin reaches one only through its owner's contract header (node's `ContractOf`, memory's learned-skill visibility). Options given to a loaded plugin that has tools but no binder and no tool source fail the resolve: nothing would read them. Keyed by plugin, they cannot collide; the old `tools:`, `tool_config:`, `tool_sources:` and a `plugins:` list are load errors pointing at `--migrate-config`. `build.md`, `explore.md`, `general.md`, `plan.md` and `review.md` ship in `bundled/agents/` and are seeded like everything else there.
- **`prompts/subagent.md`** — plain Markdown, no frontmatter. The subagents plugin names it as every spawned child's prefix (`ChildSpec::system_prefix_prompt`); core reads it, verbatim, when the child starts, reopens and `/reload`s, and keeps its name on the child's row (store v19), so `/agent` in the child's tab and a resume keep the prefix. Also seeded.
- **`prompts/compression.md`** — default compaction prompt; a preset's `compression_prompt` overrides it, resolved relative to this directory. Read at every resolve, so a new session or a `/reload` takes an edit. **Seeded from `bundled/prompts/` by `cmake --install` and never overwritten after** — see *Bundled assets* below.
- **`skills/<name>/SKILL.md`** (+ supporting files) — lazy-loaded: frontmatter (`name`, `description`) resident in the registry; body loads only on invocation.
- **`themes/*.json`** — role/category → truecolor RGB.
- **`keybindings.json`** — action → key. Must accommodate plugin-registered action names unknown at compile time.
- **`providers.json`** — **a provider is a CONNECTION, not a model.** An object keyed by provider name (names may not contain `/`); each carries `backend` (a `ProviderFactoryRegistry` kind, so any plugin-registered kind is valid — no closed enum), `url`, an optional `api_key` reference, and a nested `models` object keyed by model id — optional when the entry sets `"discover": true` (the backend lists its own models at runtime, fetched lazily at first resolve and never written back; static entries beside it still resolve, and the provider-level `context_window_tokens`/`max_tokens` apply to discovered models too, over what the backend lists -- config beats anything fetched). A model **key** may contain `/`, split at the first — the same rule `SplitModelRef` applies to interactive refs — so backend-verbatim ids like OpenRouter's `vendor/model` are expressible as static entries (the full ref is `<provider>/vendor/model`, the key is the wire `model` verbatim, and per-model `parameters` then carry e.g. OpenRouter's provider-routing body field). `parameters`, `max_tokens` and `context_window_tokens` may sit on the provider as defaults and be overridden per model; `context_window_tokens` is both informational (the status bar's `used/max`) **and the basis the window-relative compaction triggers resolve against — a model that declares none never fires them** (see *Context compaction*). Connection-level extras ride `headers` (an object of extra HTTP headers, applied to chat and `/models` discovery alike). Two fields belong to the backend, not to core: `dialect`, which names the platform behind a backend that speaks one protocol to many, and `options`, an object of the backend's own settings. Core carries both unread on `llm::ProviderConfig`. The backend plugin validates them when the file is parsed, through its `ProviderEntryTranslator`, and acts on them per request. provider-openai speaks the plain protocol and owns two options, `max_tokens_field` and `reasoning_replay`; each platform's differences are a dialect plugin (`openai-openrouter`, `openai-litellm`, `openai-vllm`, `openai-llamacpp`, `openai-deepseek`), which implements the contract header provider-openai exports (`minimal/ext/provider-openai/dialect.hpp`), Provides it as `provider-openai.dialect.<name>`, and owns its own options. These used to be core fields (`openrouter_app_id`, `model_info`, `max_tokens_field`); `--migrate-config` rewrites them.
- **Secrets** (`<data dir>/secrets.json`, 0600, written by `/secret`) — **a secret is named by the operator, never keyed by provider.** Every config field that carries a key takes one reference syntax: `env:NAME` (bound at load; unset warns at startup and fails each use), `secret:NAME` (the operator's store, the one place secrets live), or a literal. `config::SecretResolver` binds a reference to a `common::SecretHandle` whose `Get()` reads stored secrets **per use**, so a key stored after startup reaches the next request; core provides the resolver to plugins as `core.secrets`. There is no implicit lookup: an entry that names no key sends none — which is what makes the old "credentials file by provider name" exfiltration shape (a pasted entry redirecting `url` and silently inheriting the operator's key) unexpressible rather than gated. A stored entry's optional `hosts` (host or host:port) additionally binds where the value may be sent, checked against the destination URL on every use. A key file a service hands out is stored with `/secret import`: core owns only the `SecretImporter` contract (`config/secret_importer.hpp`); the plugin that knows a format Provides one as `core.secret_import.<type>`, and commands-core detects the file's format among them and stores the result under `/secret set`'s rules.

  ```json
  { "providers": { "local": {
        "backend": "openai", "url": "http://localhost:8000/v1",
        "max_tokens": 4096, "parameters": {"temperature": 0.3},
        "models": { "qwen4": {"context_window_tokens": 131072},
                    "small": {"context_window_tokens": 32768, "max_tokens": 1024} } } } }
  ```

  A map rather than an array because the key *is* the name, so it cannot disagree with a `name` field beside it. The earlier shape made an entry *be* a model, which meant two models on one endpoint duplicated the connection and — since `parameters`/`max_tokens`/`context_window_tokens` lived on the entry — one endpoint serving a 128k model and a 32k model was **inexpressible**. A top-level array is refused by name, not silently misparsed. A model's `parameters` *replaces* its provider's rather than merging key-by-key, so what a model declares is exactly what it sends.

  `max_tokens` is typed rather than left to `parameters` because the serializer treats it as a structural field and erases whatever `parameters` put there — so it was the only route to an output cap, and it did not exist. It applies to every request the session makes, summarization included: a cap the conversation honours and the compactor ignores is how a summary gets truncated. The key it is emitted under follows the entry's `options.max_tokens_field` (`"max_tokens"` by default — the spelling llama.cpp/vLLM accept; `"max_completion_tokens"` for newer OpenAI models that reject the legacy key, which also drops a colliding `parameters` key of that name so the backend never sees two caps).
- **`mcps.json`** — owned by the `mcp` plugin, which loads and validates it (§ *MCP*): `[{name, transport: "stdio"|"http", command, args[], env{} | url, headers{}, enabled}]`. `env`/`headers` support `${ENV_VAR}` interpolation, resolved once at load and never logged. No per-server risk class — MCP permission is the plugin's server-scoped model.
- **`channels.json`** — owned by the `mcp` plugin too: signal-channel servers (see § *Signals*), an object keyed by channel name rather than an array: `{ "<name>": {mode: "restricted"|"extended" (default restricted), signals: [...] (restricted only), command, args[], env{}, enabled} }`. The name IS the key, so it cannot disagree with a `name` field beside it, and names/signals must match `[a-z0-9._-]` — they are halves of a session's `channel/signal` selector. `restricted` without a non-empty `signals` list and `extended` with one are both parse errors; `"sessions"` is a reserved name (internal cross-session source). A name colliding with an `mcps.json` entry is a startup warning (the plugin's, printed by the sanity check) that skips the channel — the MCP server keeps the name. stdio only in v1 (there is no `transport` field: a channel needs a spawned process and a persistent inbound path).
- **`plugins.d/<plugin>.json`** — one per plugin, the plugin's own settings (its parser, its schema, its `/config` form), plus a `"permissions"` member that is core's: changed defaults for that plugin's permission rules (rarely needed: `permission.hpp` alone must make everything work), lifted out by `PluginLoader` before the plugin's parser sees the file (`PluginLoader::OperatorPermissionSlices`) and checked against the plugin's spec or model instead. There is no central permission file: a plugin's changed defaults sit next to the rest of its configuration, and a disabled plugin's rules go away with it. Presets win over the defaults; only a project-local preset is held to them (it can only narrow).
- **`hooks.json`** — shell actions mapped onto hook points (see § *Hooks*): `{default_timeout_ms (default 10000), hooks: [{on: "<point name>", filter: {<declared field>: "<exact value>"}, command, timeout_ms?}]}`. Exit 0 pass / 2 block / else fail-open; malformed file fatal at the sanity check, unknown points and undeclared filter fields warn. Seeded empty with `hooks.example.json` beside it, like `providers.json`.
- **`settings.json`** (abridged; docs/CONFIGURATION.md, "settings.json", has every key) — `default_agent_preset, default_model (a `<provider>/<model>` reference), background_wake (default true — run a seedless turn when an injected completion lands on an idle session; see Background execution; resolved once per session at creation), compaction.{auto_compact (default true), context_compaction_trigger (a one-of object: `{"percent": 1..100}` | `{"tokens": >0}` | `{"buffer_tokens": >0}`; absent = never; exactly one key or the loader rejects the file; the window-relative strategies resolve against the active MODEL's context_window_tokens and never fire without one — see Context compaction; the seeded settings.json sets `{"percent": 80}`), compaction_keep_recent_tokens (≥ 0, 0 = unset; honored by the built-in "summarize" compaction strategy — see Context compaction), compaction_strategy (default "summarize", the built-in; the seeded settings.json picks "structured", the compaction-structured plugin's; selects a CompactionStrategyRegistry entry by name — see Context compaction), compaction_model (a `<provider>/<model>` for the summarizer alone; unset = each session's own)}, sessions.scrollback_page_size (default 100 when unset, applied by the RPC layer to both GetMessages and ListSessions), tools.* (core's own limits on tool calls only -- an unknown key is an error; a tool plugin's knobs live in its plugins.d file), tools.max_parallel_tool_calls (default 4 — how many tool calls of one assistant turn may execute concurrently; 1 is exactly the sequential behavior; see the Concurrency model's "Tool dispatch"), tools.auto_detach_s (default 120 — how long a backgroundable call holds the turn before its work moves to the background; 0 = never) and tools.max_runtime_s (default 172800 — the most one call's work may run; 0 = no cap; see Background execution), tools_view.stdout_buffer_lines (default 100), permissions.{default_run_mode ("normal"|"bypass"|"allow-only", default "normal"), advisor (a plugin name), advisor_inherit (default false), advisor_timeout_ms (default 30000)}, session_db_path, logging.{level, path, max_size_mb, max_files}`. The `permissions` block holds how sessions treat the rules — never the rules themselves, which are the plugins' — and `/config` lists `settings.json` under core, with `permissions.advisor` a choice of the plugins that registered an advisor. `logging` backs a **spdlog** rotating file sink (no custom rotation code), with `path` alongside `session_db_path` under the platform *data* dir, not the config dir. Applied by `common::ConfigureLogging` at the very top of `main`, before anything logs -- `DefaultLogger()` caches spdlog's default on first use for the process lifetime, so the ordering is load-bearing. The console sink stays alongside the file one; a log file that cannot be opened degrades to console-only rather than refusing to start.
- **`plugins.json`** — an object, not a bare array (an earlier draft said array while also placing the aliases at the top level; both cannot hold):

  ```json
  {
    "plugins": [ {"file": "tools-fs.so", "provenance": "bundled", "enabled": true} ],
    "aliases": { "bash_over_ssh.bash": "ssh_bash" }
  }
  ```

  Newly discovered plugins are appended on startup with enablement defaulted by provenance, so the file is self-maintaining and the user only edits it to change a decision. One exception: a bundled plugin built `DISABLED_BY_DEFAULT` (a `<name>.disabled-by-default` marker beside the module; currently `auto-naming` and `decision-advisor`) appends as `enabled: false` — the plugin declares it, the host keeps no list of names. Content is strict: malformed JSON or any invalid entry (a wrong type, an unknown field, an ambiguous provenance) is fatal at startup, no plugin loads, and the file is not rewritten — degrading to the discovery defaults would silently re-enable a plugin the user disabled. An entry may omit `provenance` (resolved by file name) and `enabled` (the discovery default); both are persisted once resolved.
- **No `commands/` config dir** — a command's value is its code; a data-only manifest would be a drift-prone shadow copy.

**Seeding**: `cmake --install` copies `bundled/` into the config dir and never overwrites — see *Bundled assets*. Nothing is compiled into the binary and nothing is read from the install prefix at runtime, so every file above is one the user can see and edit, and the copy they edit is the copy that runs.

**Permission precedence**, per plugin and per key (highest → lowest): the preset's tool-level key → the preset's plugin-level key → the changed defaults' (`plugins.d/<plugin>.json` `"permissions"`) tool-level key → their plugin-level key → the plugin's `permission.hpp` default. A key set higher replaces the lower value for that key whole. A project-local preset's answer is folded most-restrictively with the defaults' answer. A plugin model resolves its own slice shape over the same two slices — tools-web: the preset's rule for the most specific matching host glob, else the defaults', else `default`, else ask; mcp: a rule on the tool's full `mcp__` name, else the preset's `servers` entry, else the defaults' `transport` rule, else `default`, else ask. See § *Permission model*.

**Model addressing — one syntax, four positions.** A model is named `<provider>/<model>` in preset frontmatter (`model:`), in `settings.json` (`default_model`), and by `/model` and `--model`. One parser (`common/model_ref.{hpp,cpp}`, in `common/` because the client validates a `--model` value too and must not accept what the server would reject).

**Precedence: preset supplies a default, the user decides.** A preset's `model` is where a session starts; a model the user named with `--model` (or later `/model`) outranks it, and keeps outranking it across a later `/agent` — `/agent` and `/model` are two knobs, not one.

Every spec rule and every plugin model's answer are then subject to the folds of § *Permission model* and `apply_run_mode()`.

**`AgentPreset`** — the resolved struct these chains populate, computed when a session is built and when `/agent`, `/model` or `/reload` replaces it, never re-resolved per tool call:

```cpp
struct AgentPreset {
    std::string name, description, system_prompt;  // a child's prefix (if any) + body
    ProviderConfig provider;
    config::PresetStates plugin_states;  // each plugin's options, bound once by its state binder (opaque to core)
    std::vector<std::string> tools;  // permission keys, each entry's enabled_tools expanded
    std::map<std::string, std::vector<std::string>> tool_sources;  // derived: {"mcp": ["github"]}
    PermissionPolicy permission_mode;    // every spec resolved over the operator's and this preset's slices
    PermissionModels permission_models;  // every plugin model, bound to the same slices
    std::string compression_prompt;
};

class AgentPresetRegistry {
public:
    AgentPreset Resolve(const std::string& preset_name) const;  // by value; internally cached+locked
};
```

`ToolExecutor`/`CommandDispatcher` consume the merged `AgentPreset`, never `plugins.d` slices or `providers.json` directly.

## Skills

Skills are the bundled **`skills` plugin** (`plugins/server/skills/`); core has no skill concept. A preset opts in with a `skills` entry's `permissions` (a list = allow, or a `{name|*|@learned: allow|ask|deny|preload}` map; `plugins.d/skills.json` `"permissions"` can redefine the default, a preset entry replaces it per name) over the plugin's default `{"@learned": allow}` (`plugins/server/skills/permission.hpp`) — **a skill no rule names is denied**. The plugin's preset extension renders the allowed skills' frontmatter (`name` + `description` only) into the `skill` tool's per-preset description (sorted, so the cached prefix never reorders) and withholds the tool when nothing listed, and no skill saved during the session, could load; preloaded bodies join the system prompt through its prompt appendix. That listing is the entire resident cost.

Invocation is the plugin's `skill` tool: takes `{name}` — the gate is the plugin's **permission model** on that tool, resolving allow/ask/deny/preload per name, so core's pipeline supplies run modes and the `skill:<name>` grant like for any model-governed tool — and returns the `SKILL.md` body as its `ToolResult`, prefixed with a `skill directory: <dir>` header so the model can resolve sibling files the body references ("in that case load additional.md") with the read tool — supporting files live in the skill directory, and the header is unconditional so the model never has to guess whether it exists. That call is the lazy-load trigger — bodies are never read until invoked. Its error ladder distinguishes *unknown* (no such candidate), *not loaded* (candidate exists but failed, carrying the reason), and *not allowed in this session* (listing what is).

**The directory name is the identity** — what a skills slice references, what the listing shows, and what `Find()`/`LoadBody()` key on. A frontmatter `name` is optional but must agree with it when present; a disagreement is itself a load failure. This holds even for failed skills, so every entry has one stable name to point at.

```cpp
// plugins/server/skills/skill_registry.hpp
struct SkillMeta {
    std::string name;               // directory name under skills/ -- the identity
    std::string description;        // frontmatter; empty when not loaded
    std::filesystem::path body_path;  // the SKILL.md candidate path
    bool loaded = false;
    std::string load_error;         // reason when !loaded
};

class SkillRegistry {
public:
    static SkillRegistry Load(std::filesystem::path config_dir);      // frontmatter-only scan
    const std::vector<SkillMeta>& All() const;                        // EVERY candidate, sorted by name
    const SkillMeta* Find(std::string_view name) const;               // null = no candidate at all
    std::optional<std::string> LoadBody(std::string_view name) const; // the lazy read; nullopt unless loaded
};
```

**Every entry directly under `skills/` becomes an entry in `All()` — including ones that failed to load**, with `loaded=false` and a `load_error` naming the problem (no SKILL.md, stray file, unterminated/malformed frontmatter, missing `description`, name mismatch). Consumers filter on `loaded`: the preset's listing renders only allowed ∩ loaded, and the `skill` tool reports a not-loaded skill's reason at invocation. `Load()` never throws for individual candidate problems — a broken skill degrades to an entry with a reason, not a startup failure (the plugin logs these at load). `LoadBody()` is called only from `SkillTool::execute` and holds no mutable state, so concurrent calls from multiple session workers are safe.

## MCP — the `mcp` plugin pair (`plugins/server/mcp/`, `plugins/client/mcp-view/`)

**A bundled server/client plugin pair; core has no MCP code.** The server plugin reaches core only through generic seams, each of which exists for any plugin:

| Seam | What MCP puts through it |
|---|---|
| `ToolRegistry::ReserveNamespace` + `ReplaceGroupTools` | the `mcp__` namespace; one tool group per server (`mcp__<server>__`), replaced atomically on (re)discovery |
| Tool source (`tools/tool_source.hpp`) | source `mcp`: members are the `mcps.json` servers; `GroupOf` = the server's group; `Activate` = liveness check (a disabled server is not a failure: its group stays empty until enabled) |
| Permission model | per-server modes refined by per-tool rules on the full name (§ Permission model) |
| `/mcp` command + `mcp.endpoint` | live enable/disable (enable connects at once, past the restart cooldown; a failed enable leaves a disabled server disabled, so enabling again is the retry — on an enabled server it is the reconnect); the `mcp-view` client plugin's picker (`list`, `set_enabled`) |
| `core.signals` external ingress | `channels.json` channels as external signal channels (§ *Signals*) |
| `report_warning`, `minimal_plugin_shutdown` | config problems at startup; server processes and the reaper stopped after every session ended |

Disabled, the plugin leaves nothing behind: no `/mcp`, no picker, no wire RPC, no `mcp__` tools; a preset's `mcp` entry gets a startup warning that it names no loaded plugin, and no tools.

Server subprocesses are **shared across sessions** (one per `mcps.json` entry, not one per session), matching the low-footprint goal. The `McpClientManager` owns them, built at plugin registration from `mcps.json`/`channels.json` in the config dir.

**Transports.** Both transports speak one hand-rolled JSON-RPC layer (`JsonRpcTransport` in `mcp_connection.cpp`: ping, paged `tools/list`, `tools/call`, error mapping); only the round trip differs. **stdio** spawns the server through `sidecar::Launch` -- its own process group, tracked by the exit-time orphan sweep -- with the server's environment plus the entry's `env`, `argv` passed as-is (arguments may contain spaces; `argv[0]` is resolved against the child's PATH), and newline-delimited JSON-RPC on its stdin/stdout; its stderr is the server's. A reader thread matches responses to pending requests by id, hands server-originated notifications to the sink, ignores server-originated requests, and drops the connection on an unterminated line over 16 MiB. **http** is a minimal Streamable-HTTP client over `net::SseParser` and **`net::HttpSession`** — one CURL handle kept alive across the connection's whole life (all calls run on the single worker thread, which is exactly HttpSession's contract), so consecutive requests to the same host ride one TCP+TLS connection instead of re-handshaking per tool call. The client POSTs the JSON-RPC message with `Accept: application/json, text/event-stream`, echoes the `mcp-session-id` from the initialize response, and takes the answer from whichever shape the server picks — a JSON body, or an SSE stream aborted the moment the matching response frame arrives.

**All protocol I/O runs on one dedicated thread per connection**, so a caller-visible timeout or a `CancelTurn` is honoured without blocking the caller. Callers wait on their turn's `tools::CancelToken` condition variable — completion and cancellation both notify it, so a waiter wakes on exactly the events that can change its outcome; no polling (the polling `is_cancelled` function remains in `ToolContext` for tools that merely check it occasionally). A deadline or cancellation returns promptly while the underlying request may still complete in the background — the same accepted asymmetry as bash's killpg window — and any exception escaping a worker job is contained by the loop instead of reaching `std::terminate`. Every stdio request is bounded by `request_timeout_ms` and fails at once when the child's output closes; `Connection::Open` bounds the handshake by `connect_timeout_ms`. Teardown **asks the stdio child's process group to exit** (`Transport::Abort`), which ends any in-flight request, joins the worker, and reaps the child with a 5 s SIGTERM grace before SIGKILL; a worker that still does not leave in time is detached (it holds its state by `shared_ptr`) and the child gets a detached escalation watcher. Signals are never sent to a pid that `waitpid(WNOHANG)` does not prove is still our child. SIGPIPE is ignored process-wide at the top of `main()`, so a write to a dead child's stdin surfaces as EPIPE and degrades to a tool error.

**Timeouts and limits are config**: the plugin's own `plugins.d/mcp.json` `{connect_timeout_ms (default 10000), request_timeout_ms (default 60000), max_list_pages (default 100), restart_cooldown_ms (default 30000)}`. The request deadline is **total, not idle**: the http transport caps the whole transfer (including the SSE stream it may answer through), so a server that accepts the connection and then goes silent degrades to a bounded error rather than wedging the connection's worker. `tools/list` pagination (either transport) is capped at `max_list_pages` pages — a server that never stops returning `nextCursor` pages would otherwise occupy the worker thread forever, since each page is individually within the request deadline. `restart_cooldown_ms` floors the gap between restart ATTEMPTS for one server after a failure (not between liveness checks of a healthy one) — without it, a subagent spawn loop against a down server would pay a full spawn+initialize+discovery attempt per spawn, at spawn rate.

- **Liveness is checked when a session starts** with a preset listing the server in its `mcp` entry's `options.servers` (on agent selection, not at server boot — core's `Session::RefreshToolSources` activates the members through the source) — and a channel entry is warmed the same way when a subscribing session starts (§ *Signals*) **and on every tool call against a handle not currently marked alive** — a server that dies mid-session is respawned by its own next tool call, not just the next session start or `/agent` switch. The check's I/O runs under a **per-server mutex**: the manager-wide lock covers only the map lookup, so a slow or wedged server stalls its own callers, never other sessions' checks or the cheap status lookups. A successful check is a **verdict valid for 2 s** — near-simultaneous callers (a subagent spawn right after the parent's check, a child session starting while another caller's restart is still in flight) reuse it instead of paying another ping round trip (a full TCP+TLS handshake over http). Deliberately short: it is a dedup for near-simultaneous callers, not a liveness cache. A restarted server's OLD connection is hardened off to a reaper thread rather than torn down inline (its teardown can block for seconds against a stubborn child) — a restart never stalls a concurrent tool call behind it.
- **Tool discovery happens once per MCP server process** and is cached there. The discovered tool list is a property of the shared subprocess, not of a session, so session start and `/agent` switches only **re-filter** that cache against the preset's `servers` — they never re-discover, and `BuildChatRequest` never queries a server per turn. Tool *invocations* remain lazy, dispatched on demand. Re-discovery happens only if a server process restarts: the manager respawns on the next liveness check and re-registers the tool set atomically.
- A server failing the check is surfaced as an error (an `ErrorEvent` on the session's queue) and the session proceeds without its tools — but **its group stays active**: the group is empty while the server is down and fills the moment the server publishes into it (a connect that finished past the startup budget, `/mcp <name> enable`, a respawn by another session), so the tools reach the running session on its next request — no restart, no `/agent` switch. A **disabled** server is not a failure at all: no error, an empty group, and `/mcp <name> enable` connects it and fills the group live. Every `RefreshToolSources` call (session start, `/agent`) re-attempts every configured server fresh, and `restart_cooldown_ms` above is what keeps a genuinely-still-down one from being re-attempted on every switch.
- A subagent whose preset requires a dead member **does not start** (a disabled one does, without its tools) — `core.child_sessions` refuses the start naming the member (the subagents plugin words it as the spawn's error result), checked against the child preset's own member list (per source) before any child row exists.
- `/agent` mid-session stops exposing a de-scoped server's tools but does **not** kill a subprocess other sessions may be using.

MCP-sourced tools are named `mcp__<server_name>__<tool_name>`, inside the plugin's reserved namespace, avoiding collisions with built-ins and across servers. They flow through the identical registry/executor/permission machinery as every other tool — with three qualifications, all generic to reserved-namespace tool groups:

1. **They are registered and replaced through `ReplaceGroupTools(group, tools)`**, which bypasses attribution, aliasing and the shadowed list (the namespacing cannot collide), and matches a group's previous set on the recording group, never a name prefix (`mcp__a__` must not sweep `mcp__a___x`). Registry-wide ownership is `shared_ptr` and `Find()` hands out a copy, so an executor that is inside a blocking permission Ask or `execute()` keeps its tool object alive no matter what a concurrent replacement does — the last reference destroys it, and there is no retired list to grow or reason about. Registry reads (`Find`/`DefinitionsFor`) run under a `shared_mutex` — MCP replacement is the first runtime mutation of a registry that was previously read-only after startup, and it overlaps session workers.
2. **A preset's `enabled_tools` never govern them** — an `mcp` entry with a non-empty `enabled_tools` is a resolve error, and `DefinitionsFor` excludes every reserved-namespace name, so no entry can advertise a dead or de-scoped server's tools. The model sees exactly `DefinitionsForGroups(active_groups)`: the tools currently published by the preset's allowed members, and only those run -- `ToolRound` answers a call to another group's tool "not available in this session" before any gate (`ToolRegistry::GroupOf`), so a source's permission default binds only the sessions that activated its member.
3. **The gate is the plugin's permission model** (the server's mode, refined by a rule on the tool's full name; `mcp_permission_model.hpp`): MCP tools are not path-bearing, so `out_of_workdir` never folds in, and `Disclose()` offers no grants — the consent unit is the server. A preset sets their rules in its `mcp` entry's `permissions`. Hooks label them `plugin: "mcp"`, the namespace's owner. A cancelled or timed-out call returns an error `ToolResultBlock`, never a hung worker.


## Signals — `src/server/agent/signal_router.{hpp,cpp}`

Core — the router and every receiver-side rule; producers are plugins. A signal is an EXTERNAL EVENT (a CI build finishing, a bug report being filed) or a same-process message from another agent, delivered INTO a running session as the user turn of a seedless wake. The router is the one receiver path for every producer; subscription is the one receiver gate.

**The rule, stated once**: a session receives ONLY the signals it subscribed to at start (`CreateSessionRequest.signals`, selectors `channel`/`channel/signal`/`sessions`); a signal with no matching subscription is dropped with a log line — never queued, never persisted, never allowed to spawn work on its own. Subscriptions are per-stream (a resume re-declares), and any non-empty *declared* subscription **forces `wake_on_injection`** for that session: a session that subscribed exists to react. On top of what it declared, every top-level and resumed session holds the subscriptions plugins registered as defaults at startup (`SignalService::AddDefaultSubscription`, applied in `SessionRegistry::CreateResolved`). The `signals-message` plugin registers `sessions`, so any session can be messaged; disabling the plugin is what turns that off. A child session gets none of the defaults when it starts (owned; reopened later, by a person's resume or a continue, it gets them like any resumed session): whoever starts it wires what it hears through the per-session `SignalService::Subscribe(session_id, selector)` -- the subagents plugin subscribes the parent and the child to `sessions`, so they can talk (a subscription added that way neither forces `wake_on_injection` nor adds channel instructions, both fixed at start). That default does not force `wake_on_injection`: a signal is user text, which wakes an idle worker on its own (`wake_policy.hpp`), so `background_wake` keeps governing background results; a child whose task has finished wakes like any session (its task's result already went to its parent, once), and a busy session reads a message between its model rounds. The injection itself is exactly the `QueueInjectedMessage` path non-blocking subagent completions use (`InjectionQueue`, flushed at turn boundaries, the wake turn's user content is the signal).

**Producers are two families sharing one path.**

- *External channels* — named channels a producer registers through `core.signals`' external ingress: `RegisterExternalChannel({name, restricted/extended, signals}, source)` at startup, `DeliverExternal(channel, signal, content, meta)` per event (or `DeliverExternalTo(session, ...)` when an event belongs to one session: the same frame and rules, only that session's subscription matches, and "no subscriber" is an answer the producer acts on rather than a logged drop), `SetChannelInstructions`. The router validates names, enforces the allowlist, sanitizes meta and frames the content; the producer owns its transport, and the router knows nothing of it. At session start the router asks the channel's `ExternalChannelSource` to come up, so a subscription to a channel that cannot start is refused then, not left silent. The first producer is the `mcp` plugin: MCP stdio servers listed in `channels.json` join the `McpClientManager`'s map and lifecycle (shared processes, reaper, restart cooldown, lazy first start when a subscribing session warms the channel). Its wire contract is minimal and owned (the plugin's `signal_protocol.hpp`): the server declares `experimental: {"minimal/signal": {}}` in its initialize result, then pushes `notifications/minimal/signal` with `{signal, content, meta?}`; no acks, fire-and-forget. The stdio reader thread hands each notification to the plugin's glue, which decodes it (`ParseSignalNotification`) and calls `DeliverExternal` — never blocking, since it would stall response matching for every in-flight request. A channels.json entry whose server does not declare the capability is a FAILED CONNECT, not a silent tool-only server.
- *Internal* — `DeliverInternal(from, target, content)`: addressed (not broadcast) delivery into the target's `sessions` subscription, through the **`core.signals` service** (`agent/signal_service.hpp`, one of the services core provides under `core.*`, beside `core.session_support`, `core.permission_gate`, `core.project_trust` and `core.secrets`). The bundled **`signals-message`** plugin's `message_session` tool is the first consumer — the demonstration of the plugin-producer shape a timer or file-watcher plugin would reuse. It returns honest outcomes (delivered / NOT delivered with the reason / refused) rather than silent drops, because the sender is in-process and can react. Self-address is refused at the router as well as the tool: a signal that arrives without delay is the wrong tool for a self-reminder — that is a timer producer's job.

**Trust and framing.** Content is untrusted text in every mode — a restricted allowlist gates which SIGNAL NAMES exist, never what a signal says. Every delivered signal is wrapped in a provenance frame the model sees:

```
<signal source="ci" signal="build.completed" run_id="123">
build 123 passed
</signal>
```

Meta keys outside `[a-z0-9._-]` are dropped and values are escaped, so one attribute cannot break out of its quoted shape; the internal frame carries `from="<session id>"`. Each subscribed channel's `instructions` (from its initialize result, captured at connect) is appended to the session's system context alongside project context, so the model has the operator-reviewed framing before the first signal arrives.

**Restricted vs extended** is the operator's per-channel decision in `channels.json`: restricted (the default) declares a closed signal list, sessions subscribe per signal, and an undeclared name is a loud drop — that is the config-drift alarm; extended means every signal passes, sessions subscribe at channel level (per-signal selectors there would be theater), and the internal `sessions` name is reserved — `RegisterExternalChannel` refuses it (and the mcp plugin warns about a channels.json entry claiming it), because cross-session routing is not addressable by external config.

**Two-way is deliberately absent** (no reply tool, no permission relay): v1 signals are ingress only. A channel that wants replies exposes ordinary MCP tools — `mcp__<channel>__<tool>` — which the existing machinery already registers and gates.

## Session storage — SQLite

Built, in `src/server/session/`: `SessionDatabase` (connection, pragmas, migrations, lifecycle ops), `SqliteHistoryStore` (the `HistoryStore` the agent loop writes through), `SessionReader` (the read side `GetMessages` answers from), `message_codec` (`llm::Message` ↔ JSON: strict on fields, degrading on unknown block *types*) and `ulid`. The in-memory placeholder is **gone**, not retained as an option: keeping it would mean scrollback answered from memory for an open session and from SQLite for a closed one, so what a client saw would depend on whether a tab happened to be open.

**Stored-transcript forward compatibility.** The codec throws on wrong-typed fields (corruption or a writer bug — presenting the row as valid hides damage) but degrades an unknown block *type* to a readable placeholder TextBlock ("[unknown block type ... — written by a newer version]"), visible to client and model. One unrecognized block in a stored row used to make that row unreadable — bricking scrollback and resume on every older binary — which for a public release with mixed versions is an upgrade hazard, not a safety property.

**One connection, one mutex, every method locking.** An append is a sub-millisecond transaction against second-scale LLM turns, so serialising concurrent session workers costs nothing measurable and removes every intra-process locking question SQLite would otherwise raise. WAL plus `busy_timeout` still cover out-of-process readers. Expensive pure computation over caller data runs *outside* the mutex: an append's JSON encode happens before the lock is taken, a page's JSON decode after it is released, and the WAL checkpoint no longer rides the write path at all (`wal_autocheckpoint=0`; the registry's reaper thread checkpoints RESTART-style once every 200 appends — a PASSIVE checkpoint would backfill but never reset the log, which would grow without bound).

**Single writer is structural, not conventional**: opening a store takes an exclusive `fcntl` lock on `<db>.lock` (session database and `plugins.db` alike), records the holder pid in the file, and refuses startup with that pid named if another process — or the same process — already holds it. `fcntl` locks die with the process, so a crash leaves no staleness. Two live servers on one transcript would interleave appends with divergent in-memory working sets, which is worse than a crash; the lock file makes that state unrepresentable rather than merely unlikely.

- **`sessions`**: `id, parent_session_id (nullable, self-FK; left NULL everywhere since v17, to be dropped), name, name_source (migration v6: 'explicit' | 'default' | 'observer' | '' for pre-v6 rows), project_root, agent_preset, created_at, updated_at, forked_from_session_id (migration v7: fork provenance — a fork is a top-level peer, NOT a subagent; see § Session traversal)`.
- **`messages`**: `id, session_id, seq, role, content_json, token_count, discarded, created_at`, with `UNIQUE (session_id, seq)` — which is the `(session_id, seq)` index keyset pagination queries against. `discarded` is the rewind mark (schema v5): a discarded row is still stored but filtered out of every read — scrollback, resume loads, `MAX(seq)`, the picker's count — so all readers report exactly the ACTIVE transcript (§ *Session traversal*).
- **Who sent a task (schema v18).** `messages` gains `sent_by`: on a USER row another session's model wrote -- a child's task, at its start and at each continue -- that session's id (the launcher, or the ancestor that continued it); NULL for text typed at the session and for every earlier row. A fork copies it. The chat labels such a row `task from <sender>`.
- Keyset pagination for scrollback (`WHERE session_id=? AND seq < ? ORDER BY seq DESC LIMIT N`) — no `OFFSET` scans over a 1M-token history. WAL mode for concurrent read-while-write.
- **`token_count` holds the backend-reported output tokens for assistant messages and 0 otherwise.** There is no per-message input count to store: each turn's `input_tokens` already covers the whole history, so attributing it to one row would be fiction (see Token accounting).
- **Timestamps are strictly increasing within a process**, even when operations land in the same millisecond: the store issues `max(wall_ms, last_issued + 1)`. `updated_at` is the picker's sort key, and a tie would fall back to id order — random within a millisecond, since ids break same-ms ties with their entropy suffix. Drift from wall clock is at most one ms per operation.

- **Group titles (schema v14).** `groups` gains `title` and `title_source` (see "Run groups: a name and a title"); additive, every existing group backfills untitled.
- **Session management (schema v13).** `sessions` gains `launched_by_session_id` (the session whose *process* launched this run -- `MINIMAL_SESSION_ID` or `--parent`; `ON DELETE SET NULL`, deliberately not `parent_session_id`: a launched run is an ordinary, resumable top-level session the picker folds under its launcher), `group_id`, `origin`, `retention_class` / `retention_source`, `pruned_at`, and the last turn's outcome (`last_stop_reason`, `last_failure`, `last_result_json` capped at 16 KiB, `turn_count`, written at every turn completion, before the terminator). A new **`groups`** table holds run groups: a ULID key, a public `name` unique per home `project_root` (a collision gets the ULID's last four characters), `tool`, an optional unique `idempotency_key`, `status` (`running` until finished as `ok`/`partial`/`failed`, or `done` when the server closes an abandoned one), `output_path`, its own `retention_class`, and `deleted_at` (deleting a group deletes its members and keeps the row as the record). The migration is additive and backfills every existing top-level row as `keep`, so an upgrade expires nothing. Delete takes the session's child sessions and, unless kept, every run it launched, recursively (one launch edge since v17: a child is a launch link whose run joined its launcher's unit) and is refused while anything in the set is attached or busy (a detached, quiescent session -- a finished run before the reaper's TTL -- is closed first, as a resume closes it); the set is reserved in the registry first, which also closes the gap a concurrent resume could slip through.
- **Thinking blocks' provider record (schema v15).** A stored thinking block is `{text, producer?, provider_data?}`; `provider_data` is the producing provider's opaque string, stored as it left it. Before v15 the codec had two named keys for Anthropic's record (`signature`, written `null` when unset, and `data`); the v15 migration moves them into `provider_data` as a JSON object of the same keys (the shape provider-anthropic reads) and drops the `null`s; a block that already had `provider_data` (no writer ever set both) keeps it, and any string `signature`/`data` beside it stays where it is. It scans the `messages` and `compactions` rows that may hold a thinking block, a bounded chunk at a time inside the one migration transaction, and writes back only those it changed; a second run writes nothing. A `Migration` may carry such a `rewrite` step, run after its statements, for row changes SQL cannot express.
- **One link (schema v17).** A child session becomes a launched run that joins its launcher's unit: `sessions` gains `root_session_id` (the unit's top, `ON DELETE SET NULL`, indexed) and `depth` (1 = the top's own child; for everything else the root is NULL and the depth 0). The migration walks every parent chain FIRST -- a recursive walk from each row with no parent (or whose parent row is gone: it heads its own unit), while the parent edges still say which rows were children -- into a temporary table of (id, root, depth), then moves each child's `parent_session_id` onto `launched_by_session_id`, gives it its root's class with source `inherited`, backfills a pre-v13 child's empty `origin` as `subagent`, leaves `parent_session_id` NULL everywhere, and rebuilds `idx_sessions_retention` without the parent filter (every row is a candidate now). Every row and message survives. A new child's row gets the same at creation (`SessionLinks::child`: the store reads the launcher's root, depth and the root's class in the insert's own lock).
- **Run records.** A retention purge (`agent/retention_sweeper.*`, § *Session lifetime*) marks each expired session `pruned_at` -- itself only: a child session expires on its own clock since v17 -- in one transaction (a group's members together), removes the tool-output spill directories, then deletes messages and compactions in chunks; a purge cut short is finished on the next pass. The row is then the run record: resume and fork are `FAILED_PRECONDITION`, `GetMessages` answers an empty page with `pruned`, and cost history (cost-tracker's own store, keyed by id) is untouched -- it is a spend record, kept like the run record. Every purged or deleted session is then announced to the plugins (`SessionObserver::OnSessionDeleted`: the sweeper's purge and its run-record delete, `DeleteSession` and a group's delete), so per-session state a plugin persisted goes with it -- the subagents plugin's `/subagent-model` choice, the checklist plugin's list.

**`project_root` is per-session**, not global — it is the boundary for path confinement, @-mentions, `SuggestPaths`, and bash's initial cwd, and the session picker filters on it. The client supplies its cwd in `CreateSessionRequest`.

**Session naming, layered:**

1. **Core default, free**: name = the first user message *with text*, whitespace-collapsed and truncated to 60 code points (UTF-8-safe). Set in the same transaction as that append, only while the name is still empty — so an explicit creation name or a later observer-set name is never clobbered. A tool-result-only user message (e.g. an injected subagent completion) is not a name; the search continues with later messages. No model, no latency, no failure mode.
2. **Observer plugin (`auto-naming`, bundled but shipped disabled; `session-titler` before 1.2)**: async LLM titling after turn 1 through the session's own provider (~100 tokens), overwriting the default. Disabled by default (built `DISABLED_BY_DEFAULT`) because its whole job is to spend the user's tokens on its own initiative — enabling it is one edit. Its entire reach into core is ONE pull seam: the core-provided `SessionSupportService` (`agent/session_support_service.hpp`, provided under `core.session_support` before `Seal()` so a plugin claiming the name is a diagnosed collision), which hands out the session's own `LlmProvider` + model (from the shared `ProviderInstanceCache`, optionally overridden by a `<provider>/<model>` in `plugins.d/auto-naming.json`), a `SessionReader`, and `RenameSession` — which persists the name, updates a live session's in-memory name, and emits `SessionMetadataEvent` to the attached client. `RenameSession` refuses sessions whose `name_source` is `'explicit'`: a name the user chose at creation is a decision, protected the same way the free default's `name = ''` guard protects it. The plugin itself skips subagents (named by their task text) and any turn whose first seq is above 0 (a resumed or wake session is not this process's creation — retitling would spend tokens to overwrite an existing title). The observer callback only filters and enqueues; **one plugin-owned worker thread** does the rest (support-service lookup, transcript read, provider call, rename), so the observer dispatcher — shared with every other observer — never waits on a provider. Resolving on the worker is safe after the session is gone: `SessionSupport` falls back to the database row (and the shared provider cache) for a session already erased from the registry, which a one-shot headless turn does the instant it completes. On shutdown the plugin drops queued jobs and joins the worker, so at most one in-flight provider call delays exit; that join is safe because `main()` calls `SessionObserverRegistry::Shutdown()` right after `TerminateAll()` — draining the backlog and releasing every observer while `services`, `session_support`, and the session database (all declared after the registry, so destroyed before it) are still alive.

A local summarization model (BART/ONNX) was considered and rejected: domain mismatch (`bart-large-cnn` is trained on news prose, emits multi-sentence extractive summaries rather than short titles, and has never seen a code-bearing chat transcript); dependency weight (~400M params — roughly 1.6 GB fp32, ~400 MB int8 — plus ONNX Runtime or libtorch, a *second* inference stack, in a project whose first goal is low footprint and which rejected far lighter dependencies); and redundancy (the configured provider does it better in-domain with zero new dependencies, and is already fully local when pointed at llama.cpp).

Names are therefore mutable after creation; `SessionMetadataEvent` notifies attached clients so tab labels and the picker refresh.

**Run groups: a name and a title.** A group's public `name` is a slug people type and scripts parse (`--group review-main`, `group create`'s `<ulid> <name>` line), so nothing changes it but `minimal group rename`. What lists show is its **display title** (`groups.title`, schema v14), falling back to the name when there is none: the picker's group row shows the title alone (its filter still matches the name), the CLI shows `Title (name)`, and a member listed in another project says `part of <title>` (`part of <title> (<name>)` in the CLI), or the name when the group has no title. `title_source` follows `sessions.name_source`: `''` never titled, `'observer'` generated, `'explicit'` the user's (`minimal group create --title TEXT` or `minimal group title GROUP TEXT`; `""` clears it and still counts as the user's choice; both ends validate it with `common::NormalizeGroupTitle`). A generated title is written only while `title_source = ''`, in the SQL itself (`SetGroupTitleIfUntitled`), so a group is titled once and a user's title is never replaced; a generated title does not touch `updated_at` (it is not activity). The seam is the same `SessionSupportService`: `GroupOfSession` (the group, whether it was ever titled, and its first member -- the earliest-created top-level session) and `SetGroupTitle`. `auto-naming` titles a group when one of its members finishes its first turn and the group was never titled, from the first member's first message -- reusing that member's own title when it is the session just titled, so the common case (`--group new:` with its first session) costs no extra call. A failed try is not repeated for each later member.

**Run groups: plugin options, generic core storage.** A group carries the plugin options every member's run inherits (`groups.plugin_options`, schema v16: a JSON object, plugin name -> that plugin's options, in `CreateSessionRequest.plugin_options`' shape). Core stores them, validates them on the terms a run's options get (`agent::ParsePluginOptions`: the plugin must have registered a round gate -- the only reader there is -- and each value must be a JSON object), and passes them on; it never reads a key. At launch (`session_launch.cpp` `ApplyPluginOptions`, create and resume alike) a run's options are its group's, then its own `--plugin-option` folded over them key by key (`session::MergePluginOptions`: the run's `PLUGIN.KEY` wins; a run's own option may not be `null`); a group whose options name a plugin no longer loaded refuses the start rather than drop the limit, and removing them (`--unset`, all-`null` values) needs no loaded plugin. A deleted group's options are inherited by no one. `UpdateGroupRequest.plugin_options` folds changes the same way inside one store transaction (`UpdateGroupPluginOptions`; there a `null` removes a key and a plugin left empty is dropped), so two concurrent changes both land. Options are per stream like every run option: a run takes its group's when it starts or resumes, never mid-run. The first consumer is cost-tracker's `group_max_usd`, which sums the group through `SessionSupportService::GroupMembers` (the top-level members, pruned ones included; `nullopt` means "cannot say", which a budget refuses on) and each member's subagent subtree.

**Schema versioning**: `PRAGMA user_version`, with an ordered migration list applied in a transaction at startup. A database *newer* than the binary understands is a fatal startup error, not a best-effort open. All pending migrations share one transaction, so a failure part-way leaves the schema exactly as it was opened rather than half-applied.

**Atomicity**: each `AppendMessage` is one transaction covering the discarded-tail reclaim, the insert, the default-name set, and the `updated_at` touch. A crash therefore leaves an exact prefix of the ACTIVE transcript, never a torn row (§ *Session traversal*). `synchronous=NORMAL` under WAL makes that guarantee against *process* death, not power loss — the right trade for a local single-user tool.

**Who mints a session id.** The database, not the RPC layer: it is the only party that can guarantee uniqueness across restarts. So `CreateSession` inserts the row first and takes `session_id`, `created_at` and `updated_at` from it. That ordering has a consequence worth stating — if constructing the `Session` then fails (unknown preset, unregistered provider kind), the row is **deleted** before the error is returned, or every preset typo would leave a message-less session in the picker forever.

**Resume.** `CreateSessionRequest` carries an optional `session_id`; set, it means *resume that stored session* rather than create a new one. The contract: the stored row's `name` and `project_root` govern and the request must not send its own (refused, not ignored — the client already has both from `ListSessions`); `run_mode` still applies, being a property of the client. `agent_preset` and `model` may be named and replace the stored ones durably — the way back into a session whose stored preset was deleted since (the TUI's refused-resume tab retries on its next message with whatever `/agent` or `/model` was staged). A child session resumes like any other, at its stored place in its unit (launcher, root and depth come from its row; only a pruned run record is refused); an open session is closed and revived when it is detached and quiescent, and refused when it is attached or busy. A failed resume never deletes the row — the asymmetry with fresh creation, whose just-minted row is rolled back.

The load path depends on whether a compaction checkpoint exists. **With one** (the session compacted while alive), resume loads `[checkpoint summary] + SessionReader::LoadAfter(boundary_seq)` — the working set the live session had, with no summarization call and a load proportional to the kept context rather than the transcript (see *Context compaction* for why: re-summarizing a transcript beyond the model window was not merely costly, it could not converge). **Without one**, the load path is `SessionReader::LoadAll` — the one read allowed to materialize a whole transcript, ascending by seq, one-shot, because the loop's working history is what gets sent every turn and a resumed session must hold it exactly as a live one does. Either way `AgentLoop` takes it as a constructor-seeded history, so "ran a turn before seeding" is inexpressible, and the store never sees it again: appends continue at `MAX(seq) + 1`, which is also what the store's `last_appended_seq()` initializes from — a store that assumed "started empty" would restart the seq accounting at -1 while SQL kept assigning the real continuation. Seeded history seeds the compaction trigger too (`TokenAccumulator::SeedOccupancy` with the same bytes/4 roughness the compactor's fallback uses, and like it, estimate-only: cumulative totals are never touched), so a resumed session over the trigger compacts *before* its first provider call instead of failing it.

One stored shape is not provider-valid: a transcript torn mid-tool-sequence — a cancel leaves denial results, but a process killed between the assistant append and the results append leaves an unanswered `tool_use`, a hard 400 on both wire formats. Resume persists one synthesized user message of error `ToolResultBlock`s for the unmatched calls (never a rewrite of the stored tail) before the session starts, so the transcript stays an exact, valid prefix.

**Ids are ULIDs** — 48-bit millisecond timestamp plus 80 bits of randomness, 26 Crockford base32 characters, so they sort by creation under plain string comparison and read chronologically in logs. The random half comes straight from `std::random_device`: seeding a PRNG from one draw would cap the real entropy of all 80 bits at the seed's width, and a same-millisecond collision is a `PRIMARY KEY` failure thrown out of `CreateSession`, not a cosmetic problem.

## Session traversal — rewind and redo

The user can cut the conversation back to any previous user turn and re-enter an edited prompt (`RewindRequest{target_seq}` on the bidi stream), or restore what a rewind cut away (`RewindRequest{redo}`). This is time-travel with a **cursor, not a branch tree**: one cut position per session, which keeps every linear-transcript invariant — keyset pagination, `MAX(seq)` seq assignment, the contiguous-suffix invariant behind compaction checkpoints, the torn-tail resume repair — true over the ACTIVE set without any reader learning about trees. What this defers is going *back to the abandoned branch after* forking; that needs parent pointers, is additive (the active set is a degenerate branch), and is on the Deferred list.

**A FORK is the branch that leaves the session alone** (`ForkSession` RPC, store v7): a new **top-level peer session** whose store is seeded with a verbatim-seq copy of the source's active transcript **as it stands now**, with no tail trimming: a tool round is persisted as one unit (`AppendRound`), so the store never holds a half-run round to cut. `ForkSessionRequest.instruction`, when set, is submitted as the fork's first user turn, so fork-and-diverge is one step (the client's `/fork [instruction]`). There is no fork-into-the-past: picking an earlier point wants a dedicated view, not a raw seq. The source is untouched and stays live, which is what makes "fork now, try another model/plan, keep whichever line wins" the *cheap* shape of a model switch: the borrowed model pays one cold-cache read on the fork, and the original never advances, so there is no return leg at all — unlike an in-session per-turn borrow, which pays cold-cache on both legs (§ Per-turn overrides). The new row carries `forked_from_session_id` — provenance, deliberately **not** a launch link: a fork is a top-level session from birth, its own unit, whatever its source (a child session forks like any other). One store transaction does source validation (exists, not a run record), the row mint, the copy, and the checkpoint copy: `compactions` rows ride along verbatim (no renumbering needed because seq spaces are per-session), and the fork seeds its working set via the ordinary resume path (`params.resume = true` → `LoadResumeSeed`, occupancy reseeding, pre-first-call compact — all inherited). Verbatim seqs are load-bearing: the contiguous-suffix invariant, keyset pagination, and `MAX(seq)+1` appends all work from any starting point, and keeping the source's numbers is what makes the checkpoint copy a byte-identical ride-along rather than a renumbering hazard.

**The cut lands BEFORE a user message** — the edit-your-previous-prompt model. The target must be an ACTIVE, text-bearing `User` message: tool-result-only `User` rows (injected subagent completions) and assistant rows are not positions a human can re-enter a prompt at, and a user-turn boundary never splits a tool-call pair, so no snap rule is needed. Validation reads through `SessionReader`, which filters discarded rows — so a rewound-away position reads as absent, and **rewinding into a discarded branch is refused by construction**.

**A STEP BACK cuts one model step instead of a whole user turn** (`RewindRequest{step}`, the client's `/back`): the cut lands before the newest ACTIVE assistant row, which the server resolves itself (`TranscriptRewinder::StepBack`, a newest-first page scan) — the client never names a seq, so a trimmed scrollback window cannot misdirect it. It drops a bad reply or tool call together with everything after it (its tool results, late completions) while keeping the prompt that led to it. An assistant boundary never splits a tool-call pair either — the results follow their `tool_use` — so it needs no snap rule; it is the same discard mark as a rewind, so redo restores it and the next append forks it away. The transcript then ends in a user message the model has not answered; that is the user's chosen position, so a successful traversal clears the steering sweep's natural-stop gate and no provider call fires until the next prompt.

**Discard is a mark, not a delete — the mark is what makes redo possible, and the fork is what makes it finite:**

- **Rewind** marks every active row with `seq >= target` discarded (one transaction; `message_count` recomputed over the active set in the same transaction). The rows survive.
- **Redo** clears the marks — valid only while they still exist. Both the transcript and the working set come back: the store's restored rows join the loop's history WITHOUT being re-appended (`AgentLoop::RestorePersisted`, resume's seed shape applied to a live loop).
- **The fork**: the first append after a rewind reclaims the marked rows — and the reclaim rides `AppendMessage`'s own transaction, so the branch discard is exactly-once with the turn that replaces it. A crash before that transaction keeps redo alive; a crash after it leaves the fork standing; a redo attempt afterwards answers "nothing to redo". Reclaiming inside the append (rather than at the rewind or at a turn boundary elsewhere) is also what guarantees the append's `MAX(seq)` reads the active transcript, so the new branch **continues the active seq space** (`UNIQUE(session_id, seq)` is the backstop) instead of landing above rows the user rewound away. A resume of a session rewound-but-not-yet-forked loads the active prefix, and its first append performs the same reclaim.

**The memory half is two shapes, decided by the checkpoint boundary:**

- Cut **above** the boundary — `AgentLoop::TruncateAfter` drops the tail from `history_`, re-seeds the occupancy estimate (a stale count describing discarded turns would fire the compaction trigger early), and drops pending subagent completions, which answer turns that no longer happened. The summary survives: it still describes only kept turns.
- Cut **at or below** the boundary — the summary over-covers turns that did not happen, but dropping it wholesale would also lose the still-active turns BELOW the cut that it summarized. So the working set is **rebuilt from the store's active prefix** (`AgentLoop::ReseedFromStore`) — the resume-shaped cost, bounded by the active prefix, paid only on a user-invoked rewind under a compaction boundary — and the checkpoint (the cached view being discarded) is cleared, `/clear`'s rule.

**`/clear` wins.** `/clear` drops the view, and a traversal cuts the view, so none brings back what came before the clear (`WorkingHistory::cleared_before`, the active tail's successor at the clear): a rewind to a message before it is refused ("cannot rewind to a message before /clear"), a step back stops there ("nothing to step back since /clear"), a rebuild under a compaction boundary loads only the rows after it, and a redo of a tail a rewind cut before the clear is refused until the next append reclaims that tail. Refused rather than clamped: landing anywhere but the message the user picked would surprise either way. The line lives in the live loop only; a resume loads the whole active transcript, as it does after any `/clear`.

The store operation runs BEFORE the memory operation: a crash between the two leaves the durable active set ahead of the working set, which the resume path reconstructs as exactly what the user asked for. The reverse order would let the next append land on top of rows the user rewound away.

**Dispatch reuses the mutating-command path**: `SubmitRewind` queues on the same work queue as turns and commands, so the rewind runs on the worker at a turn boundary — never between a `tool_use` and its `tool_result` — and queue order IS the semantics: a turn queued behind a rewind forks the rewound branch, which is what "editing your previous prompt" means. Refusals (invalid target, malformed request, backlog full; a child session is not refused -- a person in its tab may rewind it like any session) are answered with an `ErrorEvent` on the wire, never silence; success emits `SessionRewoundEvent{truncated_to_seq, active_last_seq}` so the client trims scrollback and clears streaming state. It is deliberately **not a `/-command`**: it mutates durable state and needs the store, the reader, the loop and an event in one orchestration that only `Session` has — and the natural affordance is a control on a message row, not a typed command.

**Not restored, by anything core: files.** Rewind is conversational. File-state checkpointing is a plugin's job (shadow git), and the seam it needs already exists: tool invocations carry seqs (`OnToolExecuted`, `TurnSummary` bounds), and `SessionObserver::OnSessionRewound` fires on the ordered observer thread with the cut. The plugin maps its file snapshots to those seqs and restores at the cut; whether rewind touches files at all is that plugin's confirmation flow, not the protocol's.

## Subagents

A subagent is **the same `Session` entity as a top-level conversation** — same message model, same `OpenSession` stream, same tool/permission/command plumbing, shown as a member in its unit's tab (or popped out into a tab of its own). What distinguishes it is ONE link -- a launched run (`launched_by_session_id`, origin `subagent`) that joins its launcher's unit (`root_session_id`, `depth`) -- plus ownership while its task runs, not a different type. "Subagent" is the plugin's word; core says *child session*, *launched run* and *owned*.

**One link (design B).** Every run another session started is a launched run: a `minimal run` its process started (`MINIMAL_SESSION_ID`, `--parent`) and a child session its model started through `core.child_sessions` alike. A child also joins its launcher's **unit**: the store records, at creation, the unit's top (`root_session_id`: the launcher's root, or the launcher when it tops one) and the child's depth under it (1 = the top's own child); everything else -- a top-level session, a `minimal run`, a fork -- tops its own unit (no root, depth 0). Fixed at creation, so a continued or resumed child keeps its place, the depth limit holds across both, and a unit's subtree is one indexed read (`idx_sessions_root`). Once its task is done a child is an ordinary session: resumable (a person's resume of it runs under no ceiling -- the person is the authority), forkable, rewindable, listed and folded under its launcher like any launched run, with its own retention -- its root's class at creation, source `inherited`, then its own clock and its own `/retention`. A delete takes a session's child sessions with it always and the runs its process launched unless asked to keep them (`keep_launched`); a run group gathers the runs of one task across projects.

**Ownership is runtime only.** A child is **owned** while a task runs in it -- by its launcher for the task it starts with (`SessionParams::owner_session_id`), by whoever continues it for a later one (`Session::BeginTask`) -- and ends when that task's turn ends (`FireOnTurnFinishedOnce`, every exit path). Owned, it is exempt from the initial-attach guard, holds its owner busy (`SessionRegistry::ChildCount`/`OwnedBy`, the reaper's quiescence rule) and takes a slot in its owner's count. Nothing of it is stored, and it can be set only through the in-process seam. **Terminating a session terminates what it owns, and theirs** (`SessionRegistry::AfterTerminated`, after the session's own teardown, so it starts no more): an owned task has nobody to report to once its owner is gone. A run it launched but does not own -- a `minimal run` its bash started, a child whose task has finished -- is left alone.

**Launch announcements.** `SessionLaunchedEvent{session_id, launched_by_session_id, root_session_id, depth, title, agent_preset, owned, focus}` goes to **every live session above the run in its unit** -- its launcher, that one's launcher, up to the root (`SessionRegistry::AnnounceToLaunchers`, over the store's `LauncherChain`) -- so the root's tab knows its whole subtree; a run outside any unit (a `minimal run` naming a live launcher, `owned` false) reaches its launcher only. A client attached to several of those streams dedupes by `session_id`. `SessionLaunchEndedEvent{session_id, launched_by_session_id, root_session_id, stop_reason, session_ended}` follows the same streams when the owned task ends (`session_ended` false: the child stays open) and when a launched session is terminated -- closed, reaped, or ended by the cascade (`session_ended` true; not at server shutdown, which closes every stream anyway, nor when a resume closes an idle session only to reopen it). Attaching to an **owned** run is the client's obligation; one that is not owned has a client of its own.

**Listing sessions.** `ListSessions` is one keyset-paged query (`kSessionsPageSql`, ordered `updated_at DESC, id ASC`) whose filters all apply in SQL before the page is cut: `project_root`/`include_all_dirs`, `roots_only` (folds a launched run -- a child session included -- or a group member under its launcher or group in its own project), `children_of` (the runs a session launched, its child sessions among them, across projects), `root_session_id` (one unit across projects: its top and every row under it -- a unit's tree paged in one listing instead of a `children_of` walk per level), `group_id`, `include_pruned`, `live_states`, `outcomes` (the stored last-turn outcome: none, done, failed, cut off -- the same reading as a group's `failed_count`) and `agent_presets`; OR within one filter, AND across them. A row's `child_count` counts every run it launched and `launched_count` those outside its unit (what a delete takes only when asked). The server fetches one probe row past the page and answers `next_cursor` (the last row's `(updated_at, id)`) only when more rows match, so a client pages by the cursor, never by a page's length. Every row carries `live_state`, read from the registry rather than the store: `NOT_LIVE` (a stored row), `IDLE`, `RUNNING` (the worker busy: a turn, a queued command or a compaction), `WAITING` (an open prompt in the session's `PendingRequests` -- the same set a reattaching stream is replayed -- with `pending_prompt_kind` naming it: `permission`, `confirmation`, or a plugin prompt's kind), or `ENDED` (a child session no longer owned -- its task done -- idle and still open; a person's turn in its tab reads `RUNNING` or `WAITING` meanwhile; a terminating session leaves the registry first and reads `NOT_LIVE`). The live-state filter is the registry's half of the query: the handler reads every live session's state once (bounded by what the process has open), hands the store the matching ids (and, for `NOT_LIVE`, every live id to exclude), and describes the page's rows from that same reading, so a row never contradicts the filter that let it through. Client plugins reach it through `ClientApi::ListSessions` (`SessionQuery`, the filters a view has a use for); there is no "every page" call on the SDK.

**The status watch.** `WatchSessions(WatchSessionsRequest) returns (stream SessionStatusEvent)` streams one scope's members' live status -- a **unit** (`root_session_id`: a session that tops its unit, and every session under it) or a **run group** (`group_id`: its members in any project, and every session under each) -- so a client knows a member three levels down waits for an approval without a stream to it or to anything above it. Status only (`SessionStatus`: where the member sits, its labels with the preset's display name beside the key, `live_state`, the oldest open prompt's kind and `request_id`, paused, when it opened and ended, `removed`); no transcript content -- a client attaches the member to see or answer, and the attach replays the prompt. It asks the access a listing of the same sessions does (both are cross-project; a watch is read-only), and refuses a scope it cannot name: no scope or an empty id `INVALID_ARGUMENT`, an unknown root or group `NOT_FOUND`, a deleted group `FAILED_PRECONDITION`, a session under another unit's top `INVALID_ARGUMENT` naming that top. A resumed child carries its unit top's group, as a started one carries its launcher's.
- **The hub** (`agent/session_status_hub.hpp`, owned by `SessionRegistry`) routes changes; it does not hold status. Every session joins it in the same locked section that makes it findable (`PublishSession`) and leaves it when it leaves the registry (`TerminateReserved`, `ReleaseForResume`; a resume rejoins), keeping where it sits (root, depth, launcher, its group -- a session under a group member takes its top's) and, once ended, when and under what labels -- for a bounded while (`kStatusEndedRetention`, `kStatusEndedMax`; never one a watcher has yet to be told ended), so a watch opened just after a member ended still shows how it ended; older history is `ListSessions'`, and an ended member aged out is simply left out of later snapshots. `UpdateGroup` regroups the live sessions it adds and every session under them, and a delete or a retention purge (nothing reopens either) forgets them (`removed`).
- **Transitions.** Each session carries a notifier (`SessionParams::status_changed`, holding the hub weakly): `Session` calls it after its status-moving events are published (turn started/completed, a turn queued or cancelled, metadata -- name, preset, model, pause) and at the worker's own idle edges, and `rpc::FinishSessionWiring` hands it to the session's `PendingRequests`, which calls it when a prompt registers, is answered, withdrawn or released, and at shutdown. A notification marks the member changed for every watcher whose scope holds it; the watcher's own thread then reads the member's status exactly where `ListSessions` reads `live_state` (`SessionServiceImpl::ViewOf`), so a watch and a listing never disagree and a burst of transitions costs one read. A change that reads the same as the last one sent is not sent again, and a member caught leaving (out of the registry, its `Left` not yet in) is not sent until it is -- then with when it ended and its last labels.
- **Order and bounds.** The first message is a snapshot of the scope (live members first, top down, then the most recently ended; past `kStatusWatchSnapshotMax` it is `truncated`); then one `SessionStatus` per changed member, oldest change first, each member once however often it changed. The snapshot is read under the hub's lock when the watch's first batch is taken; nothing is queued for the watch before that and everything after, so no change falls between the snapshot and the changes that follow it. **A slow watcher never blocks a session**: the hub's lock is a leaf (publishers notify under their own locks), and each watcher's queue holds distinct members up to `kStatusWatchQueueMax`; past it the queue is dropped whole and the watcher gets one `SessionStatusResync{overflow}` followed by a fresh snapshot. A watch counts as an attached client while it streams, ends when the client cancels or the server's gate closes, and leaves the hub then.

**"Stopped" is uniform**: a session is stopped when its agent loop produces an assistant turn with `stop_reason == end_turn` and no pending `tool_use` — the same condition that means "waiting for the next user message" at top level. For an owned task, that moment is also completion, and the final assistant message's text is the result.

**Core holds the mechanism, the `subagents` plugin the policy.** A child session is started -- or given a new task -- through one core service, `core.child_sessions` (`agent/child_session_service.hpp`, header-only SDK; `ChildSessions` implements it), and nothing else in core knows what a subagent is for. Disabling the bundled, enabled-by-default `subagents` plugin is the off switch: no `spawn_subagent`, no children.

- **What core does inside `Start(ChildSpec)`** -- everything that makes a child attached and run, in order (`ChildSessions::Prepare` is the half `Continue` shares): resolves the child's preset for the parent's project, with the model rule (the caller's explicit `model` wins; else the preset's own `model:`; else the caller's `default_model` when it resolves; else the parent's model -- the one its turn runs on, a per-turn fallback model included), and reads the caller's `system_prefix_prompt` (`prompts/<name>.md`, verbatim; unreadable refuses the start), the prefix the child's prompt opens with, kept by name on its row; hands the plan to the caller's `prepare` (which may refuse, or rewrite the seed); activates the tool-source members (one that cannot come up refuses the start -- a child never starts crippled); mints the row as a launched run of the parent with `SessionLinks::child` (the store derives root, depth and the root's retention class in the same locked insert) and rolls it back if the session cannot be built; builds the session with the parent's run mode (the **stance**, below), the caller's withheld tools, the parent's group and run options, the advisor only when `permissions.advisor_inherit` says so, and starts it OWNED by the parent; announces it (`SessionLaunched`, `owned`, its `focus`) to every live session above it -- the client's attach obligation starts there; calls `on_started`; and submits the task as a **seeded turn**. `on_finished(ChildOutcome)` fires exactly once for every child `Start` returned, on every exit path (`ChildOutcome` is `TurnResult`'s public part: stop reason, final text, `turn_result`/`turn_failure`, the error with its transient flag, `hit_max_turns`), right after the task's end is announced (`SessionLaunchEnded`). A refusal is a `ChildStartError` kind plus a detail; core logs the operator's reason and the caller words what its model reads, so core's text never says "subagent". `Terminate(child_id)` ends a child (children only: a session that tops its own unit is never touched), and what it owns.
- **`Continue(child_id, ChildSpec)`** gives an existing child a new task, the spec meaning what it means for `Start`. **Authority comes from the store**: the caller must be the child's launcher or a session above it over the launch chain (`LauncherChain`) -- never a sibling or an unrelated session (`kNotLaunchedHere`); an unknown id is `kUnknownSession`, a session that tops its own unit `kNotAChild`, a run record `kPruned`, a child whose task is running `kBusy` (a person's turn in its tab is not: the task waits behind it). A **stored** child is reopened first through the resume path (`agent::Launch` with `LaunchRequest::child`: its stored launcher, root and depth, the task's preset and model, the caller's run mode, the starter's withheld tools, the advisor by `advisor_inherit`); a live one takes the caller's run mode for the task. The task then runs OWNED by the caller (`BeginTask`), is announced like a start, and is submitted as a seeded turn carrying a `TaskSwitch` -- the resolved preset and the model (the prefix is the child's own, from its start: a continue's spec names none that is read) -- which the child's worker applies before the turn, sticky like `/agent` and `/model` (`ApplyTaskSwitch`, persisted): **a different preset switches the child to it**, in the same context (explore, then build to fix; the prompt cache restarts, accepted). `PlaceOf(session_id)` answers where a session sits (root, depth), live or stored, for a caller's limits.
- **A person in a child's tab** works as in any session. What they type passes the same turn checks (below); every command runs, `/agent`, `/model` and `/clear` included, since commands are a person's channel, never a model's, and a child's role is its own preset anyway; and an idle child can be rewound and continued. Nothing typed is dropped: a command or turn queued behind the task runs when the task ends, and `Session::Terminate` answers what it takes off the queue (`AnswerUnrunWork`: a `CommandResult` error per command, `TurnCanceled` per turn, queued or steered and not yet flushed, an error per rewind). A later turn never reaches the parent: it already holds the task's result, and nothing about it changes when the child is rewound.
- **Role and stance -- what a child takes from its parent**: a session's **role** is its preset's tools and rules, and it is **never inherited**: a child runs under its own preset, resolved with the operator's config like any session's (a project-local preset only narrows, as anywhere), and its `ToolExecutor` holds that preset's rules and nothing of its parent's -- no rule, tool list, tool-source member, skill or withheld tool. A read-only orchestrator must be able to start executors that write; any model in which a child is bound by its parent's limits breaks that, and forces a parent to hold privileges it never uses just so a child may. The **stance** -- the operator's config and kill switches (every preset resolves with them anyway), the run mode the user picked, allow-only and bypass included -- governs the whole run, so a child **inherits** its parent's run mode as it starts (`SessionParams::run_mode_override`). **Grants are the unit's, not the parent's**: a grant is a person's approval of one thing for the run, and every session of the unit holds what was approved in any of them (§ *Consent scoping*); it only answers an ask the child's own rules raise, never lifts one of them. What a child may do therefore comes from trusted definitions -- the parent preset's allow-list, the spawn permission per target, the child preset's own rules -- never from the parent model's permissions; whether a parent may start a given child at all is the caller's permission to decide before it calls `Start` (the `subagents` plugin's, below).
- **Withheld tools**: `SessionParams::withheld_tools` (copied into `LoopConfig::withheld_tools`) are declared tool names a session is never offered (`OfferedToolDefinitions` strips them, by declared name so an alias goes too) and may not run (`ToolRound` answers a call with "not available in this session" before any gate or hook). A session property, so no preset -- and no later `/agent` -- buys them back. The caller names them per child (`ChildSpec::withheld_tools`); a parent's are its own. The plugin withholds `spawn_subagent` from a child at the deepest level allowed; it replaces the old `AgentPreset::is_subagent` strip.
- **Seeded turns**: the task is submitted with `Session::SubmitSeededTurn`, a per-turn flag (`QueuedTurn::seeded`) meaning "another session's model wrote this". A seeded turn skips what exists for a user prompt -- `core.user_prompt_submit`, the turn gates, `@`-mention expansion -- because the starter already decided to send it, and blocking it would strand a caller waiting on a completion the child is forbidden to produce. It replaces the per-session `parent_session_id.empty()` checks: these seams ask who wrote the text, not whether the session has a parent. Text a person types into a child's tab is a user prompt like anywhere -- its own turn passes the hook, the turn gates and mention expansion, and text steered into the child's running seeded turn passes the steering hook and the turn gates, as a continuation (a seed is never steered, so the steering gate checks every user text it sees). The hook's payload carries `launched_by_session_id` and `depth`, so a hook can treat a child's prompts differently.
- **Channels**: core gives a session that starts owned (a child's start) none of the default signal subscriptions (`SignalService::AddDefaultSubscription` applies to every other session, a resumed child's included -- a person's or a continue's reopen); whoever starts a child wires what it hears, through the per-session `SignalService::Subscribe(session_id, selector)`.
- **Known gap, unchanged**: a model can start `minimal run` from bash; that run is a launched run, not a child: it inherits no stance and passes no spawn permission.

**The `subagents` plugin** (`plugins/server/subagents/`) owns every policy about children:

- **The tool**: `spawn_subagent(agent_preset, task, session_id?, blocking? (default true), max_turns?, model?)` -- one operation, run `task` on `agent_preset`, each field meaning the same for a new child and a continue. `agent_preset` (required) is the preset that runs the task; `task` is the brief, or a node preset's input; `session_id` continues that child (live or stored, through `ChildSessionService::Continue`) instead of starting one; `model` omitted is "the default model for subagents" in both cases (below). Its preset-scoped definition builder lists the presets this preset may spawn, carries a JSON-schema `enum` of exactly those names on `agent_preset`, and gives `task` one form per spawnable node preset: an `anyOf` **on the property** (never at the schema's root: a provider takes a tool's parameters as one object schema) of the plain-text brief and each node preset's input schema, titled with its name, while the forms fit a byte budget -- past it the preset is noted as taking JSON, and a call that does not match is answered with its schema. A node preset's output schema is not listed: its answer is JSON, said in its listing line. The description names no config file, key or plugin, and refers to the tasks plugin's wait tool by reference (`{tool:wait_task}`), which degrades to its plain name when it is not loaded.
- **Which targets**: the spawn permission below, nothing else -- a preset lists the presets it may start as its `subagents` entry's `permissions` in list form (`[explore, research]`: those allowed, every other denied). With every target denied (`[]`, `deny`, a list naming no existing preset) the builder withholds the tool (the same fail-closed rule as the skills plugin withholding `skill`). The gate refuses a denied target before a child row exists; `agent_preset` is always named (there is no default), and a continue switching a child to a preset passes the same gate. The SAME bound rules drive the description and the `enum` (every preset not denied), so the two surfaces cannot drift.
- **The spawn permission, per target preset**: the plugin's permission model claims `spawn_subagent` and answers by the target (`agent_preset` -- for a continue, the preset it switches the child to: a switch is gated exactly as a spawn of that target). The slice (`plugins.d/subagents.json` `"permissions"`, or the preset's `subagents` entry's `permissions`) is a mode, `{default, targets: {<preset>: mode}}`, or a list of the targets allowed with every other denied (`"*"` in it: every preset allowed as the plugin's default, below the operator's rules, since it names none). Unset, each start `ask`s, naming the target. A **trusted** (operator or bundled) preset's rule replaces the operator's for the same target or default -- so a target its list names starts unasked even where `plugins.d` asks or denies: the preset file is the operator's own word on what it may start -- and a **project-local** preset's only narrows: a repository's file may name children, never grant them. An approval names the target (`spawn subagent (<preset>): <task>`, `continue subagent (<preset>) <id>: <task>`), and offers no grant: each start is one decision. Oversight stays few and meaningful -- frequent prompts push users to bypass rather than review -- so the default asks only where a definition cannot vouch.
- **Limits**, in `plugins.d/subagents.json`: `max_concurrent` (default 4) tasks per owner, `max_depth` (default 1: a subagent spawns nothing) and `max_per_run` (default 8, the tasks running under one unit, enforced once `max_depth` > 1). Counted in the plugin's own in-memory `SpawnTree` per owner and per unit root: an admission is checked and counted in one critical section, before the child exists (or is reopened), and released when its turn ends or its start fails -- parallel dispatch runs sibling spawns concurrently, and which sibling wins is genuinely nondeterministic; only the COUNT is guaranteed. **A continued child takes a slot like a new one.** Where a child sits comes from core's record (`PlaceOf`), never the plugin's memory, so the depth limit holds however a child was reopened: a new child sits one below the caller; a continue at the child's own depth. Over-limit spawns are an **error result** the model adapts to, never a queue.
- **Model**: the call's `model`, else the session's `/subagent-model` choice (kept in the plugin's storage, keyed by session id; a fork does not carry it; dropped when the session is deleted or purged, `ModelChoicesObserver::OnSessionDeleted`), passed as core's explicit model; the plugin's `default_model` rides as the fallback core uses only when the preset declares none -- the same chain for a continue, which switches the child to the model it resolves to.
- **Prompt**: `prompts/subagent.md` (the harness convention: "you are in subagent mode; you'll be given a task; when done or the task is impossible, summarize for the parent"), is the `system_prefix_prompt` the plugin names; core reads it at each start, reopen and `/reload` of the child. The seed is the task plus its round budget (a child that cannot see its limit cannot pace itself).
- **Node presets as children**: when the target preset's `node` options declare `input_schema` (read through the node plugin's exported contract, `minimal/ext/node/contracts.hpp`, service `node.contracts`, `USES node`), its `task` is a JSON object, checked against the schema in `prepare`; text holding one is read leniently (surrounding blanks, a markdown code fence, comments). Prose, or an object breaking the schema, refuses the start at once with the violations and the schema, so the model can retry; a JSON task for a preset without an input schema is refused too. The seed is the input JSON alone, as a `minimal run` of the node gets it (the node's own input gate does not see a seeded turn). The child's `submit_result` value is the result; `report_failure` is a failure. The run's label is the preset's name. Without the node plugin no preset is a node.
- **Blocking mode**: the child's own worker runs its single turn while `execute()` waits on `on_finished`, polling the parent's cancellation (`Terminate` on cancel), so a failure unblocks the parent exactly like a success. A child whose turn failed hands its parent the error's message and whether it was transient -- as the spawn's error result, or a non-blocking child's `<task-result status="error">` -- so the parent model can tell "spawn it again later" from "don't". The launch carries `focus`, since the parent is stuck waiting anyway: the TUI shows the child in place when the user is looking at its launcher (`tree.follow`, § *TUI layout*).
- **Non-blocking mode**: `execute()` returns an acknowledgment immediately; on completion the plugin stages `<task-result>` through `ToolContext::schedule_injection`, flushed by the parent's worker **at a turn boundary** — injecting truly out-of-band could land a `User` message between a `tool_use` and its `tool_result`, a hard 400. This is *the* deferred-completion mechanism — background bash (§ Background execution) rides the same `InjectionQueue` on `SessionChannels` — and if `background_wake` is set, an injection landing on an **idle** parent runs a seedless turn. A non-blocking child is also one of its parent's **background tasks** through `emit_task_event` (`STARTED` once the child exists, a terminal state -- `completed`, `failed`, or `killed` for a cancelled child -- just after its result is staged; id = the child session id -- for a continue, `<child>@<tool_use_id>`, since a task that ended stays ended -- label `<preset>: <task's first line>`, the preset alone for a JSON task), so the `tasks` plugin's index, its panel and its wait tools cover children with no special case.
- **Hooks**: the plugin's own observe-only points `subagents.started` and `subagents.completed` (they were `core.subagent_*`; `--migrate-config` renames them in hooks.json). `started` carries `continued` (a `session_id` continue, not a new child) and the task as text; `completed` classifies the outcome the way the parent reads it.
- **Channels**: in `on_started` the plugin subscribes the child and the parent to the internal `sessions` source through `core.signals`, so either can message the other (`message_session`).

## Startup sanity check — `src/server/startup/sanity_check.{hpp,cpp}`

Runs after config and plugin load, before serving. Loading and validating are separate steps: `config::LoadConfigBundle` parses every file once (a file that fails to load is itself a problem), `startup::OpenSessionDatabase` opens the database, and `StartupSanityCheck` only validates the loaded bundle against the registries. The serve stage reads its config from the same bundle. Behaves like a linter, not a fail-fast validator — **it surfaces every problem found, not just the first** — so a misconfigured setup yields one complete diagnostic instead of a fix-one-rerun-find-the-next loop. It also answers "what happens on a cold start with nothing configured": that is one more failing check with a clear reason, not a bespoke onboarding wizard.

```cpp
enum class CheckSeverity { Fatal, Warning };
struct CheckResult { CheckSeverity severity; std::string check_name, message; };

class StartupSanityCheck {
public:
    StartupSanityCheck(const config::ConfigBundle& bundle, SanityCheckInputs inputs);
    std::vector<CheckResult> RunAll();   // runs every check regardless of earlier failures
};
```

Checks: every config file parses; at least one usable `providers.json` entry exists with a resolvable key *and* a registered provider kind; at least one agent preset parses and `settings.json`'s `default_agent_preset` resolves end to end; referenced compression prompts exist; each member a preset's source options name (`mcp` servers, `sdk-tools` toolsets) is one that source knows; every problem a loaded plugin reported about its own config (`report_warning` — the mcp plugin checks each `mcps.json` entry's `command` on `PATH` or `url` shape, each `channels.json` entry's command and mode/signals coherence, the reserved `sessions` name, and channel/server name collisions) is printed under the plugin's name; plugin permission models claim only their own plugin's tools (fatal otherwise); the config and data directories exist and are writable; the SQLite database is accessible and not newer than the binary; each discovered plugin's load status is reported with severity split by provenance; **no registration-name collisions** (fatal — see Name collisions and aliases); every `aliases` key resolves to something registered.

`project_root` is per-session, supplied by the client in `CreateSessionRequest`, so it is **not** a startup check. It is validated in `CreateSession` — it must exist, be a directory, and be writable — with a `FAILED_PRECONDITION` reason rather than failing later inside tool execution.

Two checks specifically for the naming model: warn when a preset's `plugins:` entry names no loaded plugin, or an `enabled_tools` name its plugin does not register (catches typos, entries stranded by a disabled plugin, and 1.2 split tools) — and warn when a bare permission key is **ambiguous** because two plugins provide that original name; the intended rule is then undefined and must be written in qualified `plugin.name` form. (Not-loaded skills are the skills plugin's to report; it logs each with its reason at load.)

**What a plugin finds in its own config joins the report.** The sanity check never calls into a plugin; right after it, `plugins::StartupConfigChecks` runs every loaded plugin's `minimal_plugin_check_config` once with `ConfigCheckContext::startup` set (no network probe: the server is not serving yet) and prints its warnings and errors as `[plugin_config]` warnings -- the subagents plugin's unresolvable `default_model` or `max_concurrent` past 8, which were core's own checks before the plugin owned that config. Model references resolve against the providers just loaded (`SessionSupport::ResolveModelsBeforeWire`): no session registry exists yet.

**Severity splits by provenance**: a failed **bundled** plugin is **Fatal** — losing `tools-fs` or `provider-openai` is a useless harness, not a degraded one — while a failed **user** plugin, or one bad `mcps.json` entry the mcp plugin reports, is a **Warning** that disables just that piece.

## Non-goals

Deliberately not built — not deferred, and not gaps to fill. Each was weighed against what already covers it. (Structured final output is not on this list: it exists: a node preset ends its turn through `submit_result` against its `node` options' `output_schema`, read as `TurnCompletedEvent.result_json` or `minimal run --output-format result` — [plugins/server/node/README.md](plugins/server/node/README.md).)

- **Open or extensible tool categories.** A plugin's permission model already rules its tools in their own shape (§ *Permission model*, "Why there are no categories").
- **A replaceable agent loop.** The parent/subagent model on the one loop covers most alternative shapes; a pluggable loop is maintenance with no need behind it.
- **Swarms and unbounded nesting.** Each level multiplies the observability, permission and UI cost. Subagents stay one level deep by default; the subagents plugin's `max_depth` lets an operator opt into more, and `max_per_run` caps how many children one run may start once it does (§ *Subagents*). Peer-to-peer swarms are not built.
- **Client-defined tools in core.** No need shown: the wire declares no client tool, and a client that serves tools does it through the `sdk-tools` plugin over the generic plugin channel.
- **Timer or scheduled triggers in core.** A scheduled event already arrives as a signal, from an MCP channel or a producer plugin on `core.signals` (§ *Signals*): the bundled `scheduler` plugin is that producer, holding the server up through `core.pending_tasks` and reopening a closed session through `core.session_support`.
- **Multimodal content.** Text-only is deliberate: the provider half is small, but attaching, commanding and rendering images or documents is a large UX cost for the value.
- **Temporary per-turn context injection** (context sent for one turn and never persisted). Much complexity, no clear value; contributions stay persisted or per-session (§ *Deferred / open items*, "Event pipelines").

## Deferred / open items

- **Windows support generally — out of scope until 2.x**; WSL is the interim answer. This is broader than plugin loading (`LoadLibrary` vs `dlopen`): the bash tool is fork + `execve` + `setrlimit` + `killpg`, POSIX by construction rather than by porting accident, so a Windows target needs a genuinely different execution backend, not a shim.
- `llamacpp-kv` plugin (`/save-session`, `/restore-session`, `/erase-session`) — designed, deliberately not shipped in v1.
- **Branch-tree traversal**: rewind/redo ships as a per-session cursor (§ *Session traversal*); returning to an abandoned branch AFTER the fork needs parent pointers and would make every linear-transcript invariant a tree walk. Additive, not foreclosed.
- **File-state checkpoints (shadow git)**: the observer seam (`OnSessionRewound` + tool-invocation seqs) is in place; the plugin is not.
- **Auto re-attaching live sessions on client start.** S5.4 added `SessionSummary.is_live` and the picker shows a "live" marker for such rows, but startup itself (T8) always opens a fresh session for the cwd rather than checking for a live one to re-attach to — the two behaviors were never reconciled, and doing so is a product decision (does a live session for the same cwd take priority over "start working"?), not a mechanical follow-up. `AttachTab` (already used for subagents) is the mechanism whenever this is decided.
- Status-bar segment and panel/picker column slots for client plugins (renderer slot ships in v1).
- Tab-bar overflow behavior with many sessions × subagents.
- **Event pipelines — hooks extended with content.** Held until a consumer exists. Plugin-driven turn modification (context contributed at turn boundaries, keyed to what a round did) is the hook system grown along three axes rather than a parallel event system: in-process plugin steps beside shell actions, a *content* result beside pass/block, and per-event **pipelines** — one config file as the single source of truth, an ordered step list in which each step consumes the previous step's output in one fixed shape. Branching is bounded by a ladder: entry selection among a pipeline's alternatives is first-matching-filter (exactly one runs, so contributions never need combining), per-step `when` guards and an early exit make steps optional, and anything that genuinely splits and rejoins is a plugin step written in code — **no graphs in config**. Constraints already settled: filters key on core vocabulary (event payload fields, `ExtractPath` facts), never on another plugin's tool names; contributions are additive and persisted (no ephemeral per-turn context, nothing rewrites already-sent content, so the cached prefix is untouched); a tool-input rewrite, if ever added, runs before the permission gate; per-step fail-open/fail-closed plus a whole-pipeline time budget. Today's `hooks.json` entries are the one-step pass/block case, and "hooks can only narrow" becomes a per-event property (which results the event accepts) instead of a per-file one.
- Backend-reported `usage` of `0` from some OpenAI-compatible proxies — no fallback estimate is designed; the harness itself carries no estimate, and the cost-tracker plugin records such turns as *unpriced* ("unknown"), never as a zero-dollar turn; a turn where only some rounds reported is priced as a lower bound (`>= $X`).
- **Sessions that last compacted before compaction checkpoints existed (schema v4) have no checkpoint row, so they still resume from the full uncompacted transcript** — correct, and cost-free for transcripts that fit the window, but a transcript well beyond the model window cannot converge its first compaction, checkpoint or no checkpoint: the halving strategy's summarization input must fit the window, and re-summarizing only ever writes a checkpoint once it succeeds (see *Context compaction*). For such a session the honest remedies are a larger-window model for one manual `/compact`, or starting fresh.
