#pragma once

// THE TYPING GUARD, shared by the three prompts: a prompt takes the keys the
// moment it shows, so one that appears mid-sentence would take the rest of
// the sentence -- and a digit in it would answer a question nobody read. A
// prompt is ARMED (its keys answer) from the moment it appears, unless a key
// was pressed within the quiet window before that: then every key counts as
// typing -- swallowed, answering nothing -- until the keys stop for the
// window, when it arms by itself. A key that is none of the prompt's own (a
// letter, a space between words, a Backspace) is typing too, armed or not,
// and the window starts again. An arrow, Tab or a click in the modal arms it
// at once; Escape always answers (each modal's own rule).

#include <chrono>
#include <functional>
#include <memory>
#include <optional>

#include <nlohmann/json.hpp>

#include "policy.hpp"

namespace minimal::client::consent_prompts {

using KeyClock = std::chrono::steady_clock;

// Where the guard reads its time from: the host's clock and last key in the
// TUI, a fake one in tests.
struct KeyTiming {
    // The quiet window; 0 arms every prompt at once (no guard).
    std::chrono::milliseconds quiet = kDefaultTypingGuard;
    std::function<KeyClock::time_point()> now = [] { return KeyClock::now(); };
    // The last key the TUI took, wherever it went (HostUi::LastKeyAt): the
    // ones typed into the prompt editor before the prompt appeared. Null:
    // none known.
    std::function<std::optional<KeyClock::time_point>()> last_key;
    // A frame no later than this (HostUi::RequestRedrawAfter): the footer
    // says "typing went here" until the prompt arms itself. Null: none.
    std::function<void(std::chrono::milliseconds)> redraw_after;
};

// The plugin's own config (client-plugins.d/consent-prompts.json). Throws
// on an unknown key or a value out of range, naming it.
struct ConsentConfig {
    std::chrono::milliseconds typing_guard = kDefaultTypingGuard;
};
ConsentConfig ParseConsentConfig(const nlohmann::json& config);

// One prompt's guard. UI thread, like every key and frame it sees.
class TypingGuard {
public:
    // Null `timing`: no guard -- every key the prompt's own, at once.
    explicit TypingGuard(std::shared_ptr<const KeyTiming> timing);

    // A frame, or a wake-up with no key in it: folds in the host's last key
    // (keys that went elsewhere while the prompt was not up), arms the
    // prompt if the keys have stopped long enough, and books the frame that
    // shows it arming by itself. Never on a key event: by then the host has
    // noted that key, and it would count as the one before it.
    void Sync();
    // A deliberate touch -- a click in the modal, an arrow, Tab: armed now.
    void Arm();
    // A key arrived. `own`: one of the prompt's keys. True: act on it. False:
    // it is typing -- take it and answer nothing (a key that is not the
    // prompt's disarms it, and the window starts again from this key).
    bool Key(bool own);
    // Restores a replaced prompt's state: it was still typing there.
    void CarryTyping();

    bool armed() const { return armed_; }
    // A key went here as typing and the prompt has not armed since: what the
    // footer says instead of the hints.
    bool typing() const { return typing_; }

private:
    void Settle(KeyClock::time_point now);

    std::shared_ptr<const KeyTiming> timing_;
    std::optional<KeyClock::time_point> last_key_;
    bool armed_ = false;
    bool typing_ = false;
};

}  // namespace minimal::client::consent_prompts
