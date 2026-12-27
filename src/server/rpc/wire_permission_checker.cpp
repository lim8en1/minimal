#include "minimal/rpc/wire_permission_checker.hpp"

#include <algorithm>
#include <utility>

#include "minimal/common/logger.hpp"
#include "minimal/common/utf8.hpp"
#include "minimal/rpc/proto_convert.hpp"

namespace minimal::rpc {

WirePermissionChecker::WirePermissionChecker(std::string session_id,
                                             EventBroadcaster& queue,
                                             PendingRequests& pending,
                                             std::chrono::milliseconds unattended_timeout)
    : prompt_(std::move(session_id), queue, pending, unattended_timeout, "perm-",
              /*turn_scoped=*/true) {}

tools::PermissionResponse WirePermissionChecker::check(const tools::PermissionRequest& request) {
    // No usable answer (cancelled, terminating, timed out, or the wrong kind
    // of answer) is a deny -- decided here, not in WirePrompt, which only
    // reports that nothing usable arrived.
    // AN INCOMPLETE DISCLOSURE GRANTS NOTHING BEYOND THIS CALL. The human
    // could not see everything the call does, so a standing grant would
    // approve what nobody was shown: such a prompt offers no grant (only a
    // one-time allow), and any grant key in the answer is refused below.
    const bool grantable = request.disclosure.complete;
    const std::optional<PermissionAnswer> answer = prompt_.Ask<PermissionAnswer>(
        [&request, grantable](v1::ServerEvent& event, const std::string& request_id) {
            auto* permission = event.mutable_permission_request();
            *permission = ToProto(request);
            if (!grantable) permission->clear_grants();
            permission->set_request_id(request_id);
        });
    if (!answer) {
        return tools::PermissionResponse{tools::PermissionDecision::Deny, {}};
    }
    // A grant key is only meaningful as the answer to something THIS request
    // offered -- filtered here, not at the reader, because only the request
    // that built the disclosure knows what it offered. Taking arbitrary keys
    // off the wire would let a client mint permissions for binaries no prompt
    // ever showed a human.
    tools::PermissionResponse out;
    out.decision = answer->decision;
    out.deny_message = answer->deny_message;
    out.stop_turn = answer->stop_turn;
    // Matched against the WIRE spelling (ToProto scrubs a non-UTF-8 key) and
    // granted as the offer's own key, so a path with an invalid byte stays
    // grantable. Each offer is granted at most once however often the client
    // repeats it.
    if (!grantable) {
        if (!answer->granted_keys.empty()) {
            common::DefaultLogger().warn(
                "wire_permission_checker: ignoring {} grant key(s) for an incomplete disclosure",
                answer->granted_keys.size());
        }
        return out;
    }
    for (const auto& key : answer->granted_keys) {
        const auto offer =
            std::find_if(request.disclosure.grants.begin(), request.disclosure.grants.end(),
                         [&key](const tools::GrantOffer& candidate) {
                             return common::ScrubUtf8(candidate.key) == key;
                         });
        if (offer == request.disclosure.grants.end()) {
            common::DefaultLogger().warn("wire_permission_checker: ignoring ungranted key '{}'", key);
        } else if (std::find(out.granted_keys.begin(), out.granted_keys.end(), offer->key) ==
                   out.granted_keys.end()) {
            out.granted_keys.push_back(offer->key);
        }
    }
    return out;
}

}  // namespace minimal::rpc
