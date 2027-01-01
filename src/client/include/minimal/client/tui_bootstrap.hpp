#pragma once

// The TUI's startup sequence, factored out of RunTui (app.cpp), in
// tui_bootstrap.cpp's order: ui.json load -> client plugin discovery/load/
// name resolution -> status bar composition -> theme load -> keybindings
// load/keymap parse -> syntax grammar registration -> syntax highlighter ->
// markdown engine and chat surface wiring -> the views' theme push. ARCHITECTURE.md's "config + client plugins" ORDER MATTERS
// comment (tui_app.cpp) states the exact dependency chain; this file
// performs it, outside RunTui.
//
// *** ADDRESS-STABILITY CONTRACT -- READ BEFORE TOUCHING THIS FILE ***
// Several fields below hold a pointer or reference into ANOTHER field of the
// SAME TuiEnvironment: `attention_sink` captures `&attention_state`,
// `highlighter` captures `theme` by reference AND captures `&languages`
// (SyntaxHighlighter stores `const Theme&` and, in the grammar-table
// constructor, a `const std::vector<LanguageDefinition>*`), and `engine`
// points into `registries.markdown_engine`'s own heap-owned MarkdownEngine. None of this is safe under a MOVE: if the whole
// struct were ever returned by value or otherwise relocated, every one of
// those captured addresses would go stale -- the exact "closures/pointers
// outlive the object they point into" bug class documented throughout
// app.cpp (see e.g. MarkdownRenderer's own construction comment).
// `languages` in particular MUST live here, not as a local in
// BuildTuiEnvironment: a local's storage ends when the function returns,
// which is exactly what `highlighter` is still pointing at afterwards --
// this was a real bug (a dangling `languages_` deref, SIGSEGV on the first
// rendered fenced code block, in every session thereafter since the
// transcript persists the block and resuming re-renders it).
// BuildTuiEnvironment therefore takes `out` BY REFERENCE and fills it IN
// PLACE rather than returning a TuiEnvironment by value: the caller must
// declare `TuiEnvironment env;` as a plain local and never move, copy, or
// return it. `theme`/`highlighter` are std::optional specifically
// because they are built late and SyntaxHighlighter is not
// default-constructible (a reference member) -- emplace() constructs them IN the optional's
// own inline storage, which lives at a fixed offset within `out` for as long
// as `out` itself is never relocated.

#include <set>
#include <cstdint>
#include <filesystem>
#include <map>
#include <memory>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

#include <ftxui/component/component.hpp>

#include "minimal/client/keybinding_dispatch.hpp"
#include "minimal/client/keybindings.hpp"
#include "minimal/client/plugins/host_seams.hpp"
#include "minimal/client/plugins/attention_state.hpp"
#include "minimal/client/plugins/plugin_discovery.hpp"
#include "minimal/client/plugins/plugin_view_entry.hpp"
#include "minimal/client/sdk/client_registries.hpp"
#include "minimal/client/render/syntax_highlighter.hpp"
#include "minimal/client/sdk/theme.hpp"
#include "minimal/client/session_client.hpp"
#include "minimal/client/status_layout.hpp"
#include "minimal/common/plugin_config.hpp"
#include "minimal/client/ui_config.hpp"
#include "minimal/plugins/name_table.hpp"

namespace minimal::client {

// plugins::PluginViewEntry (registries.hpp) is the runtime dispatch entry
// type; it lives there rather than here so keybinding_dispatch.hpp -- which
// dispatches global keys to visible plugin views -- can share it without
// including this header (which itself includes keybinding_dispatch.hpp for
// ResolvedKeymap; a cycle either way round).
using plugins::PluginViewEntry;

struct TuiEnvironment {
    // Fields hold pointers into this object's own other fields (the
    // address-stability contract above), so the type itself refuses to move.
    TuiEnvironment() = default;
    TuiEnvironment(const TuiEnvironment&) = delete;
    TuiEnvironment& operator=(const TuiEnvironment&) = delete;
    TuiEnvironment(TuiEnvironment&&) = delete;
    TuiEnvironment& operator=(TuiEnvironment&&) = delete;
    // Detaches the highlighter, markdown and action-keys seams before any
    // member goes: they forward into the highlighter, registries and keymap
    // declared after them, and every owner (the TUI, `minimal status-bar`, a
    // teardown that threw) unwinds through here. TuiApp::Shutdown detaches
    // them earlier too.
    ~TuiEnvironment() {
        if (host_highlighter) host_highlighter->Attach(nullptr);
        if (host_markdown) host_markdown->Detach();
        if (host_action_keys) host_action_keys->Attach({}, {});
    }

    std::filesystem::path config_dir;
    ColorDepth depth = ColorDepth::Truecolor;
    UiConfig ui;

    // Every client plugin that loaded, by name -- the theme's section check
    // input, at startup and on every /theme switch.
    std::vector<std::string> loaded_plugins;
    // Every client plugin found, loaded or not (HostUi::ClientPlugins), and
    // the client-plugins.json entry each id stands for: what a toggle writes.
    std::vector<plugins::ClientPluginInfo> client_plugins;
    struct ClientPluginEntry {
        std::string file;
        common::PluginProvenance provenance = common::PluginProvenance::User;
    };
    std::map<std::string, ClientPluginEntry> client_plugin_entries;
    plugins::AttentionState attention_state;
    // Concrete type: tui_app.cpp attaches the (later-constructed) AppState
    // after BuildTuiEnvironment returns -- see host_seams.hpp for why the
    // seam's target cannot be supplied at construction time. Declared before
    // attention_sink, which holds it as its HostUi: it must outlive the sink.
    std::unique_ptr<plugins::HostFocusProvider> host_focus_provider;
    std::unique_ptr<plugins::AttentionSink> attention_sink;
    std::unique_ptr<plugins::ClientApi> host_client_api;
    // Concrete type: the TUI drains it (Take) in its pump.
    std::unique_ptr<plugins::HostActionQueue> host_actions;
    // The CodeHighlighter plugins get; attached to `highlighter` once built.
    std::unique_ptr<plugins::HostCodeHighlighter> host_highlighter;
    // The MarkdownEngine plugins get (forwarding to registries.markdown_engine).
    // Declared before the registries, so every plugin object is gone before
    // it is -- but it forwards into them: detached first (the destructor).
    std::unique_ptr<plugins::HostMarkdownEngine> host_markdown;
    // The ActionKeys plugins get: attached to `keymap` once it is built. It
    // outlives `keymap` and `keybindings` the same way, and is detached the
    // same way.
    std::unique_ptr<plugins::HostActionKeys> host_action_keys;

    plugins::ClientRegistries registries;
    // The WidgetKit plugins get (forwarding to registries.widget_kit, which it
    // refers to: declared after it, so gone before the plugin objects are --
    // the one seam a plugin's destructor must not use, client_plugin_abi.h).
    std::unique_ptr<plugins::WidgetKit> host_widget_kit;

    // The raw action->key-STRING table (core defaults + the user's file +
    // every plugin view's EnsureDefault), kept alongside `keymap` below for
    // the keymap help overlay -- ResolvedKeymap only stores parsed Event
    // candidates, not the original spec strings, so it cannot answer "what
    // key is bound to this action" as human-readable text.
    Keybindings keybindings;
    ResolvedKeymap keymap;
    // The running views' declared action ids (ViewSpec::actions) and the
    // prompt renderers' (PromptRenderer::Actions) startup took: they act only
    // while their view or prompt has the keyboard.
    std::set<std::string> view_actions;
    // The prompt renderers' declared actions startup took, with their words
    // (PromptRenderer::Actions) -- in view_actions too: they dispatch alike.
    std::map<std::string, std::string> prompt_actions;
    // The status bar as composed (status_layout.hpp): where every registered
    // segment landed (its `format` the pieces the bar draws); status_segment_ids
    // the ids shown -- the only segments rendered.
    ComposedStatusBar status_bar;
    std::set<std::string> status_segment_ids;

    // The assembled grammar table (vendored defaults plus plugin additions):
    // `highlighter` below stores a POINTER into this vector, so it must live
    // here rather than as a BuildTuiEnvironment local -- see the
    // address-stability contract above. Declared before `highlighter` so
    // destruction runs in the safe order too.
    std::vector<LanguageDefinition> languages;

    // See the address-stability contract above: constructed via emplace(),
    // never reassigned wholesale.
    std::optional<Theme> theme;
    std::optional<SyntaxHighlighter> highlighter;

    // Non-owning: `engine` points at registries.markdown_engine's own heap-owned
    // default/plugin engine; `chat_surface` at registries.chat_surface's exclusive
    // surface (a required slot: set once the build succeeded).
    plugins::MarkdownEngine* engine = nullptr;
    plugins::ChatSurface* chat_surface = nullptr;

    std::vector<PluginViewEntry> plugin_views;
};

// Runs the whole startup sequence into `out`, which the caller must have
// declared as a plain local (see the address-stability contract above) --
// never a temporary, never later moved or returned by value. Diagnostics
// (plugin load warnings, unknown status_segments ids, unmapped keybindings, a
// malformed config file) print to stderr exactly as RunTui did inline.
// Returns false on a FATAL condition (a bundled plugin failed to load, or a
// name collision among client plugins) -- the caller's contract is to treat
// that as minimal's kUnavailable exit code, same as the inline code's
// `return kUnavailable` did at each of these points.
bool BuildTuiEnvironment(SessionClient& client, TuiEnvironment& out);

// Reads client-plugins.json under `config_dir` and discovers the client
// plugins against it (plugin_discovery.hpp), warning on stderr about a file
// that cannot be read or parsed and about entries dropped. `config` is
// updated in place and `contents` holds the bytes read, for a caller that
// writes the file back; one that only loads ignores both.
std::vector<plugins::PluginCandidate> DiscoverClientPluginCandidates(
    const std::filesystem::path& config_dir, plugins::ClientPluginConfig& config,
    std::string& contents);

// BuildTuiEnvironment's first half, on its own: ui.json, the plugin seams,
// discovery, load, name resolution and the required slots, then the status
// bar's composition -- everything up to the theme. `minimal status-bar` runs
// only this, with `client` null: every ClientApi call then answers nothing,
// and plugins still register what they would (cost-view's segments
// included). `announce_loads` false leaves out the per-plugin "loaded" lines
// (true logs them -- the log only, never the terminal); failures still print
// to stderr. `write_back` false leaves client-plugins.json
// (and the config dir) untouched -- a command that only prints must not
// rewrite the user's file. Same false-is-fatal contract.
bool LoadClientPluginEnvironment(SessionClient* client, TuiEnvironment& out,
                                 bool announce_loads, bool write_back = true);

// Re-delivers the current theme to the view plugins (View::OnTheme; the
// chat surface gets the theme with each pane it makes). Called once by
// BuildTuiEnvironment at startup, and again by RunTui's /theme swap AFTER
// `env.theme`'s contents have been replaced in place (the object keeps its
// address -- every reference holder sees the new colors -- but plugins that
// CACHED colors at OnTheme time need the push to re-read them). Same throw
// containment as every plugin call: a throw is logged and the plugin kept
// (with the theme it had). Returns those failures, ready to show: on /theme
// the caller says them in a notice (the log is file-only by then); at
// startup the startup hold puts the logged lines on the terminal, and the
// caller prints nothing more.
std::vector<std::string> PushThemeToPlugins(TuiEnvironment& out);

// One registry's claims, as fed to ResolveClientNames. `attributions` points
// into the registry's own storage (stable for BuildTuiEnvironment's whole
// call), never owned here.
struct NameFeed {
    std::string_view name_space;  // registries sharing one collide with each other
    minimal::plugins::NameTable::Policy policy;
    const std::vector<plugins::Attribution>* attributions;
};

// The client's collision/alias pass (ARCHITECTURE.md, "Name collisions and
// aliases"): one NameTable per namespace, client-plugins.json aliases routed
// to every name namespace claiming them. Collisions and identities composed
// ambiguously are fatal (within one namespace always; across namespaces when
// an alias key names one); an alias naming nothing, a core registration or
// a slot (none of which is aliased) is a warning. Messages
// are ready to print. Pure: no registries, no plugin loading.
struct ClientNameResolution {
    std::vector<std::string> fatal;
    std::vector<std::string> warnings;
};
ClientNameResolution ResolveClientNames(const std::vector<NameFeed>& feeds,
                                        const std::map<std::string, std::string>& aliases);

// Who declared each view and prompt action id first (ViewSpec::actions,
// PromptRenderer::Actions). An id is one binding for every declarer, so a
// second declaration shares it where that is meant -- one of the list
// widget's `list.*` ids (ListActions(), which every list view declares), or
// an id its own plugin declared before (a panel and its finder sharing a
// filter's key) -- as long as it gives the same default. Any other is a
// collision: one key would act for both. Ids core, a slot or a view's toggle
// own are the caller's to refuse first. Pure: no registries, no keymap.
class DeclaredActionClaims {
public:
    DeclaredActionClaims();
    // `declarer` names the declaring view or prompt for the message ("plugin
    // view 'tasks.find'"), `plugin` is its owner. "" when the id is now
    // `declarer`'s too; otherwise the refusal, ready to print.
    std::string Claim(const plugins::DeclaredAction& action, const std::string& plugin,
                      const std::string& declarer);

private:
    struct First {
        std::string plugin;
        std::string declarer;
        std::string default_key;
    };
    std::set<std::string> widget_ids_;
    std::map<std::string, First> first_;
};

}  // namespace minimal::client
