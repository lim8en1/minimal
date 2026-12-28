#include "peek_endpoint.hpp"

#include <stdexcept>
#include <thread>
#include <utility>

#include <nlohmann/json.hpp>

#include "minimal/agent/session_event_service.hpp"
#include "minimal/common/logger.hpp"
#include "minimal/plugins/plugin_refusal.hpp"
#include "peek_policy.hpp"
#include "peek_text.hpp"

namespace minimal::peek {
namespace {

struct WatchRequest {
    std::string session_id;
    bool follow = false;
    bool text = false;
};

// Refusals throw PluginRefusal: the RPC answers the subscriber with the
// reason alone, which is what `minimal plugin subscribe` prints.
WatchRequest ParseWatch(const std::string& json_payload) {
    const auto args = nlohmann::json::parse(json_payload.empty() ? "{}" : json_payload, nullptr,
                                            /*allow_exceptions=*/false);
    if (!args.is_object()) throw plugins::PluginRefusal("the arguments are not a JSON object");
    // A misspelt key ("folow") would otherwise watch the wrong way silently.
    for (const auto& [key, value] : args.items()) {
        if (key != "session_id" && key != "follow" && key != "format") {
            throw plugins::PluginRefusal("unknown key \"" + key +
                                         "\" (takes session_id, follow, format)");
        }
    }
    WatchRequest request;
    const auto id = args.find("session_id");
    if (id == args.end() || !id->is_string() || id->get<std::string>().empty()) {
        throw plugins::PluginRefusal("needs \"session_id\": the session to watch");
    }
    request.session_id = id->get<std::string>();
    if (const auto follow = args.find("follow"); follow != args.end()) {
        if (!follow->is_boolean()) {
            throw plugins::PluginRefusal("\"follow\" is true or false");
        }
        request.follow = follow->get<bool>();
    }
    if (const auto format = args.find("format"); format != args.end()) {
        if (!format->is_string() || (*format != "json" && *format != "text")) {
            throw plugins::PluginRefusal("\"format\" is \"json\" or \"text\"");
        }
        request.text = *format == "text";
    }
    return request;
}

bool Has(const nlohmann::json& event, const char* name) {
    return event.is_object() && event.contains(name);
}

// One subscription's life, on its own thread: relay until the turn (or, with
// follow, the session) ends or the subscriber leaves; then end the stream.
void Relay(std::unique_ptr<agent::SessionWatch> watch, WatchRequest request,
           std::shared_ptr<plugins::PluginSubscriptionSink> sink) {
    TextFormatter text;
    const auto push_text = [&](const std::vector<std::string>& lines) {
        for (const auto& line : lines) {
            if (!sink->Push(line)) return false;
        }
        return true;
    };
    // The thread is detached: an exception escaping it is std::terminate --
    // the whole server -- so a failure ends this one stream instead.
    try {
        while (!sink->Closed()) {
            const auto next = watch->Wait(kIdleCheck);
            if (next.status == agent::SessionWatch::Status::kIdle) continue;
            if (next.status == agent::SessionWatch::Status::kEnded) {
                if (request.text) push_text(text.Flush());
                break;
            }
            const auto event =
                nlohmann::json::parse(next.event, nullptr, /*allow_exceptions=*/false);
            const bool alive =
                request.text ? push_text(text.Feed(event)) : sink->Push(next.event);
            if (!alive) break;
            if (Has(event, "session_ended")) break;
            if (Has(event, "turn_completed") && !request.follow) break;
        }
    } catch (const std::exception& error) {
        common::DefaultLogger().warn("peek: watch relay stopped: {}", error.what());
    } catch (...) {
        common::DefaultLogger().warn("peek: watch relay stopped: a non-standard exception");
    }
    sink->End();
}

}  // namespace

std::string PeekEndpoint::Call(const std::string& method, const std::string&) {
    throw plugins::PluginRefusal("no call '" + method +
                                 "': peek's methods are subscriptions (minimal plugin subscribe "
                                 "peek watch '{\"session_id\": \"...\"}')");
}

bool PeekEndpoint::Subscribe(const std::string& method, const std::string& json_payload,
                             std::shared_ptr<plugins::PluginSubscriptionSink> sink) {
    if (method != "watch") return false;
    WatchRequest request = ParseWatch(json_payload);
    auto* events = services_ != nullptr
                       ? static_cast<agent::SessionEventService*>(
                             services_->Find(agent::kSessionEventServiceName))
                       : nullptr;
    if (events == nullptr) {
        throw plugins::PluginRefusal("this server offers no session events to watch");
    }
    auto watch = events->Watch(request.session_id);
    if (!watch) {
        throw plugins::PluginRefusal("session " + request.session_id +
                                 " is not running (peek watches live sessions)");
    }
    std::thread(Relay, std::move(watch), std::move(request), std::move(sink)).detach();
    return true;
}

}  // namespace minimal::peek
