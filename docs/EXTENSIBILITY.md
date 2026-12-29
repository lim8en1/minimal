# minimal — Plugin extensibility

Companion to `ARCHITECTURE.md`, which remains the single source of truth for *design*. This document covers only *extensibility*: the plugin surface as it actually exists in the tree (verified against the code, not against other documents), the places it stops short, and the designed answer for each gap. Where this document and `ARCHITECTURE.md` disagree, that document wins and this one is stale.

## 1. The surface as it exists

**Server ABI** (`src/server/plugins/include/minimal/plugins/plugin_abi.h`) — optional `extern "C"` hooks: the `minimal_plugin_register_*` registration hooks, their companions (the project-command fingerprint, the project-content description, the config schema, validate, reconfigure and check symbols) and one lifecycle hook, plus the required tag/name/version symbols, each `dlsym`'d by `plugin_loader.cpp`. The header is authoritative and the table is a guide to it, not a complete list.

| Symbol | Status | What it grants |
|---|---|---|
| `minimal_plugin_abi_tag` / `_name` / `_version` | required | load gate -- define via `MINIMAL_PLUGIN_ABI_SYMBOLS(name)`, not by hand: a handwritten `minimal::common::AbiTag()` call binds to the host's copy at `dlopen` time, not the plugin's own build, so the rebuild guard always passes; the macro returns the hidden `minimal_plugin_build_abi_tag()`, which the plugin's own build links in (CMake target `minimal_plugin_abi_tag`) |
| `minimal_plugin_register_tools(ToolRegistry&, const PluginRegistrationContext&)` | live | concrete tools; the context carries the plugin's own `config` from `plugins.d/<name>.json` (its only configuration channel: `settings.json`'s `tools.*` is core's own limits, §2.3). A tool may FINISH THE TURN: `ToolResult::turn_result` set on a non-error result answers the round, then ends the turn `EndTurn` with that value as its structured result (`TurnCompletedEvent.result_json`, `TurnSummary::turn_result`; the first in block order wins). `ToolResult::turn_failure` (a reason) ends it the same way as FAILED (`TurnCompletedEvent.result_failure`; headless exit 7) -- for a contract-bound tool, the honest exit when no result can meet the contract. A tool that may set either overrides `Tool::ends_turn()` to return true: when a `tool_choice: required` or `final` preset's bounded turn (`steps`) reaches its last round and such a tool is offered, that round runs only calls to such tools, and its fallback request offers only them. A preset's `tool_choice: required` makes every main-loop request demand a tool call, so such a tool becomes the turn's only exit (the `node` plugin's `submit_result`) |
| `minimal_plugin_register_provider_factories(ProviderFactoryRegistry&)` | live | provider kinds addressable from `providers.json` |
| `minimal_plugin_register_session_observer(SessionObserverRegistry&)` | live | fire-and-forget lifecycle reactions; cannot veto anything. `SessionInfo` names the session's launcher (`launched_by_session_id`) and, for a child session, its unit's `root_session_id` and `depth` (they replace `parent_session_id`, store v17). `OnSessionDeleted(id)` fires once a stored session can never be reopened -- deleted, or purged by retention -- so a plugin drops the state it PERSISTED under that id (the subagents plugin's `/subagent-model` choice, checklist's list); `OnSessionEnded` is the wrong moment for that, since an ended session is resumed from the store |
| `minimal_plugin_register_commands(CommandRegistry&)` | live | `/`-commands, registered once at startup into the process-wide registry |
| `minimal_plugin_register_project_commands(CommandRegistry&, const std::filesystem::path&)` | **live** | project-scoped `/`-commands (`commands-md`'s own project-local discovery is the only caller): unlike every other hook, called LAZILY per project root (`ProjectCommandSource`, cached per root) rather than once at startup -- there is no project root yet then. `registry` is a fresh, per-root instance, never the global one; a name here may shadow a global prompt-shorthand command for sessions rooted there, never a harness/LLM one (`ProjectMayShadow`) |
| `minimal_plugin_project_commands_fingerprint(const std::filesystem::path&, std::string& out)` | **live** | optional companion to the hook above: a stat-level summary of what the plugin's project commands are built from (`commands-md`: dir/file mtimes). `ProjectCommandSource` checks it on every lookup and re-runs every plugin's `register_project_commands` for that root when it changes -- edits apply without a restart. Must be cheap and must not throw |
| `minimal_plugin_describe_project_content(const std::filesystem::path&, std::vector<config::ProjectContentCount>& out)` | **live** | what project-local content this plugin would load for a root (`commands-md`: its `.minimal/commands/` files), as `{singular, plural, count}`. Core merges it with its own count of project-local agent presets for the `/trust-directory` prompt and the "ignored until trusted" notice, so core never names a plugin's directory layout. Cheap; must not throw |
| `minimal_plugin_register_provider_config_extensions(ProviderConfigExtensions&)` | **live** | providers.json entry translators (a backend plugin's check or rewrite of its own entries' keys, before core parses). `provider-openai` and `provider-anthropic` are the users |
| `minimal_plugin_register_preset_extensions(PresetExtensionRegistry&)` | **live** | per-preset tool definition builders (an empty-named definition withholds the tool from that preset), system-prompt appendices, and implied tools (the plugin's own tools a preset gets whatever its `tools:` says -- offered, still permission-gated; `node` implies `submit_result`/`report_failure` for a preset with an output schema), run once per resolved preset with its project root -- the same for a child session as for any other. A builder reads `PresetToolEnv::available_agents`, the spawnable presets, each with its frontmatter `tool_config` (`AgentPresetSummary::tool_config`: what the `subagents` builder reads to list a node preset's contracts) and display name (`display_name`, the frontmatter `name:` beside the key). `skills`, `node` and `subagents` are the users |
| `minimal_plugin_register_services(ServiceRegistry&)` | **live** | pull-side access to another plugin's services; consumer side rides `PluginRegistrationContext::services` |
| `minimal_plugin_register_mention_resolver(...)` | **live** — `plugin_loader.cpp` dlsym's and calls it; `SessionServiceImpl` resolves every `@`-mention through `MentionResolverRegistry::Active()` | pluggable `@`-mention resolution; `PrefixMentionResolver` is the core default, exclusive first-wins |
| `minimal_plugin_register_context_contributors(ContextContributorRegistry&)` | **live** | sections pre-filled into every session's system context, ordered by each contributor's declared priority (project-context 0, core's signal-channel instructions 50, the plugin default 100; ties keep load order). Asked once per session in `SessionRegistry::CreateResolved` (creation, resume and subagent spawn alike) and frozen for the session so the prompt-cache prefix never shifts; recomputed on resume. Synchronous on the session-creation path -- a contributor keeps it local and cheap. Additive; a throwing contributor is logged and skipped; each body is capped by `context_contributors.max_bytes_per_section`; a plugin's sections go when the plugin is disabled, and core's are not optional. Core frames each section in `<context-section>` tags (`title`/`source` attributes, each omitted when empty; `llm/context_section.hpp`); the contributor supplies title, body and, for text it did not write, source. The `memory` plugin's index is the first consumer |
| `minimal_plugin_register_turn_gates(TurnGateRegistry&)` | **live** | in-process prompt vetoes (`agent/turn_gate.hpp`), asked at the start of every turn with a prompt a person typed (in a child session's tab too; never a seeded turn, which another session's model wrote), AFTER the per-turn preset override applies, so a gate sees the preset the turn actually runs under, and whether the turn continues the session's task (`continues_session`: a history exists and its last turn ran under this same preset). The first rejection wins; it persists nothing, emits an ErrorEvent with the reason, and completes the turn `STOP_REASON_REJECTED` (headless exit 65). A throwing gate fails closed. Additive, load order. The `node` plugin's input contract is the first consumer |
| `minimal_plugin_register_stream_guards(StreamGuardRegistry&)` | **live** | watchers that may cut a response off mid-stream (`agent/stream_guard.hpp`). A factory's `Begin` is asked once per agent-loop provider request (every retry is a fresh response; compaction's summary requests are not guarded) for that request's guard, which is fed every text and thinking delta on the session worker. The first `StreamStop` wins: core aborts the request and does not retry it, applies the stop's `trim` to the newest block of the channel that tripped (a trimmed thinking block loses its producer and provider_data, so it is never replayed), emits an ErrorEvent with the plugin's reason, and completes the turn `STOP_REASON_GUARDED` (`core.stop` `"guarded"`, headless exit 8 and the `[stopped <plugin>.<code>]` line, `[stopped <plugin>]` without a code; a subagent's parent gets an error result saying the child stopped, not the reason: it is written for the user). A throwing guard fails open, dropped for the rest of that response. Additive, load order. The `repetition-guard` plugin is the first consumer |
| `minimal_plugin_register_round_gates(RoundGateRegistry&)` | **live** | vetoes on each round's provider request (`agent/round_gate.hpp`), asked synchronously once per round of every turn, subagents' included, before anything the round spends (its compaction, final-round notice and request); not again for that round's retries of a failed request or its overflow recovery. A gate sees the session, its launcher and the root of its unit (the top-level session of the run; `launched_by_session_id`, `root_session_id`, `depth`), the model id and the provider it goes to (`RequestProvider`: the entry's name, url and listing row), the round number, the turn's identity (`turn`: the number its rounds carry as `RoundUsage::turn`, so a gate summing observer-recorded rounds can tell this turn's from an earlier turn whose completion is still queued), this turn's rounds so far (authoritative: observers may lag), the next request's input size and output cap as the request builder sizes them, and its own plugin's run options. The first refusal wins: nothing is sent, the turn ends on a clean boundary with `STOP_REASON_GUARDED` (`core.stop` `"guarded"`, headless exit 8 and the `[stopped <plugin>.<code>]` line, `[stopped <plugin>]` without a code), an ErrorEvent carries `'<plugin>': <reason>`, and a subagent's parent gets an error result saying the child stopped, not the reason: it is written for the user. A refusal (`RoundRefusal`) and a guard's stop (`StreamStop`/`RoundStop`) may carry a `code`: a short stable id the plugin owns (`[a-z0-9_]+`, at most 48 characters; core checks it when the stop happens and drops a malformed one, the stop itself standing), sent as `ErrorEvent.plugin`/`code` and `TurnCompletedEvent.stop_plugin`/`stop_code` -- what scripts match instead of the prose (CONFIGURATION.md "Plugin stop codes"). A throwing gate FAILS CLOSED. Run options: `CreateSessionRequest.plugin_options` (plugin name -> JSON object; `minimal run --plugin-option plugin.key=value`), refused at launch unless the plugin registered a round gate; per stream, never stored, inherited by subagents. A run group's options (`minimal group create --plugin-option`, `minimal group options`) are stored on the group and folded under the run's own at launch, key by key -- the run's value wins. Additive, load order |
| `minimal_plugin_register_round_guards(RoundGuardRegistry&)` | **live** | watchers that may stop a turn between tool rounds (`agent/round_guard.hpp`). A factory's `Begin` is asked once per turn (a subagent's included) for that turn's guard, which is fed every tool round's calls (id, name, input) and results (error flag, text after the per-result ceiling but before the round's share of the window) on the session worker, before the round commits. A round that ends the turn anyway (deny-and-stop, a tool's `turn_result`/`turn_failure`) ends it for that reason and is not shown. The first `RoundStop` wins: the round commits as usual, no provider call follows, core emits an ErrorEvent with the plugin's reason and completes the turn `STOP_REASON_GUARDED` (`core.stop` `"guarded"`, headless exit 8 and the `[stopped <plugin>.<code>]` line, `[stopped <plugin>]` without a code; a subagent's parent gets an error result saying the child stopped, not the reason: it is written for the user). A throwing guard fails open, dropped for the rest of that turn. Additive, load order. The `repetition-guard` plugin is the first consumer |
| `minimal_plugin_register_permission_advisor(PermissionAdvisorRegistry&)` | **live** | answers `Ask` automatically; abstains/throws to the wire checker — the human |
| `minimal_plugin_register_permission_models(PermissionModelRegistry&)` | **live** | the permissions of the plugin's OWN tools, keyed by plugin name, in one of two forms: `RegisterSpec(spec)` -- a declarative `PermissionSpec` (`tools/permission_spec.hpp`: per tool a default mode, what its patterns match, whether `out_of_workdir` applies, default denies, and an optional `brief_note` -- the plugin's own paragraphs for the model's permissions brief, one for an allow-only session and one for where the rule denies something, carried onto the resolved rule; consumer: tools-bash's account of how a command is matched) that core resolves over the standard slice; or `Register(model)` -- a `PermissionModel` (`tools/permission_model.hpp`) that claims its tools, owns its slice's shape and answers each call itself. Both read the same two slices: `plugins.d/<plugin>.json` `"permissions"` (the operator's, lifted out before the plugin's parser sees the file) and the preset's `plugins: - <plugin>:` entry (a `tools:` entry's slice folds into it). The defaults are declared only in the plugin's `permission.hpp`. Core keeps project-local narrowing, out_of_workdir, the tool's own narrowing, run modes, hooks, grants, advisor and the human; a throwing model answers Deny; claiming another plugin's tool is fatal at startup; a tool no spec or model governs asks, and a reserved namespace's tools are governed only by the owning plugin's model (unclaimed there: Ask). A model may also answer NON-tool subjects its plugin submits (`ResolveSubject`; see `core.permission_gate` and channel signals in ARCHITECTURE.md, "Non-tool subjects"). Consumers: specs in every bundled tool plugin (core registers none); models in `subagents` (`spawn_subagent`, per target preset), `mcp` (per-server and per-transport modes; channel signals), `tools-web` (per-host rules) and `skills` (per-skill modes) |
| `minimal_plugin_register_tool_sources(ToolSourceRegistry&)` | **live** | DYNAMIC tools (`tools/tool_source.hpp`): members a preset allows under `tool_sources: {<source>: [members]}`; core activates them per session (`Activate` → a tool group the plugin published with `ToolRegistry::ReplaceGroupTools`, inside a prefix it reserved with `ReserveNamespace`) -- a subagent's are its own preset's -- and exposes exactly the active groups. The `mcp` plugin's servers are the first source |
| `minimal_plugin_shutdown()` | **live** | lifecycle: called once after every session ended, in reverse load order (`PluginLoader::ShutdownAll`), for a plugin owning threads/processes tied to host objects -- plugins are never dlclosed, so static destructors would run after those objects died. Paired with `PluginRegistrationContext::report_warning`, which files config problems the startup sanity check prints under the plugin's name |
| `minimal_plugin_register_model_catalogs(ModelCatalogRegistry&)` | **live** | `"discover": true` providers list their models from the backend (persisted across restarts and refreshed on demand, §2.6); keyed by the same kind string as the provider factory |
| `minimal_plugin_register_metadata_catalogs(MetadataCatalogRegistry&)` | **live** | a model's missing window, cap and effort ladder, after its config and its backend's listing, as a vendor-neutral `MetadataAnswer` (§2.7); under a kind, or as a fallback for every kind, ranked by a priority; answers merge field by field. `metadata-modelsdev` and, after it, `metadata-huggingface` are the bundled ones |
| `minimal_plugin_register_compaction_strategies(CompactionStrategyRegistry&)` | **live (S4)** | plugin compaction strategies keyed by name — `compaction.compaction_strategy` in settings.json selects one. Core registers its built-in `"summarize"` strategy directly in `main.cpp` (never through this hook), and always snaps a strategy's proposed cut to a safe tool-call boundary before using it. A strategy calls `CompactionRequest::on_usage` with the summarizer's usage as soon as the provider answers -- before judging the summary, which was billed either way -- so the call reaches cost tracking (`SessionObserver::OnBilledCall`) |
| `minimal_plugin_register_hook_points(HookDispatcher&)` | **live** | named, veto-capable or observe-only events the plugin emits, named `<plugin>.<point>`; hooks.json actions answer them — see §5 |
| `minimal_plugin_register_variant_params(VariantParamsRegistry&)` | **live** | the wire shape a backend kind wants for one `@effort` variant, keyed by the provider factory's kind string; a kind with none gets core's generic `reasoning_effort` shape. `provider-anthropic` and `provider-openai` are the users |
| `minimal_plugin_config_schema(json&)` / `minimal_plugin_validate_config(const json&, string&)` | **live** | the plugin's `plugins.d/<name>.json` schema and a dry-run check, recorded from its own `config::Reader` parser (`MINIMAL_PLUGIN_CONFIG_SCHEMA`); called without registration, so the schema cannot drift from the code that reads the file |
| `minimal_plugin_reconfigure(const json&, string&)` | **live** | takes a changed config without a restart; the host calls it only when every changed field is declared `live` |
| `minimal_plugin_check_config(const json&, const ConfigCheckContext&, json&)` | **live** | checks a config against the world (the URL answers, the key is accepted), off every request path: after each save and on demand from `/config`, within the context's budget, also for a plugin that is not running; and once at startup for every loaded plugin (`ConfigCheckContext::startup`: no network probe), its warnings printed in the startup report. Findings are shown on their fields and never refuse anything (validation refuses) |

Interfaces a plugin implements today: `Tool` (with `Disclose` / `ExtractPath`), `Command` → `HarnessCommand`/`LLMCommand`, `LlmProvider` plus a factory, `SessionObserver`, `ContextContributor`, `PermissionAdvisor` (composing above the wire checker — see §3), and the service interfaces a provider ships (abstract, header-only — see §2.2).

**Utilities half** — the other SDK headers (`scripts/sdk_headers.txt`), which a plugin includes for what it uses; `plugin_abi.h` itself carries only the ABI, declaring the registries its hooks take, with `PluginRegistrationContext` in `plugin_context.hpp` and `PluginEndpoint` in `plugin_endpoint.hpp`: `path_confinement`, `file_access`, `atomic_write`, `HttpClient`, `SseParser`, `Logger`, `SessionReader` + `HistoryWindow`, `PluginStorage` (per-plugin KV, plus a per-plugin `data_dir` on the context) and `plugin_rpc.hpp` (the `PluginCall` dispatch convention), plus the registry headers. The frontmatter parser remains reachable through ordinary core linkage (plugins link `minimal_server_core`, a shared library) but is not declared surface.

**Client ABI** (`src/client/plugins/include/minimal/client/sdk/client_plugin_abi.h`) — **live**: `minimal_client_plugin_abi_tag` / `_name` / `_version` plus seventeen `minimal_client_plugin_register_*` hooks, each optional for a plugin to export (views, start views, client-side /-commands, tool-result renderers, display-kind renderers, prompt renderers, message-kind renderers, status segments, syntax grammars, observers, methods `minimal plugin call` reaches, and the exclusive slots: chat surface, prompt editor and widget kit -- required, the TUI refuses to start with one empty -- markdown engine, tab bar and notice line), each taking `(Registry&, const ClientPluginRegistrationContext&)` — the context carries the per-plugin `config` slice, an `AttentionSink`, the `ClientApi` data path (GetMessages paging, `ListModels`, `ProjectRoot` -- the client's project directory, no server call -- and the PluginCall/PluginSubscribe channel; blocking calls a plugin runs off the UI thread, typically on an SDK `TaskWorker` -- a serial queue that redraws after each task) a `FocusProvider` (which tab and session the user is on, and what model and preset each runs with) and a `HostUi` (`RequestRedraw()`: the frame repaints only when app state moves, so a plugin whose data changed on its own thread asks for the next frame -- attention raises request one themselves; `ShowView`/`CloseView`/`SetPanelVisible`/`FocusPanel` by view id: queued from any thread and applied on the UI thread before the next frame -- the route a plugin's own /-command or background worker takes to its UI; `WriteToTerminal(bytes)`: raw bytes to the terminal the TUI draws on, from an event or action on the UI thread, for a control sequence no frame expresses -- chat-view's OSC 52 copy). A client-side /-command (`ClientCommand`) runs in the TUI with no server round trip; it is listed in /-autocomplete and /help beside the server's commands, and the client's own commands win a name collision. The context struct itself is valid only during registration; the seams it points to live for the process. Loaded by `src/client/plugins/plugin_loader.cpp` (the server loader's twin: `RTLD_NOW|RTLD_LOCAL`, tag gate, guarded registration, attribution, never dlclosed; a second library reporting an already-loaded plugin's name is refused, since attribution and rollback are keyed by name) against `client-plugins.json` — a separate file from the server's `plugins.json`, so neither writer can stomp the other's entries. Client plugins link `minimal::client_core` (SHARED, like the server core) and install to `plugins/client/`. The generic channel dispatches server-side through the ServiceRegistry to a `PluginEndpoint` the pair plugin Provides under `PluginEndpointServiceName(name)` ("`<plugin_name>.endpoint`") -- suffixed, like `PluginRpcServiceName`, so a bare plugin_name key can never let PluginCall's lookup `static_cast` some other §2.2 service the same plugin registered.

`tests/support/` is an **in-tree INTERFACE target** (`minimal::test_support`) used by the test suite only — it is not installed and not exported, so a plugin author cannot link the `FakeLlmProvider`/`ScriptedProvider`/permission fakes; they exist for this repo's tests.

## 2. Extensibility holes

Ordered roughly by the size of the ceiling each imposes. Each entry states the hole with evidence, the suggested architecture, and the cost. None is scheduled except where § 4 says otherwise.

### 2.1 A tool cannot see the conversation

**Status: landed.** Implemented with two refinements over the sketch below — the handle is typed `session::HistoryWindow`, not `const SessionReader*`, which turns the two stated constraints into properties of the type:

- **The window.** `history_window.hpp` (frozen SDK surface, with `SessionReader`) is a header-only, non-owning wrapper holding the reader pointer **and the session id it is bound to**, exposing only keyset-paged `GetMessages(before_seq, limit)` with the page size **clamped to a hard cap** (1000) — a tool asking for a whole transcript in one call gets a bounded page, so "one call cannot materialize the history" is structural too. There is no `LoadAll` on it — full materialization stays the resume path's job on `SessionReader`, which no tool holds — so "no path a tool can reach materializes the full history" is structural, not a documented rule. Binding is also what isolates subagents: the registry is the one funnel every session passes through, so injecting the reader there binds each session's window to its own id with no extra code.
- **Ownership.** As planned below: `SessionParams` gained a reader pointer, owned by `Session` alongside the window built from it (declared before the loop, so the loop's borrowed pointer never outlives it); the agent loop sets `ctx.history` from it per invocation. Stores that are not SQLite-backed (test fakes) leave it null — `history == nullptr` is the natural "unavailable" case, not an error path.

The windowed-access and 512k–1M notes below still describe the semantics; the type now enforces the first.

**Hole.** `ToolContext` (`tool.hpp:29-60`) carries `session_id`, `project_root`, `tool_use_id`, `is_cancelled`, `emit_output`, `logger` — and nothing else. A tool cannot inspect the conversation it runs inside. Anything context-aware — a "summarize the thread so far" tool, a retrieval tool keyed to recent turns, a wrapper that references what was last edited — is inexpressible.

**Suggested architecture.** An optional read-only handle on the context:

```cpp
// tool.hpp -- set by the agent loop per invocation; null when unavailable
const session::SessionReader* history = nullptr;  // read-only
```

Constraints that keep it safe:

- **Windowed access only.** `SessionReader` answers keyset-paged ranges. A tool must never call `LoadAll()` — that path materializes a whole transcript and exists solely for resume (§ *Session storage*). The constraint is stated on the member; the pointer type already communicates read-only.
- **Filled per invocation, not at construction.** `ToolContext` is built per tool call; the agent loop sets the member from the session's reader. A subagent sees only its own history — the parent's is deliberately out of reach.
- **The 512k–1M goal is not violated**, because nothing is held: a tool reads what it needs in bounded windows, exactly like `GetMessages` does.

**Cost.** Low — one member, one producer, tests against an in-memory or SQLite reader.

**Postscript — the pattern held.** This section's "optional member, filled per invocation by the agent loop, null when unavailable" became the template for every later `ToolContext` growth: background bash's three lifetime-safe handles (`schedule_injection` / `session_lifetime` / `emit_task_event`), `claim_task_result` -- `schedule_injection`'s other end: it takes a staged `<task-result>` back out of the session's injection queue by its `tool_use_id`, so the tasks plugin's `wait_tasks` hands a result to the model inline and it is never delivered (or woken for) again -- and now `prompt_user` — the opaque plugin prompt the `tool-ask` plugin blocks on (ARCHITECTURE.md, "Asking the user"). Same three properties each time: plain-data types cross no agent-layer boundary, the handle is produced in the ctx-builder from session-owned wiring, and null is a degrade path the tool surfaces, never a hang.

### 2.2 No sanctioned cross-plugin channel

**Status: landed.** Implemented as specified, with the interface shaped as below and three implementation findings:

- **The consumer channel is `PluginRegistrationContext::services`** (a `ServiceRegistry*` alongside the config from 2.3). A consumer captures the pointer at registration and resolves with `Find` lazily at use time — plugin load order is file order, so a consumer can load before its provider. Null when the host offers no seam (a test), treated as "no services".
- **The provider's interface must be abstract** (header-only, pure virtual). The concrete store's symbols live inside the providing `.so`, loaded `RTLD_LOCAL` — a consumer calling them by symbol fails at `dlopen(RTLD_NOW)`. Virtual dispatch needs no symbols. `tools-bash` ships `bash_state_service.hpp` (`BashSessionStateService`: `Erase`/`Reset`) and `BashSessionStateStore` implements it.
- **A contract another plugin compiles against ships as a contract header.** A host plugin that lets other plugins supply per-platform strategies (provider-openai's dialects, tools-web's search backends) puts the abstract interface under `plugins/server/<host>/include/minimal/ext/<host>/`. That tree is header-only, because of `RTLD_LOCAL` as above, and is not installed: like the SDK it includes, it is for plugins built in this tree.
  - **How a consumer gets the header.** A consumer gets it by naming the host: `minimal_add_plugin(<name> <sources>... USES <host>)` adds the host's `include/` to its include path. It adds no link: the binding is still `Provide`/`Find`.
  - **The closure rule.** It mirrors the SDK's own closure check. A contract header may include only SDK headers and the same host's contracts, so a consumer is never handed a host-private or core-internal header.
  - **Enforcement.** `plugin_conformance` (`scripts/check_module_deps.py --plugins`) reads the `USES` list from the consumer's `CMakeLists.txt`, the same call the build reads. It fails an `ext` include without `USES`, a contract that includes a non-SDK header, and a non-header file in the `ext` tree. `plugin_conformance_rules` runs the checker against fixture trees.
  - **Naming and lookup.** A strategy is Provided as `<host>.<kind>.<name>`, for example `provider-openai.dialect.openrouter` or `tools-web.search.ateve`. The host `Find`s it lazily at use time, after `Seal()`, so plugin load order does not matter. `NamesWithPrefix("<host>.<kind>.")` returns the sorted names that are present, so an unknown name can be reported with what is available.
  - **Collisions.** These names are ordinary service names, so a collision is fatal, as for any other service.
- **A core contract, provided by plugins.** When the contract is core's and the consumer is a bundled plugin, the header goes in the SDK instead of an `ext/` tree. `SecretImporter` (`config/secret_importer.hpp`) is the first: a plugin that knows a credential file's format Provides one as `core.secret_import.<type>` (`SecretImporterServiceName`), and `/secret import` in commands-core lists them with `NamesWithPrefix`, asks each to `Detect` the file, and stores what the one match's `Import` returns under `/secret set`'s rules. It is a service convention rather than a new registry and ABI hook: the lookup is per invocation and needs no ordering, and a duplicate type is already a fatal service-name collision. Providers: `search-brave`, for the Brave Search API dashboard's key file, and `search-searxng`, for a SearXNG instance's `SEARXNG_*` credentials.
- **The first consumer stayed where it was.** `/restart-shell` remains in `tools-bash` — a command belongs to the plugin that owns the state it touches — but it now resolves the store through `Find` (the extracted `RestartShellCommand` answers a clear `kError` when the service is absent), so the service path is what runs, not a plugin-internal static.
- **Core can be a provider too.** `SessionSupportService` (`agent/session_support_service.hpp`, provided as `core.session_support`) is the first CORE-provided service: the pull seam a session-lifecycle plugin needs and cannot otherwise reach — the session's own `LlmProvider` + model (shared through `ProviderInstanceCache`, or a configured `<provider>/<model>` override), its `SessionReader`, `RenameSession` (persist + live in-memory name + `SessionMetadataEvent`), and a session's run group (`GroupOfSession`: whether it was ever titled, and its first member) with `SetGroupTitle` (once per group, never over the user's title) and `GroupMembers` (its top-level members, pruned ones included; `nullopt` when it cannot say). It is Provided BEFORE `Seal()` so the name is inside the startup collision scan — a plugin claiming `core.session_support` is a diagnosed fatal duplicate — but its dependencies (`SessionRegistry`, the database, the preset registry) are serve-stage objects, so the concrete `SessionSupport` is constructed early and `Wire()`d in stage 4, before the RPC server listens. First consumer: the bundled `auto-naming` plugin (shipped disabled — ARCHITECTURE.md, "Session naming, layered").
- **Core provides `core.pending_tasks`** (`lifetime/pending_task_service.hpp`, implemented by `lifetime::PendingTasks`): background work registers for exactly as long as it runs, through an RAII handle, so the server's idle exit waits for it and no longer, and every task gets a cooperative cancel signal at shutdown. Core's own work (the background model-list refresh an interactive client's start asks for, each model listing and models.dev download, each retention pass) uses the registry directly; `cost-tracker`'s startup rates refresh is the first plugin consumer. Entries carry name, state and start time, for a read-only listing that does not exist yet. See PLUGINS.md, "Background work".
- **Another core-provided service is `core.signals`** (`agent/signal_service.hpp`, implemented BY `SignalRouter`): the push seam for INTERNAL signal producers. A plugin tool (the bundled `signals-message`'s `message_session` is the reference) delivers a cross-session message to a target session's "sessions" subscription — addressed, not broadcast, outcome-returning (delivered / not-subscribed / refused), with the router owning provenance framing, wake, and the drop-when-no-subscriber rule. The router and the receiver side stay core -- validation, the allowlist, framing, the drop-when-no-subscriber rule. A plugin may PRODUCE signals and may register a DEFAULT subscription every top-level and resumed session holds (`AddDefaultSubscription`): `signals-message` subscribes them to `sessions`, so any of them can be messaged, and disabling the plugin removes that subscription. A child session gets no defaults when it starts (owned; reopened later it gets them like any resumed session): its starter wires what it hears (`Subscribe`; the `subagents` plugin links parent and child). Beyond such a default, a session receives only what its creator declared at start; producing is a permission-gated tool call. Third-party producers (timers, file watchers) would ship exactly the `signals-message` shape. *[Postscript: the service now carries the EXTERNAL ingress too -- `RegisterExternalChannel` (name + restricted/extended allowlist + an `ExternalChannelSource` the router asks to bring the channel up at session start), `SetChannelInstructions`, and `DeliverExternal(channel, signal, content, meta)`. The router validates names, enforces the allowlist, sanitizes meta and frames the content; the producer owns its transport and wire protocol. The MCP signal channels (channels.json) are the first external producer: decoding `notifications/minimal/signal` is `mcp::ParseSignalNotification`, and the router no longer knows MCP exists. That is the seam the MCP client needs to leave core.]* *[Postscript 2: the service also subscribes a live session after it exists -- `Subscribe(session_id, selector)`, validated like a declared selector and its channel brought up the same way; it neither forces `wake_on_injection` nor adds channel instructions, which are fixed at start. Its first consumer is the `subagents` plugin, wiring a parent and its child to each other: core no longer applies the default subscriptions (`AddDefaultSubscription`) to a session that starts owned (a child's start), so whoever starts one decides what it hears.]*
- **Another core-provided service is `core.child_sessions`** (`agent/child_session_service.hpp`, implemented by `ChildSessions`): the in-process way a plugin starts a CHILD SESSION -- a launched run another session's model started, in its launcher's unit (root and depth stored with it), owned by it while its task runs -- or gives an existing child a new task (`Continue`). It is what lets `spawn_subagent` be a plugin: before it, a subagent was core because "making it a plugin means exposing session creation across the ABI". The split it encodes: core does everything that makes a child attached and run, the caller decides when, how many and what for -- whether a parent may start a given child at all is the caller's permission. A child's **role** (its preset's tools and rules) is its own, never its parent's; it inherits the **stance** (the operator's config, the run mode the user picked, allow-only and bypass included), and the grants a person gave for the run (they are the unit's: § *Consent scoping* in ARCHITECTURE.md). `Start(ChildSpec)` resolves the child's preset (the parent's effective one when none is named; the caller's `model` wins, else the preset's `model:`, else the caller's `fallback_model` when it resolves, else the parent's model) and prepends the caller's `system_prefix`, hands the plan to the caller's `prepare` (`ChildPlan{preset_key, preset, max_turns}`: return a refusal, or rewrite the seed), activates the tool sources, mints the row as a launched run in the parent's unit (rolled back on failure), builds the session OWNED by the parent with its run mode and `ChildSpec::withheld_tools`, announces it (`SessionLaunchedEvent`) on every live session above it in its unit, calls `on_started(child_id)` (wire here what must precede the child's own events), and submits the task as a **seeded turn** (`Session::SubmitSeededTurn`: no `user_prompt_submit`, no turn gates, no `@`-mention expansion -- a model wrote it). `on_finished(ChildOutcome)` fires exactly once for every child `Start` returned, on every exit path; `ChildOutcome` is `TurnResult`'s public part. A failure is `ChildStart{error, detail}` with a `ChildStartError` kind -- core logs the operator's reason, the caller words what its model reads, so core's text names no plugin. `Continue(child_id, ChildSpec)` gives a child -- live, or stored and reopened through the resume path at its stored place -- a new task under the same spec, owned by the caller: only the child's launcher or a session above it over the launch chain may (`kNotLaunchedHere` otherwise; `kUnknownSession`, `kNotAChild`, `kBusy` while its task runs, `kPruned`), and a different preset or model is switched to, sticky, on the child's worker before the task (`TaskSwitch`). `PlaceOf(session_id)` answers a session's root and depth, live or stored. `Terminate(child_id)` ends a child -- children only (a session that tops its own unit is never touched), with what it owns (the registry's cascade), and a no-op for one already gone. Each task's end is announced too (`SessionLaunchEndedEvent`). Like `core.session_support`, it is Provided before `Seal()` and `Wire()`d once the registry exists. First consumer: the bundled `subagents` plugin.
- **Per-session withheld tools.** `SessionParams::withheld_tools` (copied into `LoopConfig::withheld_tools`) are declared tool names a session is never offered and may not call -- a session property, unlike a preset's `tools:`, so neither the preset nor a later `/agent` buys them back; matched through `ToolRegistry::OriginalNameFor`, so an alias is withheld with its tool. A child's are what its starter names (`ChildSpec::withheld_tools`), never its parent's. First consumer: the `subagents` plugin's depth limit (a child at the deepest level allowed never gets `spawn_subagent`).
- **A host plugin's contracts can serve a consumer that is not a strategy.** node exports `minimal/ext/node/contracts.hpp` and Provides `node.contracts` (`ContractService`): a preset's node contract (`ContractOf(tool_config)`: its input and output schemas) and the input check the node's own input gate runs (`CheckInput(schema, input)`). The `subagents` plugin (`USES node`) makes a node preset's input schema a form of the spawn tool's `task` (an `anyOf` on the property) and checks a JSON task against it when seeding the child, before the child starts -- a child's seeded turn never meets the input gate. Without node loaded, `Find` is null and no preset is a node.

**Hole.** One `.so` cannot reach another's state. For bash that is by design (a plugin owning its own state is the point), but the design stopped at ownership without providing the sanctioned way *to ask*. `SessionObserver` covers ordered notification, not queries; `CommandContext` deliberately hides other plugins' state (`command_context.hpp` says so explicitly).

**Suggested architecture.** A service registry, in the same shape as every other registry:

```cpp
// src/server/plugins/include/minimal/plugins/service_registry.hpp
class ServiceRegistry {
public:
    // Register an abstract interface under a name. Ownership stays with the
    // plugin; the registry holds a non-owning pointer for the process lifetime
    // (plugin handles are never dlclosed -- § Server plugins).
    void Provide(std::string name, void* service);
    // Named lookup. Null when absent: the provider plugin may be disabled,
    // which is a runtime condition, not an error.
    void* Find(std::string_view name) const;
};

// plugin_abi.h
void minimal_plugin_register_services(minimal::plugins::ServiceRegistry&);
```

Rules that keep it from becoming an event bus or a hidden dependency:

- **Typed at the edges, named in the middle.** The provider plugin declares its interface header (e.g. `bash_state.hpp` shipping with `tools-bash`); a consumer `static_cast`s the result of `Find` to it. The name is the only coupling; the header is the contract, under the same source-compatibility model as everything else.
- **Additive, like tools.** Many plugins may each provide services. Name collisions resolve through name resolution (services are a slot namespace), so they are fatal, not shadowed.
- **Registration-time only.** The registry is sealed after plugin load (`main.cpp`, right after `LoadAll`); from then on the map is read-only, which is what makes unguarded `Find` from session workers and the command pool safe without a lock. A runtime `Provide` — a plugin holding its registration context and calling in later — is logged and ignored, not raced.
- **No bus, no subscribe.** Push already exists (`SessionObserver`); this is pull, deliberately. An event bus would put the ordering/concurrency burden back on plugin authors — exactly what the serialized observer dispatch was designed to remove.

The first consumer justifies the pattern: `/restart-shell` lives in `tools-bash` because bash state is unreachable; a service lets others build on that state without `tools-bash` exposing its internals. It is also the dispatch target the server half of 2.5 needs.

**Cost.** Moderate — small code, one new design rule (a name-resolution namespace, sanity-check wiring).

### 2.3 No per-plugin config beyond one verbatim blob

**Status: landed.** Implemented as specified below, with one deviation: the bundled plugins' knobs did **not** stay in `tools_settings` — `tools-bash` and `tools-fs` moved their knobs to their own `plugins.json` `config` objects with no `tools.*` fallback (the "optional per plugin" migration exercised immediately, strict rather than backward-compatible). The `tools_settings` channel was later removed: no plugin read it, and it was the one thing keeping `settings.json`'s `tools` section from being strict. A plugin's only configuration channel is its own `config` object. **Later moved:** the blob left `plugins.json` for its own file, `plugins.d/<name>.json` (one per plugin) — one giant file of per-plugin blobs was painful to edit by hand or from a shell, and gave the planned per-plugin tooling (CLI, schema, config UI) nothing addressable. `plugins.json` now says only which plugins load; a leftover `config` key there is a startup error naming its new file. The ABI is unchanged: `context.config` still carries the object verbatim. **Later still:** a plugin that declares no config schema (no config symbol at all) takes no settings, so core refuses any key in its file but `permissions` and comments -- a typo there used to be ignored silently.

**Hole.** Only tool-registering plugins receive configuration: `ToolRegistrationContext::tools_settings` is the verbatim `tools` object from `settings.json`, and it reaches only `minimal_plugin_register_tools`. A provider, observer, or command plugin has no sanctioned way to read its own settings, and a tool plugin cannot get anything but the `tools.*` slice.

**Suggested architecture.** Generalize the context and give it a per-plugin slice:

```cpp
// plugin_context.hpp (the hooks: plugin_abi.h)
struct PluginRegistrationContext {
    // This plugin's own config, verbatim. Source: an optional "config" object
    // on the plugin's plugins.json entry:
    //   {"plugins": [{"file": "tools-bash.so", "config": {"max_output_bytes": 4096}}]}
    // Core imposes no schema -- the plugin owns its slice's shape.
    nlohmann::json config = nlohmann::json::object();
};
void minimal_plugin_register_tools(ToolRegistry&, const PluginRegistrationContext&);
void minimal_plugin_register_provider_factories(ProviderFactoryRegistry&,
                                                const PluginRegistrationContext&);
void minimal_plugin_register_session_observer(SessionObserverRegistry&,
                                              const PluginRegistrationContext&);
void minimal_plugin_register_commands(CommandRegistry&,
                                      const PluginRegistrationContext&);
void minimal_plugin_register_services(ServiceRegistry&,
                                      const PluginRegistrationContext&);
```

`plugins.json` is already self-maintaining and the natural home: the user already edits it to enable a plugin, so enabling *and* configuring in one file is one mental model. Malformed `config` degrades to an empty object with a warning, matching the file's existing degrade-don't-throw rule. Source compatibility makes the signature sweep a rebuild, not a break.

**Cost.** Low — loader plumbing plus the config loader; one ABI signature change across all `register_*` symbols.

### 2.4 No MCP lifecycle participation

**Status: resolved by moving MCP out of core.** The hole was that MCP liveness, discovery and tool registration were core, and a plugin could not react to them. The MCP client is now itself a bundled plugin (`plugins/server/mcp/`, ARCHITECTURE.md § *MCP*), so per-server usage tracking, tool auditing or mirroring are that plugin's own code, or a service it Provides -- no core observer registry is needed, and none was built. What the move did need from core is generic and reusable: reserved tool namespaces and tool groups, tool sources, plugin permission models, the `core.signals` external ingress, `report_warning`, and `minimal_plugin_shutdown`.

### 2.5 No UI surface for server-plugin data

**Status: LANDED.** The unary `PluginCall` RPC and the streaming `PluginSubscribe` RPC are both implemented in `session_service.cpp` and dispatch through §2.2's registry. Two dispatch conventions share the channel, and they cannot collide: a plugin can Provide a `PluginEndpoint` under **`<plugin_name>.endpoint`** (`PluginEndpointServiceName` — `Call` answers unary requests, `Subscribe` pushes to a `PluginSubscriptionSink` until the subscriber disconnects), or a `PluginRpcHandler` under **`<plugin_name>.rpc`** (`PluginRpcServiceName`; unary only, dispatched through `DispatchPluginCall`). `PluginCall` tries the `.endpoint` first, then falls back to `.rpc`; `PluginSubscribe` dispatches to `.endpoint` providers only. Both suffixes keep the dispatch target clear of plain §2.2 service names. Core defines the convention, never the payloads; `DispatchPluginCall` is grpc-free and unit-testable, and the transport only maps outcomes to statuses (`NOT_FOUND` = plugin disabled/absent, `INVALID_ARGUMENT` = bad request or handler refusal, `INTERNAL` = handler threw). `checklist`, `cost-tracker` and `mcp` each Provide a `.endpoint`, and their client views (`checklist-view`, `cost-view`, `mcp-view`) hold `PluginSubscribe` push streams, falling back to polling only when the stream is unavailable. `checklist-view` is also the in-tree side **view** (`checklist.panel`), fed by the client `FocusProvider` seam (which tab/session the user is on, the component-side twin of the status segments' per-render session id). The client half is unchanged, below. **Hole remaining.** A plugin command's result has exactly one sanctioned presentation (since §4.4: a status line or a named view — never a chat row), and a plugin tool renders only as a generic collapsible row unless the plugin ships a client-side renderer.

**Suggested architecture.** Two halves, split because they land in different tracks:

- **Server half (with 2.2):** ~~the generic `PluginCall`/`PluginSubscribe` RPCs from § *Client plugins*~~ — both done as above (`PluginCall` serving `.endpoint` and `.rpc`; `PluginSubscribe` serving `.endpoint` push).
- **Client half:** `ViewRegistry` + `ToolResultRendererRegistry` per § *Client plugins* — the renderer slot first, views and other slots later.

The design intent is unchanged from `ARCHITECTURE.md`: one generic channel, plugin-owned JSON, renderers keyed by tool name with fallback to default rendering. What this document adds is the server-side dispatch story — 2.2's registry is what `PluginCall` routes *to* — which `ARCHITECTURE.md` leaves implicit.

**Cost.** Moderate; sequenced with the client half.

### 2.6 No model auto-discovery

**Status: landed.** Implemented with three decisions: the sanity check is **network-free** (structural warnings only — "unreachable" means no catalog registered for the kind, never a startup probe); **no persisted cache and no TTL** (the server is short-lived, so a runtime cache needs neither, and a month-old cached window is the exact staleness this seam exists to eliminate); and **`/providers refresh` shipped in v1** (evict + refetch now, per-provider outcomes, `RunsBesideTurn()` so it runs beside live turns — fetches run under per-provider gates, never the global config mutex, and `Resolve` returns a snapshot, so a hung catalog costs its own 10 s and a refresh never dangles a concurrent reader). The implementation reads one more field than the sketch below: vLLM reports its window as `max_model_len`. Resume after a backend's model list changed needs no mechanism — it degrades to today's fail-loud session-creation error, now distinguishing "discovery succeeded, model not served" from "discovery failed: <reason>". *[Update: the `/providers` command was later removed — its listing role moved to the client's `/model` picker over the session-free `ListModels` RPC, and its refresh role to `ListModels(refresh_discovery)` (the picker's ctrl+r).]*
*[Later update: the runtime cache is additionally warmed in the background right after the server starts listening (`server.discovery_warmup`, default on) — the lazily-resolved cache meant a freshly started server's `/model` picker listed static models only until a manual ctrl+r. The warm-up never delays startup. It first had a wall-clock budget of its own and detached its worker past it; it is now a pending task (`core.pending_tasks`), so the server stays up until it finishes and no longer, each catalog's transport timeout being its bound. It also resolves every configured model once, so a metadata catalog's first lookup happens there; at exit it is joined after plugin shutdown, which abandons a plugin's download in it.]* *[Later update, 1.2: the start-up warm-up is gone. Listings persist in the data dir (`model-discovery.json`) and a fresh server serves them at once; a session resolves its model without fetching (`ResolveCached`, taking an unlisted model or a known effort word on trust); an interactive client's start (lists missing, with no good fetch, or older than five minutes, in the background) and ctrl+r refresh, each endpoint fetched once and all in parallel, a concurrent refresh joined; otherwise a full `Resolve` (a model lookup that is not a session start) still fetches a listing that is missing or due, as before. The warm-up made every headless run pay for — and, in bursts, rate-limit each other on — catalog fetches it did not need, and the in-memory cache it filled died with the server seconds later.]*

**Hole.** Every `<provider>/<model>` a session can use must be hand-written into `providers.json`, including `context_window_tokens` — the field window-relative compaction triggers resolve against (§ *Context compaction*). Yet the servers themselves report most of it: OpenRouter's `GET /models` carries `context_length` and pricing; **llama.cpp's `/v1/models` carries model metadata including context size**; vLLM serves `/v1/models` (ids, no context). Nothing consumes any of it. The result is that the one config field with real consequences for correctness (compaction firing at all) is also the one most likely to be stale or absent — and a provider serving fifty models is unconfigurable by hand in any practical sense.

**This is not an OpenRouter feature.** The discovery shape is identical across OpenAI-shaped servers — a GET on the same base URL — so it belongs in the plugin surface, not in one provider plugin. llama.cpp is the proof: with the seam below, llama.cpp gets discovery from the *existing* `provider-openai` plugin with zero new code, and OpenRouter becomes a small increment on top (pricing, richer metadata) rather than a from-scratch provider.

**Suggested architecture.** A catalog registry keyed by the same kind string the provider factory uses — a second registry, not a capability query on `LlmProvider` (the two-method interface stays two methods; note `ARCHITECTURE.md` § *LLM provider adapter* deleted a capability-query layer for having no users — this is its user, arriving as a registry instead):

```cpp
// src/server/llm/model_catalog.hpp
struct DiscoveredModel {
    std::string id;   // the <model> half of <provider>/<model>
    std::optional<std::int64_t> context_window_tokens;  // feeds compaction + status bar
    nlohmann::json metadata;  // pricing, quantization, ... -- opaque to core
};

// Implemented by a plugin; fetched from the provider entry's connection.
// ProviderConfig::model_name is unused here -- a catalog lists, it does not chat.
class ModelCatalog {
public:
    virtual std::vector<DiscoveredModel> List(const ProviderConfig&) = 0;
};

// plugin_abi.h -- optional, keyed by the same kind string as the provider factory:
void minimal_plugin_register_model_catalogs(minimal::llm::ModelCatalogRegistry&);
```

Core side — the seam this needs:

- **`providers.json` gains `"discover": true`**, and the parse stops rejecting a provider with no `models` object when it is set (`providers_config.hpp` currently throws on exactly that shape).
- **`ProvidersConfig` resolves static ∪ discovered.** `Resolve` for a model absent from the static map under a discover-entry consults a per-entry discovery cache; a miss reports both the static alternatives and whether discovery itself failed, so a typo and a dead catalog are distinguishable errors.
- **The cache is runtime-only.** Discovered models are never written back to `providers.json` — the config-read-once and never-overwrite decisions (§ *Config*, § *Bundled assets*) stand. The cache keys on the config-generation counter, like `ProviderInstanceCache`.
- **Failure posture.** Discovery is a live network call: fetched lazily at first resolve, not at startup. The sanity check *warns* when a discover-entry's catalog is unreachable (the entry may still have static models) and only stays fatal through the existing "at least one usable provider" rule — a discover entry with zero static and zero discovered models fails it as today.
- **Consumers of the static list** learn the union: the `/model` picker's listing (originally the `/providers` command, since removed), the "no such model" suggestions, and — the real payoff — `context_window_tokens` resolves from discovery when the static entry omits it, so compaction tracks the model actually served instead of a number someone typed.

The one OpenAI-shape catalog implementation (`GET <url>/models`) ships beside `provider-openai` and covers llama.cpp, vLLM, and OpenRouter alike: it parses the plain listing, and the entry's `dialect` reads each platform's window field (llama.cpp's `context_length`, else `meta.n_ctx`, else `meta.n_ctx_train`; vLLM's `max_model_len`; OpenRouter's `context_length`). Without a dialect a listed model has no window. Config knobs for it (model filters, refresh) ride the per-plugin config of 2.3 when that lands; none are required for v1 of the seam.

**Cost.** Low-moderate — the plugin half is small; the work is the `ProvidersConfig` lazy path and the four consumers. Independent of E and G.

### 2.7 Metadata catalogs (enrichment defaults)

**Status: landed.** The bundled producers are `metadata-modelsdev` ([models.dev](https://models.dev)) and `metadata-huggingface` (a self-hosted model's ladder from its upstream repository's chat template).

**Hole.** Discovery (§2.6) fills a model's window, cap and effort ladder only from what its own backend reports, and many report less than they could: a local server listed without its dialect gives no window, a plain OpenAI-compatible endpoint no ladder, a static model nothing at all. Third-party datasets know those numbers for thousands of models, across every wire shape.

**The seam.** `minimal/llm/metadata_catalog.hpp`: a `MetadataCatalog` answers `Lookup(query, match)` for a model the config already addresses, with a `MetadataAnswer` in core's own terms -- `context_window_tokens`, `max_tokens`, `efforts` (a plain list of effort words) and `thinking_toggle` (thinking can be switched off: an `@none` rung first, `MetadataEffortLadder`). No catalog's field names or reasoning shape reach core. Besides the model id, the query carries `artifact`: the weights the backend serves the model from when its listing names them (`DiscoveredModel::artifact`, set by the backend's plugin -- provider-openai asks the dialect, `Dialect::Artifact`), for a catalog that knows models by their weights rather than by a self-hosted server's alias. Plugins register through `minimal_plugin_register_metadata_catalogs`, under a backend kind or, for a catalog that knows every kind, with `RegisterFallback` and a priority (ascending, default `kDefaultMetadataFallbackPriority`; ties keep load order, which is file-name order and so says nothing about precedence). A second registry beside `ModelCatalogRegistry`, not a capability on it: that registry's kind slots are the listing catalogs', one per kind, and a dataset that serves every kind would displace them.

**The invariant.** A metadata answer only fills fields of an existing model; core never asks for an id the config or a listing did not name, so a catalog cannot widen the addressable set. That is what makes the default safe: every entry consults the catalogs unless it says `"metadata": false`.

**The fallback order**, per field: the model's own config, then the entry's provider-level config (anything the operator wrote beats anything fetched), then the backend's listing, then the metadata catalogs -- the kind's own, then the fallbacks by priority, merged field by field (`LookupForQuery`: each field is the first catalog's that has it, the ladder -- efforts and toggle -- moving whole; asking stops once every field is filled). The bundled order is models.dev, then Hugging Face. For the ladder, the backend's reading is its plugin's (`VariantParamsProvider::AdvertisedEfforts`; provider-openai asks the entry's dialect, `Dialect::EffortLadder`): a list, or "no ladder" (a reasoning toggle), outranks the catalog, and only a model the backend says nothing about (`nullopt`) takes the catalog's. Core reads no metadata shape of its own -- OpenRouter's `reasoning.supported_efforts` is the `openrouter` dialect's to read, models.dev's `reasoning_options` the `metadata-modelsdev` plugin's.

**When it is asked.** A static model whose config leaves its window, cap or ladder open, at its first resolve (a miss is remembered); a listed model, at each listing fetch, when the listing leaves its window or cap open (and the entry's config does too) or its backend says nothing about its ladder. Both run with no config lock held: a catalog may do I/O, and should wait for its data rather than guess. A throw is no answer, never a failed resolve or listing.

**No answer comes in two kinds** (`MetadataResult::unavailable`). A final one (the data does not know the model) is remembered. An unavailable one (the catalog has no data: offline, a failed download) is not, nor is a merged answer with a gap a catalog without data may still fill: a static model is asked again at its next resolve, and a listing published while the catalog was unavailable is fetched and republished at a later resolve of the provider's models, a discovery retry interval apart. Otherwise a model resolved during an outage would keep its gaps until a restart. Nothing asks at start-up: a session starts on what is cached (`ResolveCached` consults no catalog), so a catalog's first wait lands in a listing fetch or in the first full resolve of a static model, never in a session's creation.

**Per entry.** `metadata` (default `true`), `metadata_match` (`"full"` or `"substring"`, passed as `MetadataMatch`) and `metadata_provider` (a pin in the catalog's own naming, passed through verbatim). CONFIGURATION.md "Metadata enrichment".

## 3. Permission advisor — "auto" mode as a plugin

**Status: landed.** The composition below is implemented as specified: `AdvisedPermissionChecker` over the wire checker, substrate untouched, `settings.json` `permissions.advisor`/`permissions.advisor_inherit`, sanity-check warning for an unresolvable name — the full test list lives with the tests, including the E2E through the real plugin loader and the three §3.3 invariant proofs. The one implementation addition is the `SessionChannels` extraction.

**The request.** A plugin that answers tool-permission prompts automatically — rules, an LLM judge, a remote policy service — falling back to a human only when it abstains.

**The line this draws.** `ARCHITECTURE.md` currently calls the permission model "core, and never plugin-replaceable: it is the substrate everything calls into." That stays true for the **substrate**: the mode lattice, the layering of permission slices, out-of-workdir fold, run modes, and grant-set ownership remain core and unexposed (each plugin owns its tools' *rules*; core owns how they combine). What becomes pluggable is narrower — **the decision source for `Ask`**: who answers when the substrate has resolved a mode to `Ask` and no grant satisfies it. Substrate core; decision pluggable. (§ *Permission model* there is amended to say exactly this.)

### 3.1 Why the interface is ready and the wiring is not

`PermissionChecker` is already a one-method virtual interface (`permission_checker.hpp`), consumed polymorphically by `ToolExecutor` (`tool_executor.cpp:47`) — the same shape as the fakes in `tests/support/`. The design explicitly anticipated alternative implementations.

The blocker is one member declaration: `Session` holds `rpc::WirePermissionChecker checker_;` as a **concrete by-value member** (`session.hpp:276`), constructed in its member-init list (`session.cpp`). There is no seam.

### 3.2 Design: an advisor, not a replacement

Do **not** let a plugin implement `PermissionChecker` outright. The wire checker is load-bearing (registration-before-publish ordering, cancel → Deny mapping, grant filtering); replacing it loses the human path, which is the one thing the permission gate exists to guarantee. Instead a second, narrower interface composes *above* it:

```cpp
// src/server/tools/permission_advisor.hpp

// Answers an Ask automatically, or abstains. nullopt falls through to the wire
// checker -- the human. An advisor therefore narrows what reaches a person; it
// can never widen what runs, because everything below it holds (§ 3.3).
class PermissionAdvisor {
public:
    virtual std::optional<PermissionResponse> Advise(const PermissionRequest&) = 0;
};

// plugin_abi.h
void minimal_plugin_register_permission_advisor(minimal::tools::PermissionAdvisorRegistry&);
```

Cancellation reaches the advisor the way it reaches every blocking component on the worker — an `is_cancelled` predicate delivered alongside the request (a small `AdvisorContext`, or one field on `PermissionRequest`; either is additive).

Composition in `Session`, after the checker-injection change below:

```
Ask resolved by the substrate (modes, run mode, grants)  -- unchanged
  → advisor registered AND enabled for this session?
      → Advise(request)
          Allow/Deny → done (this invocation only; no grants minted)
          nullopt    → wire checker → the human
      → (advisor throws) → wire checker -- one plugin's failure is not a lost turn
```

### 3.3 Why the hard invariants already hold — the reason the cost is low

An advisor sits **below** `ResolveMode` and **above** the wire checker. Everything dangerous is enforced substrate-side, before the advisor is ever consulted:

| Invariant | Where enforced | Effect on an advisor |
|---|---|---|
| `AlwaysDeny` short-circuit | `ToolExecutor::PrepareGuarded` | Never sees a denied tool at all |
| Rules + out-of-workdir fold | `ToolExecutor::Explain` | Cannot overturn a `write: deny` |
| Run mode (`AllowOnly`/`Bypass`) | `ToolExecutor::Explain` (`apply_run_mode`) | Under `AllowOnly`, `Ask` → `AlwaysDeny` short-circuits *before* the advisor — an auto-approver cannot smuggle approvals into headless runs. `Bypass` turns `Ask` → `AlwaysAllow` the same way; `AlwaysDeny` is preserved |
| Grant minting | `AdvisedPermissionChecker` discards an advisor's `granted_keys`; the human's pass the disclosure filter in `ToolExecutor` | An advisor mints nothing |
| Cancel semantics | Template exists: `wire_permission_checker.cpp` maps cancel/no-answer → Deny | Must map cancellation → abstain or Deny; never block through a cancel |

Zero changes to `clamp_run_mode`, `most_restrictive`, the permission layering, or child sessions. The advisor inherits all of it by position.

### 3.4 What actually has to change

1. **Checker injection in `Session`** — the only structural change, with one prerequisite: `WirePermissionChecker` is built from `Session`'s `queue_`/`pending_`, so a *composed* checker cannot be built until those exist outside `Session`. They are extracted into a per-session `SessionChannels` block, created by the params producer and owned by `Session` through a `shared_ptr`. `SessionParams` gains `std::unique_ptr<tools::PermissionChecker> permission_checker` (null → `Session` constructs the wire default from the channels); producers compose `AdvisedPermissionChecker(advisor, wire)` when an advisor is configured. Small, mechanical, testable with the existing fakes.
2. **`PermissionAdvisorRegistry` + ABI symbol + loader wiring** — the pattern exists four times live and twice prepared-but-unwired (`plugin_abi.h:94-97`).
3. **Composition** — an `AdvisedPermissionChecker` decorator wrapping {advisor, wire checker}: try advisor, fall through on abstain or throw. `ToolExecutor` is untouched; it still sees one `PermissionChecker`.
4. **Config + selection.** Not a new `PermissionRunMode` — adding `Auto` to the ordered enum would touch `apply_run_mode`, `clamp_run_mode`, the wire enum, and the run mode a child inherits for no gain over selection. Instead: `settings.json` `permissions` gains `"advisor": "<plugin-name>"` (`/config` offers the plugins that registered one). The named advisor applies to **top-level sessions by default and to subagents only if opted in** (`"advisor_inherit": true`) — an auto-approver silently governing children the user never sees run is not a choice to make for them. The startup sanity check reports an advisor naming no loaded plugin (warning, the `naming_model` pattern).

### 3.5 Contract obligations on the advisor

- **Blocking-safe by construction, cancel-aware by contract, budgeted by the host.** `Advise` runs off the session worker (a bounded check spins it up on its own thread) with `settings.json` `permissions.advisor_timeout_ms` as its budget — default 30 s, `0` disables the budget and restores fully synchronous `Advise`. A well-behaved advisor answers inside the budget; one that hangs — an external decider that ignores both its cancellation predicate and the clock — costs one abandoned, self-contained thread, and the wire checker (the human) is prompted at the budget's edge. The wait polls the cancel source, so a cancel or `Terminate` abandons the wait before the budget is spent: a wedged advisor can never wedge the worker join, the reaper, or process shutdown. Without the budget, an advisor violating its contract would deadlock all three.
- **Owned values.** `PermissionRequest` arrives by value into the advise thread; an advisor must not stash references (the same rule as `SessionObserver` payloads — the worker's stack unwinds after the call).
- **No grants.** An advisor's answer decides one invocation; any `granted_keys` it returns are discarded. This reverses an earlier "grants are advisory" rule: a grant is blanket per binary and holds for every session of the run, so one confident allow of `git status` would silence the advisor *and* the human for `git push --force` for the rest of the run — including children deliberately left without the advisor. The cost is one `Advise` per gated call.
- **Source compatibility.** The advisor interface is frozen surface the moment it ships; the same rebuild-guard model applies.

### 3.6 Difficulty

**Low-moderate.** The substrate needs nothing; the semantics dominate the code.

| Piece | Size |
|---|---|
| Checker injection in `Session` (`SessionParams` + member change) | small |
| Registry + ABI symbol + loader + `main.cpp` wiring | small (pattern exists ×4) |
| `AdvisedPermissionChecker` decorator + abstain composition | small |
| `advisor` setting + loader + sanity check | small |
| Selection semantics (subagent default-off, inherit opt-in) | moderate — decisions, not code |
| Tests: unit + integration + E2E over a real socket | moderate |

Depends on nothing unbuilt.

## 4. TUI: core vs. pluggable

This section is the spec the client leaves its seams against; `ARCHITECTURE.md` § *Client plugins* defers to it. The client follows the same placement test as the server (`ARCHITECTURE.md` § *Core vs. plugin surface*): (1) can core run without it? yes → plugin; (2) if not, is it interchangeable — could a user write their own? yes → a slot with a bundled default; no → core. Plugins are trusted in-process code, so core enforces robustness and ordering, never distrust: "a plugin could misrender X" is no reason to keep X in core.

The result: **client core is the machinery that hosts plugin-registered views.** All presentation is plugin surface. The split is being reached in phases; §4.2 gives each slot's status, and a default marked *moving* still lives in core.

### 4.1 What stays core

- **State + transport**: `SessionClient` (demux by `session_id`, drain-before-`Finish`, attach obligations), `SessionState`/`AppState`, the tab model (one tab per unit of work, its member index fed by launch events and the status watch, the session slots and when they attach), tab states/attention *derivation from wire events*, unit lifecycle, scrollback virtualization against `GetMessages`, the streaming buffer lifecycle.
- **Composition**: the frame layout (`app.cpp`, `ResizableSplit` proportions), one modal stack with fixed layering (the prompt layer topmost, §4.3), panel focus and Escape routing (`EscapeAware`), keybinding dispatch (`keybindings.json` → core actions and view ids).
- **Orchestration**: the verbs a plugin invokes instead of touching state — new/open/close tab, show, pop out, interrupt or end a member of the focused unit (`HostActions::SelectMember`, `PopOut`, `StopMember`, `TerminateMember`; core also opens a run group), set a tab's model or agent (the staging for a tab without a session stays inside), delete a session, switch theme (`HostActions`, planned) — and the reads behind them (`ClientApi`: `ListModels` is live beside `GetMessages` and the plugin channel; agents, sessions and subagents land with the pickers that need them).
- **The plugin host**: registries, name resolution and collisions, required-slot checks at startup, `OnShow`/`OnTheme`, redraw requests from worker threads, throw containment.
- **The prompt mechanism**, not its rendering: register-before-publish, first answer wins, timeout, cancel, the tab's Waiting state, fail-closed when nothing renders a prompt.
- **Shared vocabulary**: theme roles and loading; the SDK contracts plugins render against (widget specs and callbacks, and the pure models beside them — `schema_form_model`, `model_picker_model`).

The "write a different frontend" tier shrinks to exactly this list. Not on it, unlike earlier revisions of this section: the prompt editor and the permission/confirmation modal — both now slots (§4.2).

### 4.2 The slot surface

| Slot | Kind | Default | Status |
|---|---|---|---|
| Tool-result renderer (keyed by tool name) | additive | generic collapsible row | live |
| Display-kind renderer (keyed by display-payload kind) | additive, with fallbacks | bundled `chat-renderers` (fallbacks) | **live** |
| Message-kind presentation (agent/thinking/tool-activity/system) | additive, with fallbacks | bundled `chat-renderers` (fallbacks) | **live** |
| Chat surface (the whole chat view) | **exclusive, required** | bundled `chat-view` | **live** |
| Markdown engine | **exclusive**; absent → plain text | bundled `markdown-md4c` | live: fenced code through `ClientPluginRegistrationContext::highlighter` (the host's highlighter over every grammar); a debounced stream asks for its frame with `HostUi::RequestRedrawAfter`; `RenderWith(text, theme, MarkdownOptions)` reads a source per options (the user's own messages: no math spans, indentation kept) -- an engine that ignores them renders as `Render`; core keeps only a plain-text fallback |
| Syntax-highlight languages (keyed by language) | additive, collisions fatal | bundled `syntax-grammars` | live: a grammar brings its node-type table, its function-name positions and its fence aliases; core keeps only the highlighter |
| Prompt renderers (keyed by prompt kind) | additive; `permission`, `permission_batch` and `confirmation` **required** | plugin kinds: their pair's view; core kinds: bundled `consent-prompts` | **live** |
| Widget kit (filterable menu, schema form, model selector, the filterable paged list/tree and its finder, modal chrome; a confirm dialog to come) | **exclusive, required** | bundled `ui-kit` | live: every plugin view builds on it; core has no kit of its own |
| Prompt editor | **exclusive, required** | bundled `prompt-editor` | **live** |
| Tab bar | **exclusive**, optional | bundled `tab-bar` | **live** |
| Notice line | **exclusive**, optional | bundled `notice-line` | **live** |
| Tools panel (cross-session tool activity) | a bundled panel view | bundled `tools-panel` | **live** |
| Status-bar segments (keyed by segment id) | additive; **each segment places itself**, `ui.json` overrides by id | bundled `session-status` | live: every segment is a plugin's; a segment renders from the focused tab's `TabStatus` (the shown session's state, and its unit's: `member_path`, root first, and `unit_counts{total, running, waiting, failed}`), tints by theme role, and declares its priority and an optional column cap |
| Views (Panel/Side/Modal) | additive | — | live; every picker is a bundled plugin view, and `checklist-view`'s `checklist.panel` and `session-view`'s `unit.tree` are the side views (the frame's left column; PLUGINS.md, "Where a view goes"). `selection-view` (`agents`, `models`, `subagent-models`) and `session-view` (`sessions`, `subagents`) are opened by view id -- the names the server's view_hints use -- by core's commands and keys; `help-view` (`/help`, `/keymap`) and `theme-view` (`/theme`) open themselves from their own commands |
| MentionResolver (server-side) | exclusive, **first registration wins** (a second warns and is ignored), unlike the client's slots above | `PrefixMentionResolver` — live: `SessionServiceImpl` resolves through `MentionResolverRegistry::Active()` | live |
| Attention source | additive | core event derivation | live |
| Theme sections (config) | namespaced roles | core roles | live |

**Slot semantics.** Two plugins claiming an exclusive slot is **fatal at startup, naming both** — the additive collision rule (every claimant is recorded under the slot's name, and the startup name resolution reports it). First-registration-wins would make the outcome depend on load order, and bundled plugins load first, so a bundled default could never be replaced; replacing one means disabling it in `client-plugins.json` (the server's tool-replacement path). Core registers a default only into a slot no plugin claimed. A **required** slot left empty after load refuses startup, naming the slot -- the server's "no provider" rule; so does a required prompt kind (`permission`, `permission_batch`, `confirmation`) no renderer claimed. `tui_bootstrap_test` runs the TUI with no plugins and with only one of the required four (`ui-kit`, `consent-prompts`, `prompt-editor`, `chat-view`), which must refuse, and with all four, which must start. An optional slot left empty degrades: no tab bar, plain-text markdown.

**Widget kit.** `WidgetKit` in `sdk/widgets.hpp`; a plugin reaches it through `ClientPluginRegistrationContext::widgets`, a host proxy resolving the slot per call (the kit's plugin may load after its consumers; the slot is required -- the bundled `ui-kit` fills it -- and filled before any view's `component()` is built). The SDK defines the contracts (`sdk/widget_types.hpp`): `FilterableMenuSpec`/callbacks and `MenuRow`, `SchemaFormState`/callbacks, the model selector's spec, modal chrome, the confirm dialog — with the pure models beside them; the kit implements the factories. A consumer calls the slot, never another plugin, so no plugin depends on another, and replacing the kit restyles every view built on it at once. The kit holds no data path: a consumer injects its fetch (the model selector takes a function answering the model list, so core's own uses and a plugin's `ClientApi` feed the same widget). The list widget is the same split: the SDK's `ListModel` (`sdk/list_model.hpp`, implemented in client core like `schema_form_model`) pages a consumer's `ListDataSource` by filter state and cursor, fetches a tree's children lazily, keeps the cursor, the virtualization window and the remembered state per scope; the kit's `ListView` (embedded, navigation only) and `ListFinder` (a modal that takes text) only draw it and map keys to it. Core hosts it with three seams: `ViewSpec::actions` (a view's own keys, registered and listed like a slot's, matched through `ClientPluginRegistrationContext::keys` while the view has the keyboard), `HostUi::PanelRows()` (a panel's rows in the frame being drawn, so a list draws what fits) and the focus rule that a printable key a focused panel declines goes back to the prompt with the keyboard -- the prompt stays the one text input. The tasks view is its first consumer (PLUGINS.md, "The list widget").

**Prompts, permission included.** `PermissionRequest` and `ConfirmationRequest` stay core's own questions on the wire (`ARCHITECTURE.md` § *Asking the user*); only their rendering moved, as three prompt-renderer kinds the bundled `consent-prompts` plugin fills (the quit confirmation is a `confirmation` too). A tab answers for its whole unit of work (`ARCHITECTURE.md` § *Approvals across a unit*): core gathers the questions of every member it is attached to, shows the oldest first, and gives several waiting permissions as ONE list. Core builds the payloads and reads the answers:
- `permission` -- payload `{tool_name, plugin (the tool's owner, "" for core's own), summary, complete, reason, preview (what the call will change, display only; ARCHITECTURE.md § *Consent scoping*), grants: [{key, label}]}`; answer `{decision: "allow" | "deny" | "deny_with_message" | "deny_and_stop", granted_keys (allow), message (deny_with_message)}`.
- `permission_batch` -- several permissions waiting in the unit at once. Payload `{items: [<a permission payload> + id, asker, origin]}`: `id` names the item in the batch (a request id alone is only unique within its session), `asker` and `origin` are the item's `PromptView` fields as JSON (`origin: {session_id, path: [{session_id, title}], elsewhere}`). Answers, as many as the user gives: `{answers: [{id, decision: "allow" | "deny", granted_keys (allow)}]}` answers those items, each once, or `{open: id}` hands the item to its own `permission` prompt (deny with a message, deny and stop, the whole preview: the list itself has no text field). Core keeps the list up while every waiting permission is one it holds and nothing it held went except through it (answered, or opened); a new request, one answered elsewhere or a send the stream refused rebuilds it. An opened item stays open in its own prompt across a rebuild, until it is answered: the new list asks the rest. A prompt or list the user has worked in (a key it took) is not rebuilt only to name its asker, so what they typed and ticked stays; a list no renderer could draw denies each item once, a send the stream refused included. A reply that is not `ANSWERED` (a renderer fault, or a dismissal), or is neither shape, denies every item not answered yet; the bundled list sends Escape as `answers` denying every item still waiting.
- `confirmation` -- payload `{kind, title, detail, options, safe_option}`; answer `{chosen}`. `safe_option` is the option that backs out without doing anything (`ConfirmationRequest.safe_option` on the wire, `commands::ConfirmationRequest::safe_option` for a server command that asks): one of `options` verbatim, or `""` when every option acts. The asker names it; a renderer never infers it from an option's wording.

The renderer's obligations are part of the kind's contract, like the markdown engine's streaming one: show the grant labels verbatim (they carry the blanket wording, § *Consent scoping*, and hold for the run: every session of the unit), say what an incomplete disclosure does not cover, never answer on the user's behalf, and **mark another member's question** -- `PromptView::origin.elsewhere` (or a batch item's), the asking session is not the one the chat shows: a line and style of its own that no prompt of the shown session has (the bundled modals' reversed `⤷ from <asker> › "<its title>"` and its place, `in <root> › … `), never mistakable for the shown session's own. Escape (or the renderer's equivalent) answers only with `safe_option`, and is no answer when it is empty; the bundled modal also starts its focus there. Core keeps the layering (the prompt layer is topmost, §4.3), the timeout and first-answer-wins, and fails closed: no renderer, a throw, or anything but an `ANSWERED` well-formed choice answers deny (permission) or `""`, the server's "do not proceed" (confirmation); granted keys are filtered to what the request offered.

**Fallback registration.** An additive registry takes a `RegisterFallback` beside `Register`: a bundled default for a key that yields to any claim of it -- `Find` answers the claim when there is one, the fallback otherwise -- with no collision; two fallbacks for one key do collide (they are recorded as `fallback:<key>`). The bundled `chat-renderers` registers every message kind and display kind this way, through the context's markdown engine and highlighter proxies; disabled, a row with no renderer reads as its plain text.

**Tab activity.** `HostUi::Activity()` answers every open tab -- one per unit of work (a session and the runs under it, a run group, or one run popped out): id, the shown member's session and state, the unit's name, the shown member's name when it is not the root (`selected_title`), `unit_kind` (`session` / `group`), `popped_out`, the unit's sessions besides its root (`members`; a group's: all of them) and how many of the unit's sessions, the root's included, run or wait (`members_running`, `members_waiting`), attention (any member waiting on the user), focus -- and the tool calls of every member the TUI is attached to as `ToolActivity` (name, summary, running/failed, start, duration, the shared live-output buffer), in a `TabActivitySnapshot` whose `version` moves only when something in it changed, so a view keyed on it rebuilds on change, not at frame rate. Its first consumer is the bundled `tools-panel` (the `tools.panel` view, ctrl+t; `output_lines` in its config).

**Tab bar.** An exclusive, optional slot (`TabBar` in `sdk/render.hpp`; bundled `tab-bar`; none registered = no bar). Each frame core hands it a `TabBarModel` -- every tab as `TabActivity`, without tool rows -- and the bar draws a row (null: no row; the bundled one hides for a lone tab of a lone session that is not waiting on the user; an overflow count carries a `!` when a tab it hides waits) and reports each cell's box into `TabBarHits` for click-to-focus. A throwing bar draws no row for that frame. Obligation: a tab with `attention` shows a color-independent mark (the bundled bar's `!`).

**Notice line.** An exclusive, optional slot (`NoticeLine` in `sdk/render.hpp`; bundled `notice-line`; none registered = no notice rows). Core owns the notices themselves -- which exist, which expire (the temporary one counts down), which is persistent (a failure kept until closed), and `notice.dismiss` -- and each frame hands the line a `NoticeLineModel`: the focused tab's persistent notice and its temporary one, a view-or-silent notice and the temporary copy of the persistent one already left out. The line draws them (null: no rows) and reports the persistent notice's close target into `NoticeLineHits`; core hit-tests the next click with it, and the click closes the notice like `notice.dismiss`. A throwing line draws no rows for that frame. Obligation: a persistent notice stays visible, with a click target, until core drops it.

**Prompt editor.** Interchangeable (a vim mode is the obvious replacement), so a slot: `PromptEditorFactory` in `sdk/prompt_editor.hpp` makes one `PromptEditor` per tab, and core swaps the focused tab's in. Core keeps what every editor needs and none should own: decoding the terminal's key encodings into events, the command catalog (already narrowed to the focused tab's usable commands), the `@`-mention RPC, the submitted-line timeline and its file (credential-bearing command arguments are dropped there, not by the editor), the submit paths and the first-message flow. The editor gets them through `PromptEditorHost` -- `SubmitChat`/`SubmitCommand` (which a line is, is the editor's call; `SubmitLine` is the usual `/` rule), `Commands`, `Mentions` (nullopt = still fetching), `History` (sequence-numbered, so a browse position survives another tab trimming the front), `Matches`, `RequestRedraw`. It answers `Text`/`SetText` (help inserts, a failed send handed back), `WantsFrames` (a debounce in flight) and `Claims(event)`, asked for keys before core's bindings (after the app's own -- ctrl+c, `app.quit`, the panel focus cycle -- and never while a panel holds the keyboard): true keeps a key from those bindings -- the bundled editor claims an open suggestion list's keys; a modal editor would claim Escape. Its key actions are its own (`Actions()`: id, default key, description, and any fixed keys it also answers on whatever keybindings.json says -- the bundled editor's word aliases), registered into the keymap at startup and listed in the keymap help; startup warns when a global binding takes one of the fixed keys.

Details for the other slots:

**Message-kind presentation.** Renderers keyed by message kind, same shape as `ToolResultRenderer`; the bundled `chat-renderers` supplies the defaults the message-kind table specifies, as fallbacks. A plugin that claims `Thinking` or `ToolActivity` also draws the current turn's LIVE rows of that kind (`RowRenderContext::live` set: the text may be a partial prefix, and the row re-renders as it grows); live assistant text stays core's, which streams it through the markdown engine. The data plane — event demux, virtualization, streaming buffering — stays core regardless of who renders a row.

Rows from an assistant message carry `ChatRow::agent` / `ChatRow::model` — the agent preset and `<provider>/<model>` that produced it, persisted per message (`StoredMessage.agent_preset`/`model`, schema v9; empty = unknown). `AssistantLabel()` formats the core speaker label (`build (sonnet-4-5)`). The synthetic `ChatRowKind::Switch` row sits before the first assistant message whose agent or model differs from the previous one's (`switch_from_agent`/`switch_from_model` hold the old pair); it is never collapsible, and a plugin may claim it like any other kind.

**Chat surface.** The chat view itself, exclusive and required (`ChatSurface` in `sdk/chat.hpp`; bundled `chat-view`). The surface makes one `ChatPane` per tab; each frame core hands the focused tab's pane a `ChatFrame` built from its data plane -- the transcript window (raw stored messages, newest first; `ChatRowsFromMessages` materializes rows), the turn in flight as `ChatLiveSegment`s (text and thinking so far; tool calls as `ToolActivity`, resolved to their final state once the turn swept the live row), the queued messages, the paging flags, the effective and desired model and agent, and `breadcrumb` -- where the shown session sits in the tab's unit when it is not the unit's root (`MemberPath`, the root first; empty for the root), which chat-view draws as a row above the chat -- all on the UI thread. The pane owns everything presentational: the row cache, the live markdown streams (one `MarkdownEngine::Stream` per segment id, finalized when `streaming_finalized` says the block ended), scrolling, row focus, folding, timestamps, the "new output below" hint. Its keys are its own declared actions (`chat.scroll_up`, `chat.row_up`, `chat.toggle_collapse`, ... -- registered and listed like the prompt editor's); core routes a key bound to one to the focused pane (`OnAction`) and hands it mouse events (`OnMouse`; true = consumed). Through `ChatHost` it reads the renderer registries and the engine, names keys in its text (`KeyFor`), cancels a queued message (`CancelQueued`) and posts a tab notice. Copying is the plugin's own (chat-view's `clipboard.cpp`: the system's clipboard command locally, OSC 52 over SSH); core lends it only the terminal, through `HostUi::WriteToTerminal` (raw bytes between frames, for a control sequence no frame expresses). Core keeps the data (paging via `chat.load_older`, the live turn), the start views on a fresh session, the layout row, and containment: a pane that throws shows an error line for that tab. The fold preference is the plugin's: its config sets the start, a toggle flips every pane and is kept in the plugin's state (`HostUi::LoadState`/`SaveState`, a JSON file per plugin in the data dir).

**Status-bar segments.**

```cpp
class StatusSegment {
public:
    virtual std::string_view id() const = 0;  // what ui.json's status_segments addresses
    // Text for the focused tab's session ("" = sessionless); cheap, never
    // blocks -- it runs every frame. Color via theme roles, never hardcoded.
    virtual std::string Render(const std::string& focused_session_id) const = 0;
};
```

A segment places itself (`placement()`: a side and an order) and the host composes the bar from what is registered, so enabling a plugin is enough to show its segment; `ui.json`'s `status_segments` hides or moves any segment by id, and `minimal status-bar` prints the result. A segment that throws is hidden for the frame, logged once, and disabled after three consecutive throws.

**Markdown engine.** The md4c adapter becomes the default registrant of an exclusive slot. The contract carries the streaming semantics explicitly — complete-text render *and* the `AppendDelta`/`Finalize` lifecycle, whose debounce-and-finalize property ("partial input cannot soundly parse"; `Finalize()` always reparses authoritatively) is the **implementer's** obligation, not the host's.

**Syntax grammars.** The highlighter takes additive, language-keyed registrations; the vendored set registers as the defaults; two plugins claiming `python` is fatal (a slot namespace in the client's name resolution).

**Observers.** `minimal_client_plugin_register_observers(ObserverRegistry&, ...)` registers an `Observer`: typed host events pushed instead of polled -- `OnTabOpened` / `OnTabClosed`, `OnFocusChanged` (the focused tab, or its session, changed), `OnTurnStarted` / `OnTurnCompleted(tab, completed)`, `OnSessionMetadata` (merged name/model/agent/permission mode), `OnUnitMembers(tab, sessions)` (the tab's unit grew or shrank; also once for a tab opening on a unit of several). Every call arrives on the UI thread between frames, in the order the host observed the changes; the host derives them from its tab table, so nothing is missed between frames (turns are counted, not sampled). Keep them cheap; a throw is contained, and an observer that keeps throwing is disabled. cost-view and checklist-view use it to follow focus without a status segment being rendered.

**Attention sink.** Plugins receive an `AttentionSink` at registration and may raise/clear a tab's attention; core event derivation remains the default source and a plugin raise wins until cleared. The `!` glyph stays the only color-independent signal, whatever raised it.

**Theme sections.** `themes/*.json` gains optional namespaced sections:

```json
{ "name": "dark",
  "colors": { "...core roles..." },
  "sections": { "git_plugin": { "branch": "#7dd3fc" } } }
```

A section's roles are addressable only as `git_plugin.branch`, merged **after** core roles so a plugin can never shadow one. A section naming no loaded plugin is warned about when the theme loads -- at startup and on every `/theme` switch -- since its roles are unreachable. (Two sections with the same name cannot be reported: the JSON parser keeps the last duplicate key.)

**Tool-result display payloads.** A tool result carries its text (what the model reads) and, optionally, a display payload for clients: `ToolResult::display`, a JSON object `{"kind": "<kind>", ...}`. The tool owns *what* its result is; the client owns *how* it looks.

- **Never shown to the model.** Providers serialize `ToolResultBlock` fields by name and skip `display`; `anthropic_request_test.cpp` and `openai_request_test.cpp` enforce it.
- **Self-contained.** A renderer never parses the result text, which stays the model's input and the fallback for a client with no renderer for the kind. The one sanctioned exception is `markdown`, whose `text` may be omitted to mean "render the result text" (identical content, so a copy would buy nothing).
- **Dropped, never truncated.** Over `tools.max_display_bytes` (default 128 KiB) the agent loop drops the payload and the client shows the text; a cut diff would misrepresent the change.
- **Versioned by name.** An incompatible shape change gets a new kind (`diff2`); unknown fields are ignored.
- **Carried uninterpreted.** Persisted inside the message's `content_json`, sent as `ToolResultBlock.display_json` (a string, not a `Struct`, which would turn every number into a double).

Every result also carries the call's one-liner, `Tool::Summary(input)` (`"$ make test"`, `"TODO in src"`), as `ToolResultBlock.summary`: the live row's header is that same string (`ToolExecutionEvent.summary`), and a denied or failed result -- which has no display payload -- still says what was run. Client-only like `display`; a tool with no `Summary` override leaves it empty and the row falls back to the input JSON.

A result row tries, most specific first: a tool-name `ToolResultRenderer`, then a `DisplayRenderer` for the payload's kind, then the default row. A renderer that throws is contained and the next tier draws the row. Kinds rather than tool names are the key because `plugins.json` aliases rename tools, and because kinds are shared: a third-party or MCP tool that emits a core kind gets the core rendering without shipping a client plugin.

Core kinds (v1):

| kind | fields | emitted by |
|---|---|---|
| `diff` | `path`, `created`, `hunks[]{old_start, old_count, new_start, new_count, lines[]{op, text}}`; `op` is `" "`, `"-"` or `"+"`, and an empty side's start is the line before the hunk | `edit`, `write` |
| `file` | `path`, `start_line`, `end_line`, `total_lines`, `truncated`, `lines[]` (raw, unnumbered) | `read` |
| `process` | `command`, `cwd`, `duration_ms`, `exit_code` or `signal` (neither when unknown), `cancelled`, `timed_out`, `output` (a tail of at most 16 KiB), `output_truncated` | `bash` |
| `markdown` | `text` (optional; absent means the result text) | the checklist tools, `skill` |

A `diff` row starts expanded (it is the review surface for a change the model just made); every other tool row keeps the collapsed default unless its kind's `DisplayRenderer` says otherwise through `collapsed_by_default()` (the least-specific tier; chat-view's `fold_tools` setting and per-row toggles still win). Plugin kinds live beside the core ones: `ask` (the `tool-ask`/`ask-view` pair: `outcome`, `questions[]{header, question, selected[], other}`) starts expanded because it is the user's only record of what they answered.

**Who asks (`PromptView`).** Every renderer gets `kind`, the `payload`, `asker` -- the asking session's preset -- and `origin`: the asking session, its `path` in the unit (`MemberCrumb{session_id, title}`, the root first, the asker last; `sdk/member_path.hpp`) and `elsewhere` (it is not the member the chat shows). A plugin prompt's renderer gets the same, so ask-view marks a child's question as the consent modals do. A renderer may declare its own keys (`PromptRenderer::Actions()`, `DeclaredAction`s as a view's): registered at startup where `keybindings.json` binds nothing, listed in the keymap help, and matched by the renderer through the context's `ActionKeys` while its prompt is up -- the batched list's `approvals.*`.

**Plugin prompts.** A server tool that must block on a human answer whose *shape* belongs to it calls `ToolContext::prompt_user({kind, payload})` (`minimal/tools/prompt.hpp`) and gets back `{outcome, answer}`. Core carries the payload and the answer as opaque JSON (`PluginPromptRequest`/`PluginPromptResponse`) and owns only the mechanism shared with the permission and confirmation prompts: register-before-publish, first answer wins, `PromptResolvedEvent`, `sessions.unattended_prompt_timeout_seconds`, the tab's Waiting state. The client routes a prompt to the `PromptRenderer` a client plugin registered for its kind (`minimal_client_plugin_register_prompt_renderers`), shown in the modal slot below the permission and confirmation modals; a kind nobody claimed, a renderer that throws, and the headless client all answer `UNAVAILABLE`, so a worker is never left parked. Outcomes: `Answered` (the tool validates the answer against its own request), `Dismissed`, `TimedOut`, `Cancelled` (turn cancel or session end) and `Unavailable`. A renderer's `PromptReply` may set `stop_turn` with a dismissal: the host relays the dismissal, then cancels the turn (the ask modal does this on Escape, the turn-cancel key everywhere else). The bundled pair is `tool-ask` (kind `ask`) and `ask-view`; a plugin modal draws its chrome with the widget kit (`ModalFrame`, `ModalRule`), as the consent prompts do, so it looks the same.

### 4.3 Rulings from the architecture review

1. **Command enumeration is a wire gap.** `ListCommands` — unary, returning name/summary/usage/kind/display/runs-beside-turn per live command. The global half cannot change mid-connection (plugins load at startup), but project commands can (edited `commands/*.md`), and tabs can sit in different projects: the TUI pulls it per tab scope (`session_id`, or a sessionless tab's `project_root`) through `CommandCatalogCache` -- answering from the last known list and refetching in the background at most every 2 s while autocomplete or `/help` is open. Without it, plugin commands are invisible to `/`-autocomplete.
2. **Redefining bundled tools is allowed, and rendering core tools is allowed.** Bundled tools are themselves plugins — disabling and replacing via `plugins.json` is the designed path — and a third-party renderer for a *core* tool (a diff view for `edit`) is as legitimate as one for a plugin tool. Duplicate registrations are fatal; a renderer's key is a slot (it names the tool it draws), so a duplicate is resolved by disabling one plugin rather than by an alias.
3. **Client plugins own their data path.** A plugin view wanting live data subscribes itself through the generic `PluginCall`/`PluginSubscribe` channel; core transports and never interprets plugin payloads.
4. **The prompt layer is topmost.** Permission, confirmation and plugin prompts render above every view; no view can mask one or steal its input. A layering rule the host enforces whoever renders the prompt -- not a trust boundary against plugins (§4 preamble). Invariant, tested.

### 4.4 Command results never enter the chat

**The ruling:** the results of `/` commands must not be rendered as chat messages and must not reach the model. `git tree` or a session list fed to an LLM makes no sense. One clarification of current state: command results are *already* wire-events only — appended to no history and sent to no provider, because commands bypass the agent loop by construction. The violation was client-side: output routed to "inline system message in chat". The fix is a display mode, plus a taxonomy refinement:

```cpp
enum class CommandDisplay { Status, View, Silent };
struct CommandResult {
    // kCancelled: the user declined or interrupted it and nothing happened --
    // neither kOk (a prompt shorthand's kOk MEANS a turn was submitted) nor a
    // failure; the TUI shows it as a temporary line, headless exits non-zero.
    enum class Status { kOk, kError, kCancelled } status = Status::kOk;
    std::string message;
    CommandDisplay display = CommandDisplay::Status;  // Status: the notice line. An error
                                                      //   stays (closable [x]) until the
                                                      //   user closes it; anything else is
                                                      //   temporary. Never persisted.
                                                      // View: open/refresh the view named by
                                                      //   view_hint. Silent: status bar only.
    std::string view_hint;  // a client view id; a pair plugin registers both sides
};
```

Taxonomy:

```
Command (the abstract -- already named Command; no rename)
├── HarnessCommand      -- never touches the conversation path; never enters the chat.
│                         Outcome: a view, a config change (status line), or an error
│                         (transient, never a chat row).
│                         The Harness/LLM boundary is the CONVERSATION PATH -- the turn
│                         queue and chat-completions requests -- not "network vs. no
│                         network": /model-info is a beside-turn HarnessCommand that does
│                         provider-adjacent HTTP and renders a view, safely beside a
│                         live turn.
└── LLMCommand          -- may issue provider requests or submit turns
    ├── direct          -- its own provider request (/compact); displays like a HarnessCommand
    └── PromptShorthand -- submits an interpolated prompt as a user turn (review, roast).
                          The ONLY command kind whose content reaches the model, and it
                          reaches it as the turn itself -- entering the chat exactly as a
                          normal user turn would, never as a result message.
```

`PromptShorthand` is its own subcategory precisely so a prompt macro is an honest thing to register, not a `HarnessCommand` that smuggles a turn. Finer inheritance under `Command` stays open.

**Invariants (each tested):**

- No command path ever appends a message to the store — except a prompt shorthand, which appends exactly the interpolated user turn.
- No `CommandResult` is ever rendered as a chat row or persisted to the session store.
- Subagent completion injections are **not** command results — they stay real messages, because the model must see them at the turn boundary.

`ListCommands` carries `kind`, `display`, and `runs_beside_turn`, so the prompt editor can annotate autocomplete — including flagging prompt shorthands, the one kind that will submit a prompt.

## 5. Hooks — config-mapped actions on named points

**Status: landed.** ARCHITECTURE.md § *Hooks* is the design source of truth; this section records the surface and the worked example.

**The shape.** Core owns the mechanism (`src/server/hooks/`): a `HookDispatcher` that is both the point registry (registration-time, sealed at `Configure`) and the dispatch surface. `RegisterPoint({name, veto_capable, filterable})` returns a `HookPoint` handle the emitter keeps; `Emit(payload, is_cancelled)` is synchronous and returns the first block reason (nullopt = passed), `EmitAsync` posts to one ordered thread modeled on `SessionObserverRegistry`. Config-declared actions (`hooks.json`) map `/bin/sh -c` commands onto points: JSON payload on stdin, exit 0 pass / 2 block / anything else **fails open, enforced by the dispatcher**. Plugins register ADDITIONAL points — they never see user hook config, and the shell executor never sees plugin code.

**The nine core points** (registered in the dispatcher constructor, reserved before plugin load). Points are named `<owner>.<point>`, the services' convention: core's are `core.*`, a plugin's carry its name (`tools-bash.before_command`), and hooks.json names them in full. `core.pre_tool_use` (veto, from `ToolExecutor::PrepareGuarded` after the `AlwaysDeny` short-circuit and before grants/Ask), `core.user_prompt_submit` (veto, from the **worker at turn-pop** — never `SubmitTurn`, the reader must not block — and from the steering flush; user prompts only, a person's text in a child session's tab included, never a seeded turn; the payload's `launched_by_session_id` and `depth` name a child's launcher and its depth -- `core.session_created`/`core.session_ended` carry both too; they replace `parent_session_id`, store v17), `core.post_tool_use` and `core.stop` (via a core bridge over `SessionObserver`), `core.session_created`/`core.session_ended` (same bridge), `core.pre_compact`/`core.post_compact` (both the auto trigger and `/compact`, with a filterable `trigger` field), and `core.permission_prompted` (fired the moment an Ask reaches the checker — the desktop-notification feed).

**Plugin points.** The `subagents` plugin's observe-only `subagents.started` / `subagents.completed` (the latter from the child's every-exit-path completion, filterable on `stop_reason`) were core's `subagent_started` / `subagent_completed` until spawning became a plugin; `--migrate-config` renames them in hooks.json. `started` carries `continued` for a `session_id` continue.

**The worked example: `tools-bash.before_command`.** Veto-capable, filterable on `program` — the disclosure-time RESOLVED program path (session `PATH` included), which is a finer grain than `core.pre_tool_use`'s tool name. The loader calls `register_hook_points` **before** `register_tools` precisely so the plugin can mint its handle and capture it into the tool at construction; what a Block MEANS is declared by the plugin (bash refuses the invocation) — core owns dispatch and fail-open, the plugin owns its events and their consequences.

**What the surface guarantees (each tested):**

1. Hooks only narrow: `AllowOnly` short-circuits before the hook seam; no hook can raise what the substrate denied.
2. Fail-open on every action failure mode; the permission substrate is untouched and remains the boundary.
3. Filters are exact equality on declared string fields; model-controlled input is never filterable; a pinning test freezes each point's field list. The ENVELOPE fields every payload carries (`hook_point`, `timestamp_unix_ms`) are deliberately **not** filterable: the `on:` key already selects the point, and time is not a behavioral selector — filtering on either produces the "will never match" warning.
4. Duplicate point names are fatal via the hook-point namespace — the attribution feed is `ResolveRegistrationNames`'s `hook_points` parameter.
5. A disabled plugin's points degrade to startup warnings on their actions; core points are unaffected.

**Deliberately deferred:** `core.pre_compact` veto (bricks the session as occupancy climbs), pre/post LLM-call points (payload = the whole request, prompt-cache-hostile), prompt rewriting and stdout-context injection, per-preset hook scoping.

## 6. Sequencing

| Item | Depends on | Status |
|---|---|---|
| 2.1 Tool history access | nothing | **done**; the tool-facing type is `session::HistoryWindow` |
| 2.2 Cross-plugin services | nothing | **done**; first consumer: `/restart-shell` |
| 2.3 Per-plugin config | nothing | **done** |
| 2.4 MCP lifecycle | the MCP client | **resolved**: MCP is a bundled plugin pair (`mcp` + `mcp-view`); lifecycle reactions are plugin-internal |
| 2.5 Plugin UI surface | client view layer + 2.2 | **done**; `PluginCall` dispatches to a `PluginEndpoint` (`<name>.endpoint`) or a `PluginRpcHandler` (`<name>.rpc`), `PluginSubscribe` to the `.endpoint` push half; the client half is the `ClientApi` in the registration context |
| 2.6 Model auto-discovery | nothing | **done**; lazy discovery via `ModelCatalogRegistry`, persisted listings (`model-discovery.json`), a background refresh at an interactive client's start (`server.discovery_warmup`, a pending task), refresh via the `/model` picker's ctrl+r (originally `/providers refresh`, since removed), network-free sanity checks |
| 3 Permission advisor | nothing | **done** |
| 5 Hooks | nothing | **done**; core mechanism + 9 core points (the two subagent points moved to the `subagents` plugin) + `tools-bash.before_command` worked example |
| 4.2 TUI slots | the client frame first | **done**; the full §4.2 slot table ships — the additive slots, the required ones (chat surface, prompt editor, widget kit, the consent prompt kinds) and the optional exclusive ones (markdown engine, tab bar, notice line), host `src/client/plugins/`, fixtures proving the loader through a real dlopen |
| 4.3 `ListCommands` | nothing (server half trivial) | **done (track E5a)**; unary, pulled per tab scope (`CommandCatalogCache`), feeds `/`-autocomplete |
| 4.4 Command display modes | nothing | **done (track E5a/E5b)**; `CommandDisplay` on the wire, dispatcher downgrades errors to Status, results never enter the chat (`CommandNotice` is type-disjoint from `ChatRow`) |

Track order: **J → K → L → M → N**. K preceded L so the new `register_services` ABI symbol shipped with `PluginRegistrationContext` and never needed a second signature sweep; M and N are independent of everything and each other. 2.1–2.3 were independent of everything and small; 2.5's server half and 2.2 are the same mechanism — the registry was built once by L, and `PluginCall` wires to it when E lands the client half. N added the eleventh `extern "C"` symbol (`minimal_plugin_register_model_catalogs`); discovery reaches the config layer as an injected hook precisely so the config layer never links plugins. O (§5) added the twelfth (`minimal_plugin_register_hook_points`), additive with no signature sweep, and its `hooks.json` reaches the dispatcher the same way `permissions.json` reaches the permission model: config loads before plugins, the dispatcher is core, and the sanity check validates the file against the points both have registered. The mention-resolver registration (`E3`) completed the twelve optional hooks of that time; §1 lists today's.

## 7. Deferred ideas (recorded, not scheduled)

Ideas recorded along the way; none is scheduled. Permission glob-pattern rules and per-turn model/agent overrides have since **landed** (the `allow`/`ask`/`deny` keys of a plugin's permission slice, CONFIGURATION.md "Permissions"; command frontmatter `agent:`/`model:`), as has session forking (`ForkSession`).

| Item | Note |
|---|---|
| File-edit snapshots / undo (`/undo` reverting tool effects) | conversation rewind/redo exists; a snapshot journal is the missing half |
| Share | export landed (the `session-export` client plugin: `/export` and `minimal plugin call session-export export`, markdown or text); HTML export and a share server are the open part, the latter a bigger decision |
| LSP + formatters | natural fit: a server plugin + a `core.post_tool_use` hook |
| `@`-mention subagent invocation | prompt-editor autocomplete listing agent presets → `spawn_subagent` shorthand (the `subagents` plugin's tool) |
| `.rpc`-addressable computed templates | md placeholders calling any plugin's `.rpc` op (`{{checklist list}}`) — makes `.rpc` payloads a de-facto cross-plugin API; needs a stability note first |
| Typed `TemplateDataSource` registry | new ABI symbol + a name-resolution namespace; only if computed templates become an ecosystem pattern |
| Provider breadth & OAuth | beyond the two bundled chat providers; named secrets (`secrets.json`) cover static keys only |
| ACP/IDE/SDK surfaces | an editor-protocol endpoint over the same gRPC core; not planned |
