// SessionService: the status watch (WatchSessions). The registry's status hub
// (agent/session_status_hub.hpp) says which members of the scope changed;
// this reads each one's status where ListSessions reads it and streams it.
// See ARCHITECTURE.md "The status watch".

#include <exception>
#include <optional>
#include <string>
#include <unordered_map>
#include <utility>

#include "minimal/agent/session_status_hub.hpp"
#include "minimal/common/utf8.hpp"
#include "minimal/rpc/policy.hpp"
#include "minimal/rpc/session_service.hpp"

namespace minimal::rpc {
namespace {

// What a watch last sent per member, so a change that reads the same is not
// sent again. Only saves traffic: a status replaces the client's row whole,
// so forgetting (past kWatchSentMemoMax) costs a repeat, never a wrong row.
class SentMemo {
public:
    // Whether `status` differs from what was last sent for its member, noting
    // it as sent.
    bool Changed(const v1::SessionStatus& status) {
        std::string bytes = status.SerializeAsString();
        const auto it = sent_.find(status.session_id());
        if (it != sent_.end()) {
            if (it->second == bytes) return false;
            it->second = std::move(bytes);
            return true;
        }
        if (sent_.size() >= kWatchSentMemoMax) sent_.clear();
        sent_.emplace(status.session_id(), std::move(bytes));
        return true;
    }
    void Forget(const std::string& session_id) { sent_.erase(session_id); }
    void Clear() { sent_.clear(); }

private:
    std::unordered_map<std::string, std::string> sent_;
};

}  // namespace

std::optional<v1::SessionStatus> SessionServiceImpl::StatusOf(
    const agent::StatusMember& member) const {
    const auto session = member.ended ? nullptr : sessions_.Find(member.session_id);
    // The listing's own reading (ViewOf). A member the hub still holds live
    // that reads NOT_LIVE is leaving -- out of the registry, or terminating
    // -- and its Left() follows with when it ended and its last labels: it
    // is sent then, never half-told now.
    const LiveView view = session ? ViewOf(*session) : LiveView{};
    if (!member.ended && view.state == v1::SESSION_LIVE_STATE_NOT_LIVE) return std::nullopt;
    const agent::SessionLabels labels = member.ended ? member.ended->labels : session->StatusLabels();

    v1::SessionStatus out;
    out.set_session_id(member.session_id);
    out.set_launched_by_session_id(member.launched_by_session_id);
    out.set_root_session_id(member.root_session_id);
    out.set_depth(member.depth);
    out.set_group_id(member.group_id);
    out.set_project_root(member.project_root);
    out.set_opened_at_unix_ms(member.opened_at_unix_ms);
    // Scrubbed as every other emission of them is: a name is anybody's
    // text, a display name frontmatter's.
    out.set_name(common::ScrubUtf8(labels.name));
    out.set_agent_preset(common::ScrubUtf8(labels.agent_preset));
    out.set_agent_preset_display_name(common::ScrubUtf8(labels.agent_preset_name));
    out.set_model(common::ScrubUtf8(labels.model));
    out.set_live_state(view.state);
    if (member.ended) {
        out.set_ended_at_unix_ms(member.ended->at_unix_ms);
        return out;
    }
    out.set_pending_prompt_kind(view.pending_prompt_kind);
    out.set_pending_prompt_request_id(view.pending_prompt_request_id);
    out.set_paused(session->paused());
    return out;
}

grpc::Status SessionServiceImpl::ResolveWatchScope(const v1::WatchSessionsRequest& request,
                                                   agent::StatusScope& out) const {
    try {
        switch (request.scope_case()) {
            case v1::WatchSessionsRequest::kRootSessionId: {
                const std::string& id = request.root_session_id();
                if (id.empty()) {
                    return grpc::Status(grpc::StatusCode::INVALID_ARGUMENT,
                                        "root_session_id is empty");
                }
                const auto row = db_.GetSession(id);
                if (!row) {
                    return grpc::Status(grpc::StatusCode::NOT_FOUND, "no session '" + id + "'");
                }
                // A unit is watched from its top: one under it would watch a
                // scope no row names (nothing is rooted at it).
                if (row->depth > 0 && row->root_session_id) {
                    return grpc::Status(grpc::StatusCode::INVALID_ARGUMENT,
                                        "session '" + id + "' runs in the unit of '" +
                                            *row->root_session_id + "'; watch that one");
                }
                out = agent::StatusScope{agent::StatusScope::Kind::kUnit, id};
                return grpc::Status::OK;
            }
            case v1::WatchSessionsRequest::kGroupId: {
                const std::string& id = request.group_id();
                if (id.empty()) {
                    return grpc::Status(grpc::StatusCode::INVALID_ARGUMENT, "group_id is empty");
                }
                const auto group = db_.GetGroup(id);
                if (!group) {
                    return grpc::Status(grpc::StatusCode::NOT_FOUND, "no group '" + id + "'");
                }
                // Its members went with it: nothing is left to watch.
                if (group->deleted_at_unix_ms) {
                    return grpc::Status(grpc::StatusCode::FAILED_PRECONDITION,
                                        "group '" + group->name + "' was deleted");
                }
                out = agent::StatusScope{agent::StatusScope::Kind::kGroup, id};
                return grpc::Status::OK;
            }
            case v1::WatchSessionsRequest::SCOPE_NOT_SET:
                break;
        }
    } catch (const std::exception& e) {
        return grpc::Status(grpc::StatusCode::INTERNAL, e.what());
    }
    return grpc::Status(grpc::StatusCode::INVALID_ARGUMENT,
                        "a watch names its scope: root_session_id or group_id");
}

grpc::Status SessionServiceImpl::WatchSessions(grpc::ServerContext* context,
                                               const v1::WatchSessionsRequest* request,
                                               grpc::ServerWriter<v1::SessionStatusEvent>* writer) {
    // The access a listing of the same sessions needs, and no more: a unit
    // and a group are listed across projects (ListSessions root_session_id,
    // group_id), so they are watched across projects too.
    const auto admission = Admit();
    if (!admission.ok()) return admission.status();
    agent::StatusScope scope;
    if (const auto status = ResolveWatchScope(*request, scope); !status.ok()) return status;

    // Contained, the whole stream: an exception leaving a handler is
    // undefined behavior, and a status read touches the store's and the
    // session's state.
    try {
        // Opened before anything is read: the first batch is the snapshot,
        // and every change after it is queued for this watch alone -- a slow
        // client falls behind into a resync, never into a session's way.
        const auto watch = sessions_.status_hub().Open(std::move(scope));
        // Counted as an attached client while it streams, like a plugin
        // subscription: the idle exit must not close the server under it.
        const AttachedClientSlot watch_slot(this);
        SentMemo sent;
        const auto send = [writer](const v1::SessionStatusEvent& event) {
            return writer->Write(event);
        };
        // Until the client goes, or the server closes its gate (shutdown):
        // a watch never holds an exit up past its next poll.
        while (!context->IsCancelled() && gate_.state() != CallGate::State::kClosed) {
            auto batch = watch->Next(kWatchCancelPoll);
            if (!batch) continue;
            if (batch->resync) {
                v1::SessionStatusEvent marker;
                marker.mutable_resync()->set_reason("overflow");
                if (!send(marker)) break;
            }
            if (batch->snapshot) {
                sent.Clear();
                v1::SessionStatusEvent event;
                auto* snapshot = event.mutable_snapshot();
                snapshot->set_truncated(batch->truncated);
                for (const auto& member : batch->members) {
                    auto status = StatusOf(member);
                    if (!status) continue;
                    (void)sent.Changed(*status);
                    *snapshot->add_members() = std::move(*status);
                }
                if (!send(event)) break;
                continue;
            }
            bool open = true;
            for (const auto& member : batch->members) {
                auto status = StatusOf(member);
                if (!status || !sent.Changed(*status)) continue;
                v1::SessionStatusEvent event;
                *event.mutable_status() = std::move(*status);
                if (!(open = send(event))) break;
            }
            for (const auto& id : batch->removed) {
                if (!open) break;
                sent.Forget(id);
                v1::SessionStatusEvent event;
                event.mutable_status()->set_session_id(id);
                event.mutable_status()->set_live_state(v1::SESSION_LIVE_STATE_NOT_LIVE);
                event.mutable_status()->set_removed(true);
                open = send(event);
            }
            if (!open) break;
        }
    } catch (const std::exception& e) {
        logger_.warn("WatchSessions: {}", e.what());
        return grpc::Status(grpc::StatusCode::INTERNAL, e.what());
    } catch (...) {
        logger_.warn("WatchSessions: a non-standard exception");
        return grpc::Status(grpc::StatusCode::INTERNAL, "the watch failed");
    }
    return grpc::Status::OK;
}

}  // namespace minimal::rpc
