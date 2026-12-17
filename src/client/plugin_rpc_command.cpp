// `minimal plugin call|subscribe <plugin> <method> [<json>]`: a plugin's
// generic RPC channel (PluginCall / PluginSubscribe) from a shell, through the
// RUNNING server -- auto-spawned like `-p` when none runs. The calls go where
// the TUI's go, so they work beside a live session; loading the plugins in a
// process of its own cannot, because the running server holds plugins.db.
//
// Payloads are plugin-owned JSON: printed as the server sent them, one per
// line. The one thing read is the subscription keep-alive,
// `{"type":"heartbeat"}` (plugins/policy.hpp kSubscriptionHeartbeat), which
// carries nothing for a reader and would be two lines a second.

#include "client_entry.hpp"

#include <cstdio>
#include <string>
#include <vector>

#include <nlohmann/json.hpp>

#include "minimal/client/cli_args.hpp"
#include "minimal/client/policy.hpp"

namespace minimal::client::app {
namespace {

constexpr const char* kRpcUsage =
    "usage: minimal plugin call <plugin> <method> [<json>]       one call; prints the answer\n"
    "       minimal plugin subscribe <plugin> <method> [<json>]  prints each push, one per line,\n"
    "                                                            until the server ends it\n";

// `minimal plugin`'s own code for a refused operation (plugin_cli.hpp): the
// plugin, method or payload was turned down.
constexpr int kRefused = 1;

bool PrintLine(const std::string& payload) {
    const std::string line = payload + "\n";
    return std::fwrite(line.data(), 1, line.size(), stdout) == line.size() &&
           std::fflush(stdout) == 0;
}

bool IsHeartbeat(const std::string& payload) {
    const auto value = nlohmann::json::parse(payload, nullptr, /*allow_exceptions=*/false);
    return value.is_object() && value.size() == 1 && value.value("type", "") == "heartbeat";
}

}  // namespace

bool IsPluginRpcCommand(const std::vector<std::string>& args) {
    return !args.empty() && (args[0] == "call" || args[0] == "subscribe");
}

int RunPluginRpcCommand(const std::vector<std::string>& args) {
    if (args.size() < 3 || args.size() > 4) {
        std::fputs(kRpcUsage, stderr);
        return kUsage;
    }
    const bool subscribe = args[0] == "subscribe";
    const std::string& plugin = args[1];
    const std::string& method = args[2];
    const std::string payload = args.size() == 4 ? args[3] : "{}";
    // Refused here rather than by the plugin: a shell-quoting slip should
    // read as one, not as whatever the plugin makes of a non-JSON body.
    if (nlohmann::json::parse(payload, nullptr, /*allow_exceptions=*/false).is_discarded()) {
        std::fprintf(stderr, "minimal: the payload is not JSON: %s\n", payload.c_str());
        return kUsage;
    }

    const auto client = ConnectOrReport(DefaultServerTarget(), /*autospawn=*/true,
                                        /*allow_version_mismatch=*/false);
    if (!client) return kUnavailable;

    if (!subscribe) {
        const auto result = client->PluginCall(plugin, method, payload, kPluginCliCallDeadline);
        if (!result.status.ok()) {
            std::fprintf(stderr, "minimal: %s %s: %s\n", plugin.c_str(), method.c_str(),
                         result.status.error_message().c_str());
            return kRefused;
        }
        PrintLine(result.json_payload);
        return kOk;
    }

    grpc::Status status;
    const auto outcome = client->PluginSubscribe(
        plugin, method, payload,
        [](const std::string& pushed) {
            // A closed stdout (`| head`) ends the subscription.
            return IsHeartbeat(pushed) || PrintLine(pushed);
        },
        &status);
    if (outcome == SubscribeOutcome::kError) {
        std::fprintf(stderr, "minimal: %s %s: %s\n", plugin.c_str(), method.c_str(),
                     status.error_message().c_str());
        return kRefused;
    }
    return kOk;
}

}  // namespace minimal::client::app
