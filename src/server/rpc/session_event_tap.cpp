#include "minimal/rpc/session_event_tap.hpp"

#include <google/protobuf/util/json_util.h>

#include <utility>

#include "minimal/agent/session_registry.hpp"
#include "minimal/rpc/stream_attachment.hpp"
#include "minimal/rpc/transport_channels.hpp"

namespace minimal::rpc {
namespace {

class TapWatch final : public agent::SessionWatch {
public:
    TapWatch(std::shared_ptr<TransportChannels> channels, EventBroadcaster::Handle handle)
        : channels_(std::move(channels)), handle_(std::move(handle)) {}
    ~TapWatch() override { channels_->queue.Unsubscribe(handle_); }

    Next Wait(std::chrono::milliseconds wait) override {
        bool ended = false;
        auto event = channels_->queue.PopFor(handle_, wait, ended);
        if (!event) return {ended ? Status::kEnded : Status::kIdle, {}};
        Next next{Status::kEvent, {}};
        google::protobuf::util::JsonPrintOptions options;
        options.preserve_proto_field_names = true;
        if (!google::protobuf::util::MessageToJsonString(*event, &next.event, options).ok()) {
            // Every ServerEvent is a plain message of strings and numbers;
            // a failure would be a protobuf bug, so the watch says so rather
            // than dropping the event silently.
            next.event = R"({"error":{"message":"event could not be encoded as JSON"}})";
        }
        return next;
    }

private:
    std::shared_ptr<TransportChannels> channels_;
    EventBroadcaster::Handle handle_;
};

}  // namespace

std::unique_ptr<agent::SessionWatch> SessionEventTap::Watch(const std::string& session_id) {
    if (sessions_ == nullptr) return nullptr;
    const auto session = sessions_->Find(session_id);
    if (!session) return nullptr;
    auto channels = StreamAttachment::TransportOf(*session).channels();
    auto handle = channels->queue.SubscribeObserver();
    // A session found but already tearing down hands back a closed, empty
    // subscription: the watch would end at once with nothing, which reads
    // as a session that ran and said nothing -- "not running" instead. One
    // that closed with events queued (its resync, maybe SessionEnded) still
    // has something to say and is kept.
    if (channels->queue.closed(handle) && channels->queue.queued(handle) == 0) {
        channels->queue.Unsubscribe(handle);
        return nullptr;
    }
    return std::make_unique<TapWatch>(std::move(channels), std::move(handle));
}

}  // namespace minimal::rpc
