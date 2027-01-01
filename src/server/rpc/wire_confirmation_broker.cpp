#include "minimal/rpc/wire_confirmation_broker.hpp"

#include <algorithm>
#include <utility>

#include "minimal/common/utf8.hpp"

namespace minimal::rpc {

WireConfirmationBroker::WireConfirmationBroker(std::string session_id,
                                               EventBroadcaster& queue,
                                               PendingRequests& pending,
                                               std::chrono::milliseconds unattended_timeout)
    : prompt_(std::move(session_id), queue, pending, unattended_timeout, "confirm-",
              /*turn_scoped=*/false) {}

commands::ConfirmationResponse WireConfirmationBroker::RequestConfirmation(
    const commands::ConfirmationRequest& request) {
    // No usable answer is "no answer, not a choice" -- the same fail-closed
    // outcome an unoffered option gets below.
    const std::optional<ConfirmationAnswer> confirmation = prompt_.Ask<ConfirmationAnswer>(
        [&request](v1::ServerEvent& event, const std::string& request_id) {
            // Scrubbed like every other wire string: one invalid byte (a
            // project root named in the detail) made the whole event
            // unparsable, the client's stream died, and the worker waited
            // on an answer that could never come.
            auto* wire = event.mutable_confirmation_request();
            wire->set_request_id(request_id);
            wire->set_kind(common::ScrubUtf8(request.kind));
            wire->set_title(common::ScrubUtf8(request.title));
            wire->set_detail(common::ScrubUtf8(request.detail));
            for (const auto& option : request.options) wire->add_options(common::ScrubUtf8(option));
            wire->set_command_request_id(common::ScrubUtf8(request.command_request_id));
            // Only an offered option can be the safe one: a client maps
            // Escape to it, and an answer outside `options` is no answer.
            if (std::find(request.options.begin(), request.options.end(),
                          request.safe_option) != request.options.end()) {
                wire->set_safe_option(common::ScrubUtf8(request.safe_option));
            }
        });
    if (!confirmation) return {};

    // Only an option that was OFFERED counts. A client cannot invent one, for
    // the same reason granted_keys is filtered against what the permission
    // prompt offered: the server decides what the choices were. The client
    // saw each option scrubbed, and the caller gets it back as it offered it.
    // Two options the scrub made one are both the answer, so it is none:
    // guessing could turn the user's pick (or Escape's safe option) into the
    // other.
    const std::string* chosen = nullptr;
    for (const auto& option : request.options) {
        if (confirmation->chosen_option != common::ScrubUtf8(option)) continue;
        if (chosen != nullptr && *chosen != option) return {};
        chosen = &option;
    }
    if (chosen == nullptr) return {};
    return commands::ConfirmationResponse{*chosen};
}

}  // namespace minimal::rpc
