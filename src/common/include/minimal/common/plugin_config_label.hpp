#pragma once

// Where a plugin's own configuration lives, and the label its messages carry.
// An SDK header: plugins label their config::Reader with PluginConfigLabel.
//
// Per-plugin configuration is one file per plugin, beside the host's list
// file: <config dir>/plugins.d/<stem>.json (server), where <stem> is the
// module's file name without its extension -- the plugin's name for every
// bundled server plugin -- and <config dir>/client-plugins.d/<name>.json
// (client), by the plugin's declared name (a bundled module is minimal_<name>
// with '_' for '-': chat-view is minimal_chat_view.so).
// The list file (plugins.json) says only WHICH plugins load.

#include <string>
#include <string_view>

namespace minimal::common {

inline constexpr const char* kPluginConfigDirName = "plugins.d";
inline constexpr const char* kClientPluginConfigDirName = "client-plugins.d";

// "plugins.d/tools-web.json" -- the label a plugin's config messages start
// with, the same relative spelling as "plugins.json".
inline std::string PluginConfigLabel(std::string_view dir_name, std::string_view stem) {
    return std::string(dir_name) + "/" + std::string(stem) + ".json";
}

}  // namespace minimal::common
