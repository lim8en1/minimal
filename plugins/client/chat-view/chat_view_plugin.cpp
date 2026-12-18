// chat-view -- the chat as the TUI's body (chat_surface.hpp), in the required
// chat_surface slot, and its /copy command.

#include <memory>

#include "chat_surface.hpp"
#include "minimal/client/sdk/client_plugin_abi.h"

namespace plugins = minimal::client::plugins;
namespace chat_view = minimal::client::chat_view;

namespace {

// Where /copy finds the surface (SurfaceLink): one per loaded plugin.
const std::shared_ptr<chat_view::SurfaceLink>& Link() {
    static const auto link = std::make_shared<chat_view::SurfaceLink>();
    return link;
}

}  // namespace

extern "C" {

MINIMAL_CLIENT_PLUGIN_ABI_SYMBOLS("chat-view")

void minimal_client_plugin_register_chat_surface(
    plugins::ChatSurfaceRegistry& registry,
    const plugins::ClientPluginRegistrationContext& context) {
    registry.Register(std::make_unique<chat_view::Surface>(
        chat_view::ParseSurfaceConfig(context.config), context.ui, Link()));
}

void minimal_client_plugin_register_client_commands(
    plugins::ClientCommandRegistry& registry,
    const plugins::ClientPluginRegistrationContext& context) {
    // Without focus there is no telling which tab's chat to copy from.
    if (context.focus == nullptr) return;
    registry.Register(std::make_unique<chat_view::CopyCommand>(Link(), context.focus));
}

}  // extern "C"
