#pragma once

// `minimal plugin call` for a CLIENT plugin's method (sdk/plugin_method.hpp):
// loads the client plugins client-plugins.json enables -- their methods hook
// alone, with the data path over `client` -- and runs the one method in this
// process. In core rather than the executable so the catch of a plugin's
// PluginRefusal sits beside the registry it dispatches through.

#include <string>

namespace minimal::client {

class SessionClient;

struct PluginMethodOutcome {
    enum class Kind {
        kAnswered,    // `text` is the payload
        kNoPlugin,    // no client plugin by that name loaded; `text`, when
                      // set, lists the ones that failed before naming
                      // themselves (one of them may be it)
        kRefused,     // `text` is the reason: a PluginRefusal, or no such method
        kFault,       // `text` says what the plugin threw
    };
    Kind kind = Kind::kNoPlugin;
    std::string text;
};

PluginMethodOutcome CallClientPluginMethod(SessionClient* client, const std::string& plugin,
                                           const std::string& method,
                                           const std::string& json_args);

}  // namespace minimal::client
