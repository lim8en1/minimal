// session-view -- the session and subagent pickers (session_view.hpp), and
// the unit's member tree and finder (unit_tree_view.hpp).

#include <cstdio>
#include <exception>
#include <memory>

#include <nlohmann/json.hpp>

#include "minimal/client/sdk/client_plugin_abi.h"
#include "minimal/common/config_reader.hpp"
#include "minimal/common/plugin_config_label.hpp"
#include "session_view.hpp"
#include "unit_tree_view.hpp"

namespace plugins = minimal::client::plugins;

namespace {

// client-plugins.d/session-view.json: whether the tree opens on its own. A
// bad file costs the setting (it stays on), never the pickers: core opens
// those by role, and a TUI without a session picker cannot reach its
// sessions. Said once, by the views hook.
bool AutoOpenTree(const nlohmann::json& config, bool warn) {
    try {
        minimal::config::Reader reader(
            config, minimal::common::PluginConfigLabel(minimal::common::kClientPluginConfigDirName,
                                                       "session-view"));
        const bool on = reader.Bool("auto_open_tree", true);
        reader.Finish();
        return on;
    } catch (const std::exception& error) {
        if (warn) {
            std::fprintf(stderr, "minimal: warning: %s -- the member tree opens on its own\n",
                         error.what());
        }
        return true;
    }
}

// The seams the views need: lists come from the server and opening is the
// host's; without them (a test host) there is nothing to show.
bool HasSeams(const plugins::ClientPluginRegistrationContext& context) {
    return context.ui != nullptr && context.actions != nullptr && context.widgets != nullptr &&
           context.client_api != nullptr && context.focus != nullptr;
}

}  // namespace

extern "C" {

MINIMAL_CLIENT_PLUGIN_ABI_SYMBOLS("session-view")

void minimal_client_plugin_register_views(plugins::ViewRegistry& registry,
                                          const plugins::ClientPluginRegistrationContext& context) {
    (void)AutoOpenTree(context.config, /*warn=*/true);
    if (!HasSeams(context)) return;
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
    // Only beside the tree it opens.
    if (!HasSeams(context) || !AutoOpenTree(context.config, /*warn=*/false)) return;
    registry.Register(std::make_unique<minimal::session_view::UnitTreeAutoOpen>(context.ui));
}

}  // extern "C"
