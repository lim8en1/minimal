// session-view -- the session and subagent pickers (session_view.hpp), and
// the unit's member tree and finder (unit_tree_view.hpp).

#include <cstdio>
#include <exception>
#include <memory>

#include "minimal/client/sdk/client_plugin_abi.h"
#include "minimal/common/config_reader.hpp"
#include "minimal/common/plugin_config_label.hpp"
#include "session_view.hpp"
#include "unit_tree_view.hpp"

namespace plugins = minimal::client::plugins;

namespace {

// client-plugins.d/session-view.json, read by the views hook (the host runs
// it before the observers hook): whether the tree opens on its own.
bool auto_open_tree = true;

}  // namespace

extern "C" {

MINIMAL_CLIENT_PLUGIN_ABI_SYMBOLS("session-view")

void minimal_client_plugin_register_views(plugins::ViewRegistry& registry,
                                          const plugins::ClientPluginRegistrationContext& context) {
    // A bad file costs the setting, never the pickers: core opens those by
    // role, and a TUI without a session picker cannot reach its sessions.
    try {
        minimal::config::Reader reader(
            context.config,
            minimal::common::PluginConfigLabel(minimal::common::kClientPluginConfigDirName,
                                               "session-view"));
        auto_open_tree = reader.Bool("auto_open_tree", true);
        reader.Finish();
    } catch (const std::exception& error) {
        std::fprintf(stderr, "minimal: warning: %s -- using the defaults\n", error.what());
    }
    // Lists come from the server and opening is the host's: without either
    // (a test host) there is nothing to show.
    if (context.ui == nullptr || context.actions == nullptr || context.widgets == nullptr ||
        context.client_api == nullptr || context.focus == nullptr) {
        return;
    }
    const minimal::session_view::Seams seams{
        context.ui, context.actions, context.widgets, context.client_api, context.focus,
        std::make_shared<minimal::session_view::ChildrenTarget>()};
    registry.Register(std::make_unique<minimal::session_view::SessionsView>(seams));
    registry.Register(std::make_unique<minimal::session_view::SubagentsView>(seams));

    auto tree = std::make_shared<minimal::session_view::UnitTree>(context.client_api, context.ui,
                                                                  context.actions);
    const minimal::session_view::UnitTreeSeams tree_seams{context.ui, context.actions,
                                                          context.widgets, context.keys};
    registry.Register(std::make_unique<minimal::session_view::UnitTreeView>(tree, tree_seams));
    registry.Register(std::make_unique<minimal::session_view::MemberFinderView>(tree, tree_seams));
}

void minimal_client_plugin_register_observers(plugins::ObserverRegistry& registry,
                                              const plugins::ClientPluginRegistrationContext& context) {
    if (!auto_open_tree || context.ui == nullptr) return;
    registry.Register(std::make_unique<minimal::session_view::UnitTreeAutoOpen>(context.ui));
}

}  // extern "C"
