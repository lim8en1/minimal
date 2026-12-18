#pragma once

// A method a client plugin answers from a shell: `minimal plugin call
// <plugin> <method> [<json>]` reaches it when no server plugin has that name
// (plugin_rpc_command.cpp). The client-side twin of a server PluginEndpoint's
// Call, for work that belongs on the machine the user is at -- session-export
// renders a transcript the CLI then prints for a redirect to write.

#include <string>
#include <string_view>

#include "minimal/plugins/plugin_refusal.hpp"

namespace minimal::client::plugins {

class PluginMethod {
public:
    virtual ~PluginMethod() = default;

    // The <method> it answers. Methods are per plugin: two plugins may each
    // offer "export".
    virtual std::string_view name() const = 0;

    // One call: the JSON arguments in, the payload `minimal plugin call`
    // prints out -- JSON, or text where the method offers it, printed as
    // returned (a newline added only if it does not end a line). Runs on the
    // CLI's main thread and may block (the ClientApi calls do). Throw
    // PluginRefusal(reason) for a request it cannot serve: the shell sees the
    // reason and exit 1. Any other throw is a plugin fault, reported as one.
    virtual std::string Call(const std::string& json_args) = 0;
};

}  // namespace minimal::client::plugins
