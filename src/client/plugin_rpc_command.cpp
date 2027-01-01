// `minimal plugin call|subscribe <plugin> <method> [<json>]`: a plugin's
// generic RPC channel (PluginCall / PluginSubscribe) from a shell, through the
// RUNNING server -- auto-spawned like `minimal run` when none runs. The calls go where
// the TUI's go, so they work beside a live session; loading the plugins in a
// process of its own cannot, because the running server holds plugins.db.
//
// `call` falls back to a CLIENT plugin's method (sdk/plugin_method.hpp) when
// no server plugin has the name: the client plugins' methods load here and
// the one asked for runs in this process -- session-export renders a
// transcript this way, on the machine whose shell redirects it.
//
// Payloads are the plugin's -- JSON, or text a method offers for a shell
// (cost-tracker's spend, "format": "text") -- printed exactly as sent; core
// transports them and reads none (a plugin's keep-alive lines included; a
// script filters what it does not want). A payload that does not end a line
// gets a newline, so JSON comes out one per line and text as written.

#include "client_entry.hpp"

#include <cstdio>
#include <string>
#include <vector>

#include <nlohmann/json.hpp>

#include "minimal/client/cli_args.hpp"
#include "minimal/client/plugin_method_call.hpp"
#include "minimal/client/rpc_policy.hpp"

namespace minimal::client::app {
namespace {

constexpr const char* kRpcUsage =
    "usage: minimal plugin call <plugin> <method> [<json>]       one call; prints the answer\n"
    "       minimal plugin subscribe <plugin> <method> [<json>]  prints each push as sent (a\n"
    "                                                            newline ends one that does not),\n"
    "                                                            until the server ends it\n";

// A failed call's exit code: the server out of reach (gone, or past the
// deadline) is "unavailable", like any other command's; everything else is
// the plugin's refusal.
int FailureCode(const grpc::Status& status) {
    return status.error_code() == grpc::StatusCode::UNAVAILABLE ||
                   status.error_code() == grpc::StatusCode::DEADLINE_EXCEEDED
               ? kUnavailable
               : kRefused;
}

// A failed write needs no handling past ending a subscription: stdio
// latches it, and main exits 74 for it (app.cpp's OutputChecked).
bool PrintLine(const std::string& payload) {
    const std::string line =
        payload.empty() || payload.back() != '\n' ? payload + "\n" : payload;
    return std::fwrite(line.data(), 1, line.size(), stdout) == line.size() &&
           std::fflush(stdout) == 0;
}

}  // namespace

bool IsPluginRpcCommand(const std::vector<std::string>& args) {
    return !args.empty() && (args[0] == "call" || args[0] == "subscribe");
}

int RunPluginRpcCommand(const std::vector<std::string>& args) {
    // `call --help` answers as the other plugin subcommands do: on stdout, 0.
    if (args.size() >= 2 && (args[1] == "--help" || args[1] == "-h")) {
        std::fputs(kRpcUsage, stdout);
        return kOk;
    }
    if (args.size() < 3 || args.size() > 4) {
        std::fputs(kRpcUsage, stderr);
        return kUsage;
    }
    const bool subscribe = args[0] == "subscribe";
    const std::string& plugin = args[1];
    const std::string& method = args[2];
    // An empty payload ("" from a script's unset variable) is no arguments,
    // as a missing one is -- not a document that fails to parse.
    const std::string payload = args.size() == 4 && !args[3].empty() ? args[3] : "{}";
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
        if (result.status.ok()) {
            PrintLine(result.payload);
            return kOk;
        }
        // No server plugin by that name: a client plugin's method, run here.
        if (result.status.error_code() == grpc::StatusCode::NOT_FOUND) {
            const auto local = CallClientPluginMethod(client.get(), plugin, method, payload);
            switch (local.kind) {
                case PluginMethodOutcome::Kind::kAnswered:
                    PrintLine(local.text);
                    return kOk;
                case PluginMethodOutcome::Kind::kRefused:
                case PluginMethodOutcome::Kind::kFault:
                    std::fprintf(stderr, "minimal: %s %s: %s\n", plugin.c_str(), method.c_str(),
                                 local.text.c_str());
                    return kRefused;
                case PluginMethodOutcome::Kind::kNoPlugin:
                    break;   // the server's answer stands
            }
            std::fprintf(stderr, "minimal: %s %s: %s\n", plugin.c_str(), method.c_str(),
                         result.status.error_message().c_str());
            if (!local.text.empty()) std::fprintf(stderr, "minimal: %s\n", local.text.c_str());
            return FailureCode(result.status);
        }
        std::fprintf(stderr, "minimal: %s %s: %s\n", plugin.c_str(), method.c_str(),
                     result.status.error_message().c_str());
        return FailureCode(result.status);
    }

    grpc::Status status;
    const auto outcome = client->PluginSubscribe(
        plugin, method, payload,
        [](const std::string& pushed) {
            // A closed stdout (`| head`) ends the subscription; main then
            // exits 74, as for any output lost (app.cpp's OutputChecked).
            return PrintLine(pushed);
        },
        &status);
    if (outcome == SubscribeOutcome::kError) {
        std::fprintf(stderr, "minimal: %s %s: %s\n", plugin.c_str(), method.c_str(),
                     status.error_message().c_str());
        return FailureCode(status);
    }
    return kOk;
}

}  // namespace minimal::client::app
