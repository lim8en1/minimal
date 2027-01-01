// The core-facing adapters over the hub: the tool source, the generic plugin
// channel endpoint, and the session observer.

#include <algorithm>
#include <stdexcept>

#include "minimal/plugins/plugin_refusal.hpp"
#include "sdk_tools.hpp"

namespace minimal::sdk_tools {

using nlohmann::json;

// --- tool source "sdk" -------------------------------------------------------------------

std::vector<std::string> SdkToolSource::Members() const {
    // Every toolset served now or ever (remembered across restarts), so a
    // preset naming one is not flagged at startup, before any client connects.
    return hub_->KnownToolsets();
}

std::vector<std::string> SdkToolSource::MembersFor(const json& options) const {
    std::vector<std::string> toolsets;
    if (options.is_null()) return toolsets;
    if (!options.is_object()) throw std::runtime_error("must be a map");
    for (const auto& [key, value] : options.items()) {
        if (key != "toolsets") {
            throw std::runtime_error("unknown key '" + key + "' (want toolsets)");
        }
        if (!value.is_array()) throw std::runtime_error("toolsets must be a list of toolset names");
        for (const auto& item : value) {
            // A name no client can serve (what Serve holds a toolset to)
            // names a group nothing ever publishes into.
            if (!item.is_string() || !IsValidName(item.get_ref<const std::string&>()) ||
                !FitsAToolName(item.get_ref<const std::string&>())) {
                throw std::runtime_error("toolsets must contain toolset names");
            }
            const auto& name = item.get_ref<const std::string&>();
            if (std::find(toolsets.begin(), toolsets.end(), name) == toolsets.end()) {
                toolsets.push_back(name);
            }
        }
    }
    return toolsets;
}

std::string SdkToolSource::GroupOf(const std::string& member) const { return Group(member); }

// Returns at once, touching only the hub this source keeps alive: an
// activation thread has nothing here for the plugin's shutdown to wait for.
bool SdkToolSource::Activate(const std::string& member, std::string& error) {
    if (hub_->IsServed(member)) return true;
    error = "no SDK client is serving toolset '" + member + "' yet; its tools appear once one does";
    return false;
}

std::string SdkToolSource::ReconnectHint(const std::string& member) const {
    (void)member;
    return "start the SDK program that serves it";
}

// --- endpoint "sdk-tools.endpoint" --------------------------------------------------------

namespace {

json ParsePayload(const std::string& payload) {
    if (payload.empty()) return json::object();
    try {
        return json::parse(payload);
    } catch (const json::parse_error& e) {
        throw plugins::PluginRefusal(std::string("the payload is not JSON: ") + e.what());
    }
}

}  // namespace

std::string SdkEndpoint::Call(const std::string& method, const std::string& json_payload) {
    const json request = ParsePayload(json_payload);
    if (method == "hello") {
        return json{{"plugin", kPluginName}, {"protocol", kProtocolVersion}}.dump();
    }
    if (method == "result") {
        hub_->Result(request);
        return "{}";
    }
    if (method == "bind") {
        hub_->Bind(request);
        return "{}";
    }
    if (method == "unbind") {
        hub_->Unbind(request);
        return "{}";
    }
    if (method == "status") return hub_->Status().dump();
    throw plugins::PluginRefusal("sdk-tools has no call '" + method +
                                 "' (hello, result, bind, unbind, status; serve is a "
                                 "subscription)");
}

bool SdkEndpoint::Subscribe(const std::string& method, const std::string& json_payload,
                            std::shared_ptr<plugins::PluginSubscriptionSink> sink) {
    if (method != "serve") return false;
    hub_->Serve(ParsePayload(json_payload), std::move(sink));
    return true;
}

// --- session observer ---------------------------------------------------------------------

// A child session's calls go where its launcher's would (its unit's edge); a
// run its launcher's process started has its own client to bind it.
void SdkSessionObserver::OnSessionCreated(const agent::SessionInfo& info) {
    if (info.depth == 0) return;
    if (const auto hub = hub_.lock()) hub->NoteSession(info.session_id, info.launched_by_session_id);
}

void SdkSessionObserver::OnSessionEnded(const agent::SessionInfo& info) {
    if (const auto hub = hub_.lock()) hub->ForgetSession(info.session_id);
}

}  // namespace minimal::sdk_tools
