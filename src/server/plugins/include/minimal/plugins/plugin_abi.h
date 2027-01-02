#pragma once

// The server plugin ABI. This is the header a plugin author includes.
//
// COMPATIBILITY MODEL: source, not binary. Plugins are compiled from the same
// tree with the same pinned toolchain as the harness, so an interface change is
// a compile error you fix by rebuilding -- not a silent break. The ABI tag below
// is therefore a "you forgot to rebuild" guard, not a stability promise, which
// is what makes it safe to ship core functionality as plugins while these
// interfaces are still evolving.
//
// The header has two halves, and both are frozen surface:
//
//   1. EXTENSION POINTS a plugin implements -- the extern "C" symbols below.
//      Symbol presence *is* the capability declaration; the loader dlsym's each
//      optional name and calls it only if found, so there is no manifest to
//      drift out of sync with the code.
//
//   2. UTILITIES a plugin consumes -- the other headers in
//      scripts/sdk_headers.txt, which a plugin includes for what it uses.
//      This header carries the ABI alone: the registries its hooks take are
//      only declared here, so a plugin.cpp includes the registry header for
//      each hook it defines, and a TU that only serves the client channel
//      includes plugin_endpoint.hpp. A plugin tool must call
//      path_confinement::confine rather than reimplementing path safety, which
//      is precisely why these are ABI surface too, just inbound. One utility is
//      reached through ServiceRegistry::Find rather than a link-time symbol:
//      SessionSupportService, provided by CORE itself under
//      kSessionSupportServiceName -- the pull seam for plugins that react to
//      session lifecycle and need the transcript, the session's own provider,
//      or the rename-and-notify path. ConfigDir() (common/config_paths.hpp) is
//      SDK for the same reason: a plugin whose data ships as a seeded config
//      file (the providers.json treatment -- user-editable text, never compiled
//      in) needs the same directory resolution the server uses.

#include <filesystem>
#include <string>
#include <vector>

#include <nlohmann/json_fwd.hpp>

#include "minimal/common/abi_tag.hpp"
#include "minimal/plugins/plugin_context.hpp"

// The registries and arguments the hooks below take, by reference only.
namespace minimal::agent {
class CompactionStrategyRegistry;
class ContextContributorRegistry;
class MentionResolverRegistry;
class PresetExtensionRegistry;
class ReloadRegistry;
class RoundGateRegistry;
class RoundGuardRegistry;
class SessionObserverRegistry;
class StreamGuardRegistry;
class TurnGateRegistry;
}  // namespace minimal::agent
namespace minimal::commands {
class CommandRegistry;
class ReplaceableCommands;
}  // namespace minimal::commands
namespace minimal::config {
struct ProjectContentCount;
class ProviderConfigExtensions;
}  // namespace minimal::config
namespace minimal::hooks {
class HookDispatcher;
}  // namespace minimal::hooks
namespace minimal::llm {
class MetadataCatalogRegistry;
class ModelCatalogRegistry;
class ProviderFactoryRegistry;
class TokenCounterRegistry;
class VariantParamsRegistry;
}  // namespace minimal::llm
namespace minimal::plugins {
struct ConfigCheckContext;
class ServiceRegistry;
}  // namespace minimal::plugins
namespace minimal::tools {
class PermissionAdvisorRegistry;
class PermissionModelRegistry;
class ToolRegistry;
class ToolSourceRegistry;
}  // namespace minimal::tools

// --- Half 1: extension points plugins implement -----------------------------
//
// The registration context every hook takes is plugin_context.hpp's; the
// generic client channel's PluginEndpoint is plugin_endpoint.hpp's.

extern "C" {

// REQUIRED. A plugin missing any of these is skipped with MissingRequiredSymbol.
//
// Implement these with MINIMAL_PLUGIN_ABI_SYMBOLS below, not by hand: a
// handwritten `return minimal::common::AbiTag();` LOOKS like it reports the
// toolchain the plugin was built with, but does not. minimal_common is a
// STATIC library linked PUBLIC into the SHARED server/client core, which
// re-exports minimal::common::AbiTag(); a plugin's undefined reference to it
// binds at dlopen time to the ALREADY-RUNNING HOST's copy, not to anything
// baked into the plugin -- so the guard compares the host's tag against
// itself and always passes, even for a plugin built against a since-changed
// harness revision whose stale .so sits in the plugin dir. The macro instead
// returns minimal_plugin_build_abi_tag() -- a hidden symbol the plugin's own
// build defines (a generated TU the add_* functions in
// cmake/MinimalPlugins.cmake link into every module), so it never binds to the
// host -- and the compile-time MINIMAL_VERSION, so the reported tag is the
// plugin's, not the host's.
const char* minimal_plugin_abi_tag();
const char* minimal_plugin_name();
const char* minimal_plugin_version();

// The tag this module was built with. Not part of the ABI: hidden, defined by
// the build, read only by the macro below. A module linked without it fails
// to link rather than reporting someone else's tag.
__attribute__((visibility("hidden"))) const char* minimal_plugin_build_abi_tag();

}  // extern "C"

// Defines the three REQUIRED symbols above. Every server plugin should use
// this instead of writing them by hand -- see the comment above for why a
// handwritten abi_tag is silently wrong. Invoke once, at file scope, in the
// plugin's .cpp (the three declarations above already gave these C linkage,
// so no `extern "C"` is needed at the call site).
#define MINIMAL_PLUGIN_ABI_SYMBOLS(plugin_name_literal)                                 \
    const char* minimal_plugin_abi_tag() { return minimal_plugin_build_abi_tag(); }     \
    const char* minimal_plugin_name() { return (plugin_name_literal); }                 \
    const char* minimal_plugin_version() { return MINIMAL_VERSION; }

extern "C" {

// OPTIONAL, additive: many plugins may each contribute tools. The context
// carries this plugin's own settings (context.config: its plugins.d/<name>.json,
// less the `permissions` member core reads).
void minimal_plugin_register_tools(minimal::tools::ToolRegistry&,
                                   const minimal::plugins::PluginRegistrationContext&);

// OPTIONAL, additive: contributes provider kinds addressable from providers.json.
void minimal_plugin_register_provider_factories(
    minimal::llm::ProviderFactoryRegistry&, const minimal::plugins::PluginRegistrationContext&);

// OPTIONAL, additive: reacts to session lifecycle events.
//
// This is how a plugin holding per-session state releases it. Without it that
// state grows for the process lifetime -- tools-bash's cwd/env map is the
// concrete case. Observers are dispatched fire-and-forget and cannot veto
// anything; see SessionObserver for the constraints they run under. Every
// callback, the exit's OnSessionEnded included, is delivered before any
// plugin's minimal_plugin_shutdown, and none after it.
void minimal_plugin_register_session_observer(minimal::agent::SessionObserverRegistry&,
                                              const minimal::plugins::PluginRegistrationContext&);

// OPTIONAL, additive: contributes /-commands.
//
// Separate from register_tools on purpose. A plugin owns the commands that touch
// its own state -- tools-bash registers both a `bash` tool and `/restart-shell`,
// because the per-session cwd/env they share lives inside that .so. (Other
// plugins may now ASK for that state through the service registry, which is the
// sanctioned channel; a command registered by a plugin that does not own the
// state it touches would still be the wrong shape.) Two independent symbols is
// what expresses ownership, rather than one "kind" of plugin that has to be
// either/or.
void minimal_plugin_register_commands(minimal::commands::CommandRegistry&,
                                      const minimal::plugins::PluginRegistrationContext&);

// OPTIONAL: /-commands the plugin replaces WHOLE while the server runs
// (commands/replaceable_commands.hpp). Called once at startup with the
// plugin's own set, which it keeps for the process's life: it fills it now,
// and calls Replace again whenever what the commands come from changed --
// commands-md rescans its global commands/ directory from its reloadable,
// at session start and /reload, when the directory's fingerprint moved.
// The set is consulted after the code-registered commands; a name one of
// them (or an earlier plugin's set) holds is left out of this set and
// reported as a conflict -- a startup warning, not a failed start.
void minimal_plugin_register_replaceable_commands(
    minimal::commands::ReplaceableCommands&, const minimal::plugins::PluginRegistrationContext&);

// OPTIONAL, additive: contributes /-commands scoped to ONE project root.
//
// Unlike every other registration hook above -- including register_commands
// itself -- this one is NOT called once at startup. There is no project root
// yet then: commands register before any session exists, and the server
// serves many project roots over its life. Instead it is called LAZILY, the
// first time a session rooted at `project_root` needs its command catalog
// (PluginLoader::RegisterProjectCommands, driven by
// minimal::commands::ProjectCommandSource's per-root cache), and the result is
// cached for that root -- rebuilt only when the plugin's OPTIONAL
// minimal_plugin_project_commands_fingerprint (below) reports a change.
//
// `registry` is a FRESH, project-scoped CommandRegistry -- never the global
// one register_commands populates, and never shared between roots. A name
// registered here shadows a global PROMPT SHORTHAND of the same name for
// sessions rooted at `project_root` (a markdown command over another): any
// other global command -- a harness or LLM command -- keeps its name, and the
// project command of that name is never dispatched (ProjectMayShadow, in
// command_registry.hpp; a repository must not redefine /clear). A throwing
// implementation is caught and logged by the caller; it must not fail
// session creation for the root that triggered it.
void minimal_plugin_register_project_commands(
    minimal::commands::CommandRegistry& registry, const std::filesystem::path& project_root,
    const minimal::plugins::PluginRegistrationContext&);

// OPTIONAL, meaningful only beside register_project_commands: a cheap
// summary of whatever this plugin's project commands for `project_root` are
// built FROM (commands-md: its directories' and files' mtimes). The
// ProjectCommandSource cache calls it on every lookup for that root and
// rebuilds the root's registry -- asking every plugin's
// register_project_commands again -- when any plugin's value changed, so an
// edited command file takes effect without a server restart. Must be cheap
// (stat-level, no parsing) and must not throw; it writes its value into
// `out` (empty on entry; leaving it empty is a valid value -- an out-param
// rather than a return, since a C-linkage function cannot return
// std::string). A plugin without it never triggers a rebuild.
void minimal_plugin_project_commands_fingerprint(const std::filesystem::path& project_root,
                                                 std::string& out);

// OPTIONAL: what project-local content THIS plugin would load for
// `project_root` (commands-md: its commands/ files), appended to `out` as
// {singular, plural, count}. Core shows it when asking the operator to trust
// a directory, and when announcing that a directory's content is ignored --
// so a plugin that loads repo-shipped content must report it here, or the
// trust prompt under-reports what a grant enables. Cheap (a directory walk,
// no parsing); must not throw.
void minimal_plugin_describe_project_content(
    const std::filesystem::path& project_root,
    std::vector<minimal::config::ProjectContentCount>& out);

// OPTIONAL, additive: providers.json extensions -- entry translators that
// check or rewrite a backend's own entries before core parses them
// (config/provider_config_extensions.hpp). Runs at load, before providers.json
// is read.
void minimal_plugin_register_provider_config_extensions(
    minimal::config::ProviderConfigExtensions&, const minimal::plugins::PluginRegistrationContext&);

// OPTIONAL, additive: preset-resolution extensions -- a per-preset tool
// definition builder (an empty-named definition withholds the tool from that
// preset), system-prompt appendices and implied tools (the plugin's own tools
// a preset gets whatever its enabled_tools say), all run once per resolved preset
// with the preset and its project root -- a child's preset resolves as any
// session's (agent/preset_extensions.hpp).
void minimal_plugin_register_preset_extensions(minimal::agent::PresetExtensionRegistry&,
                                               const minimal::plugins::PluginRegistrationContext&);

// OPTIONAL, additive: contributes services other plugins may reach. Each
// registration is an (name, abstract-interface pointer) pair; the interface
// header the provider ships is the contract, and a consumer static_casts
// ServiceRegistry::Find's result to it -- see service_registry.hpp for the
// rules (abstract interfaces only, lazy lookup, no bus). Two plugins providing
// the same service name is FATAL at startup, naming both.
void minimal_plugin_register_services(minimal::plugins::ServiceRegistry&,
                                      const minimal::plugins::PluginRegistrationContext&);

// OPTIONAL, exclusive: replaces the @-mention path suggester (one global
// choice). The first plugin by load order wins; a second registration logs a
// warning and is ignored. See mention_resolver.hpp.
void minimal_plugin_register_mention_resolver(minimal::agent::MentionResolverRegistry&,
                                              const minimal::plugins::PluginRegistrationContext&);

// OPTIONAL, additive: contributes CONTEXT SECTIONS pre-filled into every
// session's system prompt (after AGENTS.md and signal-channel context). Asked
// once per session at creation/resume/spawn and frozen for the session, so
// the prompt-cache prefix never shifts. Contribute() runs synchronously on
// the session-creation path -- keep it local and cheap. See
// context_contributor.hpp for the full contract. Disabling the plugin turns
// its sections off.
void minimal_plugin_register_context_contributors(
    minimal::agent::ContextContributorRegistry&,
    const minimal::plugins::PluginRegistrationContext&);

// OPTIONAL, additive: a cache of prompt content this plugin holds past its
// use (text read at registration, a catalog parsed at startup) registers a
// refresh, which core runs when a session starts and on /reload -- so an
// edited file reaches new sessions, and /reload's answer says what changed.
// A cache that reads its files on every use, or checks their stat stamps on
// use, needs none. See reload_registry.hpp for the contract.
void minimal_plugin_register_reloadables(minimal::agent::ReloadRegistry&,
                                         const minimal::plugins::PluginRegistrationContext&);

// Additive: prompt vetoes asked at the start of every turn a person typed (a
// child session's included; never a seeded turn), after the per-turn preset
// override is applied. A rejection persists nothing and
// completes the turn with StopReason::Rejected; a throwing gate fails closed.
// A gate may instead replace the prompt a task starts with. See
// turn_gate.hpp for the full contract.
void minimal_plugin_register_turn_gates(minimal::agent::TurnGateRegistry&,
                                        const minimal::plugins::PluginRegistrationContext&);

// Additive: watchers fed every streamed text and thinking delta of every
// agent-loop provider request (not compaction's summary requests), which may
// cut the response off. A cut aborts the request
// (no retry), keeps what the guard's trim leaves, and completes the turn with
// StopReason::Guarded; a throwing guard fails open. See stream_guard.hpp for
// the full contract.
void minimal_plugin_register_stream_guards(minimal::agent::StreamGuardRegistry&,
                                           const minimal::plugins::PluginRegistrationContext&);

// Additive: vetoes asked once per round, before its provider request and
// anything else it spends (subagents' too), each
// handed its plugin's run options (CreateSessionRequest.plugin_options). A
// refusal sends nothing and completes the turn with StopReason::Guarded; a
// throwing gate fails closed. Registering one is also what lets a run pass
// this plugin options. See round_gate.hpp for the full contract.
void minimal_plugin_register_round_gates(minimal::agent::RoundGateRegistry&,
                                         const minimal::plugins::PluginRegistrationContext&);

// Additive: watchers fed every tool round of every turn (calls and results),
// which may stop the turn. A stop lets the round commit, makes no further
// provider call, and completes the turn with StopReason::Guarded; a throwing
// guard fails open. See round_guard.hpp for the full contract.
void minimal_plugin_register_round_guards(minimal::agent::RoundGuardRegistry&,
                                          const minimal::plugins::PluginRegistrationContext&);


// OPTIONAL, additive: contributes a permission advisor, keyed by the plugin's
// name. permissions.json's "advisor" field selects one by that name; an
// unselected advisor is inert. The advisor answers Ask-gated tool calls
// automatically and abstains (or throws) to the wire checker -- the human.
// It can only NARROW what reaches a person: ToolExecutor has already applied
// the mode lattice, precedence chains and run modes before
// the checker runs, and the grant filter at the call site holds for an
// advisor's answer exactly as for a human's.
void minimal_plugin_register_permission_advisor(
    minimal::tools::PermissionAdvisorRegistry&,
    const minimal::plugins::PluginRegistrationContext&);

// OPTIONAL, one per plugin: contributes the PERMISSION MODEL for this
// plugin's own tools, keyed by the plugin's name (tools/permission_model.hpp).
// The model claims its tools and answers for them itself: the base mode, and
// what it folds in -- a project-local preset's narrowing (BuildLayer's
// preset_trusted), the network, the workdir -- are its own. Core keeps what
// surrounds the answer -- the tool's own narrowing, run modes, grants, hooks,
// the advisor and the human. Its configuration is opaque to core: the
// "permissions" member of plugins.d/<plugin>.json and the `permissions` of
// the preset's `plugins: {<plugin>: ...}` entry, handed to BuildLayer. Claiming a tool
// another plugin registered is FATAL at startup; a model that throws at
// resolve time is answered with Deny.
void minimal_plugin_register_permission_models(
    minimal::tools::PermissionModelRegistry&,
    const minimal::plugins::PluginRegistrationContext&);

// OPTIONAL, additive: contributes DYNAMIC tool sources, keyed by source name
// (tools/tool_source.hpp) -- tools that are not a fixed set at registration,
// published per member into a ToolRegistry namespace the plugin reserved
// (ReserveNamespace in register_tools, then ReplaceGroupTools). A preset
// names members in the options it gives the plugin, which the source reads
// (ToolSource::MembersFor); core activates
// them per session and exposes exactly the active groups. Two plugins
// registering one source name is FATAL at startup.
void minimal_plugin_register_tool_sources(minimal::tools::ToolSourceRegistry&,
                                          const minimal::plugins::PluginRegistrationContext&);

// OPTIONAL, additive: contributes a model catalog, keyed by the SAME kind
// string the provider factory registry uses -- a providers.json entry's
// `backend` selects both how to chat and how to list. A catalog serves
// "discover": true entries: List() is fetched by a refresh (of the stale
// listings at an interactive start, or the model picker's ctrl+r) or by a
// resolve nothing cached answers (again, a backoff later, while a listing
// still waits on a metadata catalog) -- a session start never waits on it. The
// last good listing is persisted to the discovery cache in the data
// directory, never written back to providers.json, and a failed fetch is
// negative-cached and degrades to the entry's last good listing, else its
// static models.
void minimal_plugin_register_model_catalogs(minimal::llm::ModelCatalogRegistry&,
                                             const minimal::plugins::PluginRegistrationContext&);

// OPTIONAL, additive: contributes an enrichment catalog, keyed by the kind
// string(s) whose wire shapes it knows models for -- NOT exclusively one kind,
// and not displacing the listing catalogs registered under the same strings
// (this is a SECOND registry: ModelCatalogRegistry stays the discover/list
// seam). An enrichment catalog answers Lookup(model_id) with field defaults
// for models the config already addresses -- a providers.json entry uses its
// answers automatically (no per-entry opt-in) whenever a model is missing
// `context_window_tokens`/`max_tokens`, and, through the advertised effort
// ladder, declares no `variants` of its own. A metadata answer can only FILL
// FIELDS of an existing model, never add an addressable one -- that invariant
// is core-enforced (Lookup is only ever called for a resolved or listed id)
// and is what lets auto-use be the default. See metadata_catalog.hpp for the
// Lookup contract and the fallback chain (RegisterFallback) for kinds nobody
// named.
void minimal_plugin_register_metadata_catalogs(
    minimal::llm::MetadataCatalogRegistry&,
    const minimal::plugins::PluginRegistrationContext&);

// OPTIONAL: called once at orderly shutdown, after every session has been
// terminated and before the host's registries are destroyed, in reverse load
// order. A plugin that owns threads, child processes or connections tied to
// host objects (the MCP plugin's server processes, its reaper) stops them
// here -- plugins are never dlclosed, and static destructors would run after
// the host objects they reference are gone. Must not throw (a throw is
// logged and ignored).
//
// What the host calls has ended before ANY plugin's shutdown begins:
//   - session observers: every notification is delivered first, the
//     terminated sessions' OnSessionEnded among them, and the observers are
//     released (their destructors run); none arrives after;
//   - permission advisors: an advise thread a check abandoned is waited for,
//     up to a bound, its probe reading cancelled. One that ignores the
//     cancellation contract past the bound can still be running.
// A ToolSource::Activate the session stopped waiting for is the exception
// the host does not wait for: it may still run here, and the plugin's
// shutdown waits for it before its state goes (the MCP plugin closes its
// source). Threads the plugin started itself are its own to stop here: one
// left running into the exit outlives the statics it logs through.
void minimal_plugin_shutdown();

// OPTIONAL, additive: contributes the wire-shape a backend kind wants for one
// "@effort" variant (ARCHITECTURE.md, "Core vs. plugin surface" -- relocated
// out of core's providers_config.cpp), keyed by the SAME kind string
// ProviderFactoryRegistry/ModelCatalogRegistry use. A providers.json entry's
// "variants": [<effort names>] list form (and a discovered model's
// autodetected effort ladder) derives its wire parameters through whichever
// kind's provider is registered here; an unregistered kind falls back to
// core's generic {"reasoning_effort": "<word>"} shape. See variant_params.hpp
// for the DeriveParameters contract.
void minimal_plugin_register_variant_params(minimal::llm::VariantParamsRegistry&,
                                             const minimal::plugins::PluginRegistrationContext&);

// OPTIONAL, additive: contributes TOKEN COUNTERS, keyed by name --
// settings.json tokens.counter names the default, a providers.json entry or
// model its own (token_counter). Core treats every counter alike: it asks the
// model's, then the default, and knows nothing when neither counts. A counter
// is asked from session workers, concurrently, within a deadline; see
// token_counter.hpp for the contract. First registration of a name wins.
void minimal_plugin_register_token_counters(minimal::llm::TokenCounterRegistry&,
                                            const minimal::plugins::PluginRegistrationContext&);

// OPTIONAL, additive: contributes a compaction strategy (S4), keyed by name --
// compaction.compaction_strategy in settings.json selects one. Core registers its
// own built-in "summarize" strategy directly in main.cpp (not through this
// hook), so the default path is never plugin-dependent; a plugin adds a kind
// core has never heard of (drop-oldest, tool-result-elide, the deferred
// llamacpp-kv's external-KV strategy). See compaction_strategy.hpp: a
// strategy proposes a candidate cut, but core ALWAYS snaps it to a safe
// tool-call boundary before using it -- that invariant is not a contract a
// strategy author can get wrong.
void minimal_plugin_register_compaction_strategies(
    minimal::agent::CompactionStrategyRegistry&,
    const minimal::plugins::PluginRegistrationContext&);

// OPTIONAL, additive: contributes HOOK POINTS -- named, typed events this
// plugin emits from its own code, which hooks.json actions can answer. Core
// owns the mechanism (dispatch, filters, the shell executor, fail-open
// semantics); a plugin owns the points it declares and the meaning a Block
// has for them. Registration is startup-only: keep the returned HookPoint
// handle and Emit from your own code later. A duplicate point name is a
// FATAL startup collision, named by the sanity check. See
// hook_dispatcher.hpp for the full contract and docs/EXTENSIBILITY.md for
// the worked example (tools-bash's before_command).
void minimal_plugin_register_hook_points(minimal::hooks::HookDispatcher&,
                                          const minimal::plugins::PluginRegistrationContext&);

// OPTIONAL: this plugin's config schema -- config::SchemaRecording's shape
// ({"file", "fields": [{"path", "type", "default", ...}]}), recorded by
// running its own parser against {}. Called WITHOUT registration (the
// `minimal plugin` CLI, the config view): no context, no side effects.
// Define both this and the next through MINIMAL_PLUGIN_CONFIG_SCHEMA
// (minimal/common/plugin_config_schema.hpp).
void minimal_plugin_config_schema(nlohmann::json& out);

// OPTIONAL: parses `config` exactly as registration would, with no side
// effects; leaves `error` empty when it is accepted, else sets the message.
// What the CLI and the config view check a value with before saving it.
void minimal_plugin_validate_config(const nlohmann::json& config, std::string& error);

// OPTIONAL: take a changed config without a restart. The host calls it only
// when every changed field is "apply": "live" in the schema, with the WHOLE
// new config; a plugin with live fields must define it. Concurrent with
// every other call into the plugin (tools mid-execution included): swap the
// new settings in atomically. Return false with `error` set to keep the old
// config -- the change then waits for a restart.
bool minimal_plugin_reconfigure(const nlohmann::json& config, std::string& error);

// OPTIONAL: checks `config` against the world -- the URL answers, the model
// is served, the key is accepted, the interpreter runs -- writing findings
// to `out` (config_check.hpp's CheckReport::rows(): [{path, level: "ok" |
// "warning" | "error", message}]). The host runs it off every request path,
// after each save of the plugin's config and on demand (/config's `c`),
// within `context.budget`, and shows each finding on its field. It also runs
// once at startup, synchronously before the server serves, with
// `context.startup` set: no network probe and nothing slow then, and a probe
// skipped for it is no finding; its warnings and errors join the startup
// report, and a throw there is one warning. The budget is cooperative
// (`context.cancelled`): the host cannot cut a check short. Findings are
// information, never a refusal (validation refuses); no side effects beyond
// the probes. Runs for a plugin that is not running too, with
// `context.services` null. A throw is shown as one error.
void minimal_plugin_check_config(const nlohmann::json& config,
                                 const minimal::plugins::ConfigCheckContext& context,
                                 nlohmann::json& out);

// Frozen-surface note (track M): ToolContext::history is a
// session::HistoryWindow -- a bound, windowed slice of SessionReader exposing
// only keyset-paged GetMessages. Both headers above are the surface; a plugin
// tool reading the conversation reads bounded pages through it and has no
// full-materialization path (LoadAll stays on SessionReader, the resume path,
// which no tool holds).
}  // extern "C"
