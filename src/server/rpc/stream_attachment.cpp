#include "minimal/rpc/stream_attachment.hpp"

#include <stdexcept>

namespace minimal::rpc {

EventTranslator& StreamAttachment::TransportOf(agent::Session& session) {
    auto* translator = dynamic_cast<EventTranslator*>(session.transport().get());
    if (translator == nullptr) {
        throw std::logic_error("session " + session.info().session_id +
                               " has no rpc::EventTranslator transport");
    }
    return *translator;
}

StreamAttachment::StreamAttachment(agent::Session& session, Mode mode,
                                   const char* observer_reason)
    : session_(session), transport_(TransportOf(session)) {
    if (mode == Mode::kObserver) {
        // A watcher: nothing for the session to count, so nothing to undo.
        handle_ = transport_.queue().SubscribeObserver(observer_reason);
        observer_.store(true, std::memory_order_release);
        attached_ = true;
        return;
    }
    handle_ = transport_.queue().Subscribe();
    try {
        session_.NotifyAttached();
    } catch (...) {
        transport_.queue().Unsubscribe(handle_);  // never leave a subscriber nobody counted
        throw;
    }
    attached_ = true;
}

std::size_t StreamAttachment::SubscriberCount() const {
    return transport_.queue().subscriber_count();
}

bool StreamAttachment::Promote() {
    if (!observer()) return true;
    if (!attached_ || !transport_.queue().Promote(handle_)) return false;
    try {
        session_.NotifyAttached();
    } catch (...) {
        // Never a subscriber the session did not count: it leaves instead.
        transport_.queue().Unsubscribe(handle_);
        attached_ = false;
        throw;
    }
    observer_.store(false, std::memory_order_release);
    return true;
}

bool StreamAttachment::PublishTo(v1::ServerEvent event) const {
    return transport_.queue().PublishTo(handle_, std::move(event));
}

void StreamAttachment::ReplayOpenPrompts() const {
    transport_.pending().DeliverOpenPrompts([this](v1::ServerEvent prompt) {
        transport_.queue().PublishToIfAbsent(handle_, std::move(prompt));
    });
}

std::optional<v1::ServerEvent> StreamAttachment::Pop() const {
    auto event = transport_.queue().Pop(handle_);
    if (event && event->has_resync_required()) CompleteResync(*event->mutable_resync_required());
    return event;
}

namespace {

// The request_id of a prompt event (the three kinds PendingRequests holds).
const std::string& PromptRequestId(const v1::ServerEvent& prompt) {
    switch (prompt.payload_case()) {
        case v1::ServerEvent::kPermissionRequest: return prompt.permission_request().request_id();
        case v1::ServerEvent::kConfirmationRequest:
            return prompt.confirmation_request().request_id();
        case v1::ServerEvent::kPluginPrompt: return prompt.plugin_prompt().request_id();
        default: break;
    }
    static const std::string kNone;
    return kNone;
}

}  // namespace

void StreamAttachment::CompleteResync(v1::ResyncRequiredEvent& resync) const {
    auto* snapshot = resync.mutable_snapshot();
    // Before the queued turns: a turn that pops between the two reads is then
    // either listed with its row past last_seq, or not listed at all.
    snapshot->set_last_seq(session_.TranscriptLastSeq());
    for (auto& request_id : transport_.in_flight().Snapshot()) {
        snapshot->add_commands_in_flight(std::move(request_id));
    }
    for (auto& turn : session_.QueuedTurns()) {
        auto* queued = snapshot->add_queued_turns();
        queued->set_turn_id(turn.turn_id);
        queued->set_text(std::move(turn.text));
        queued->set_steered(turn.steered);
        queued->set_request_id(std::move(turn.request_id));
    }
    // The writer is this stream's only consumer and holds no lock here; the
    // replay enqueues behind the notice it is about to write.
    transport_.pending().DeliverOpenPrompts([this, snapshot](v1::ServerEvent prompt) {
        const std::string& request_id = PromptRequestId(prompt);
        if (!request_id.empty()) snapshot->add_open_prompts(request_id);
        transport_.queue().PublishToIfAbsent(handle_, std::move(prompt));
    });
}

void StreamAttachment::Detach() {
    if (!attached_) return;
    attached_ = false;
    transport_.queue().Unsubscribe(handle_);
    if (!observer()) session_.NotifyDetached();
}

}  // namespace minimal::rpc
