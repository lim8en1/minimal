// notice-line -- the notice rows above the prompt (notice_line.hpp), in the
// optional notice_line slot.

#include <memory>

#include "minimal/client/sdk/client_plugin_abi.h"
#include "notice_line.hpp"

namespace plugins = minimal::client::plugins;

extern "C" {

MINIMAL_CLIENT_PLUGIN_ABI_SYMBOLS("notice-line")

void minimal_client_plugin_register_notice_line(
    plugins::NoticeLineRegistry& registry, const plugins::ClientPluginRegistrationContext&) {
    registry.Register(std::make_unique<minimal::client::notice_line::Line>());
}

}  // extern "C"
