#pragma once

// Holds a security or ask modal back while the user is typing. Modals take
// every key the moment they show, so a request that arrived mid-sentence used
// to catch the rest of it: words vanished, and a space or a digit answered a
// prompt nobody had read. The modal waits until the keys stop for
// kModalRevealSettle; once shown it stays shown (typing into it is answering).

#include <chrono>
#include <optional>
#include <string>

#include "minimal/client/ui_policy.hpp"

namespace minimal::client {

class ModalRevealGate {
public:
    using Clock = std::chrono::steady_clock;

    void NoteKeystroke(Clock::time_point at) { last_key_ = at; }
    std::optional<Clock::time_point> last_key() const { return last_key_; }

    // Empty: show the modal for `request_id` now, recorded in `revealed_for`
    // so later keys keep it shown. Otherwise when to ask again. `request_id`
    // is never empty: "" is what `revealed_for` starts as, so it would count
    // as shown already (every caller passes a prefixed key).
    std::optional<Clock::time_point> HoldUntil(std::string& revealed_for,
                                               const std::string& request_id,
                                               Clock::time_point now) const {
        if (revealed_for == request_id) return std::nullopt;
        if (last_key_.has_value()) {
            const auto settled_at = *last_key_ + kModalRevealSettle;
            if (now < settled_at) return settled_at;
        }
        revealed_for = request_id;
        return std::nullopt;
    }

private:
    // None: nobody typed, nothing held. Not the clock's epoch -- steady_clock's
    // is unspecified, and a process started near it held the first modal.
    std::optional<Clock::time_point> last_key_;
};

}  // namespace minimal::client
