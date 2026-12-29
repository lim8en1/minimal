// Serves the generic client channel (PluginCall / PluginSubscribe): Provides a
// PluginEndpoint under PluginEndpointServiceName("fixture-endpoint"), which
// the RPC layer dispatches to by plugin_name. The pair proof's SERVER half --
// the client half is a SessionClient::PluginCall/PluginSubscribe caller.
//
// Contract (also asserted by the wire tests):
//   Call("ping", payload)           -> {"pong": <payload verbatim>}
//   Call("echo.<suffix>", payload)  -> <payload> + "/" + <suffix>
//   Call("boom", ...)               -> throws (the RPC answers INTERNAL)
//   Call("refuse", reason)          -> PluginRefusal(reason) (FAILED_PRECONDITION)
//   Subscribe("ticks", <count>)     -> pushes "tick-0".."tick-<count-1>",
//                                      stopping early if the sink says stop
//   Subscribe("refuse", reason)     -> PluginRefusal(reason)
//   Subscribe("once", payload)      -> pushes payload, then ends the stream
//   Subscribe("keep-refuse", ...)   -> keeps the sink, then refuses (false)
//   Call("kept-closed", ...)        -> "true" when the sink "keep-refuse" kept
//                                      reads closed, "false" otherwise
//   Subscribe("flood", ...)         -> pushes 64 KiB payloads until Push
//                                      answers false
//   Call("flood-ended", ...)        -> "true" once that pusher stopped
#include "minimal/plugins/plugin_abi.h"
#include "minimal/plugins/plugin_endpoint.hpp"
#include "minimal/plugins/plugin_refusal.hpp"
#include "minimal/plugins/service_registry.hpp"

#include <atomic>
#include <memory>
#include <mutex>
#include <thread>

namespace {

namespace plugins = minimal::plugins;

class FixtureEndpoint final : public plugins::PluginEndpoint {
public:
    std::string Call(const std::string& method, const std::string& json_payload) override {
        if (method == "ping") return "{\"pong\":" + json_payload + "}";
        if (method.rfind("echo.", 0) == 0) return json_payload + "/" + method.substr(5);
        if (method == "boom") throw std::runtime_error("fixture endpoint failure");
        if (method == "refuse") throw plugins::PluginRefusal(json_payload);
        if (method == "flood-ended") return flood_ended_.load() ? "true" : "false";
        if (method == "kept-closed") {
            std::lock_guard<std::mutex> lock(kept_mutex_);
            return kept_ != nullptr && kept_->Closed() ? "true" : "false";
        }
        throw std::runtime_error("unknown method: " + method);
    }

    bool Subscribe(const std::string& method, const std::string& json_payload,
                   std::shared_ptr<plugins::PluginSubscriptionSink> sink) override {
        if (method == "refuse") throw plugins::PluginRefusal(json_payload);
        if (method == "keep-refuse") {
            // A plugin that registered the sink before deciding to refuse.
            std::lock_guard<std::mutex> lock(kept_mutex_);
            kept_ = sink;
            return false;
        }
        if (method == "once") {
            std::thread([sink, json_payload] {
                sink->Push(json_payload);
                sink->End();
            }).detach();
            return true;
        }
        if (method == "flood") {
            std::thread([this, sink] {
                const std::string chunk(64 * 1024, 'f');
                while (sink->Push(chunk)) {
                }
                flood_ended_ = true;
            }).detach();
            return true;
        }
        if (method != "ticks") return false;
        // Pushed from a thread the endpoint owns; the shared sink makes the
        // subscriber's disconnect safe whenever it lands.
        const int count = std::stoi(json_payload.empty() ? "1" : json_payload);
        std::thread([sink, count] {
            for (int i = 0; i < count; ++i) {
                if (!sink->Push("tick-" + std::to_string(i))) return;
                std::this_thread::sleep_for(std::chrono::milliseconds(10));
            }
        }).detach();
        return true;
    }

private:
    std::atomic<bool> flood_ended_{false};
    std::mutex kept_mutex_;
    std::shared_ptr<plugins::PluginSubscriptionSink> kept_;
};

FixtureEndpoint& Endpoint() {
    static FixtureEndpoint endpoint;
    return endpoint;
}

}  // namespace

extern "C" {
const char* minimal_plugin_abi_tag() { return minimal::common::AbiTag(); }
const char* minimal_plugin_name() { return "fixture-endpoint"; }
const char* minimal_plugin_version() { return "1.0.0"; }

void minimal_plugin_register_services(plugins::ServiceRegistry& registry,
                                      const plugins::PluginRegistrationContext&) {
    registry.Provide(plugins::PluginEndpointServiceName("fixture-endpoint"), &Endpoint());
}
}
