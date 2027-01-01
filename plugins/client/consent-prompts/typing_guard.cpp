#include "typing_guard.hpp"

#include <utility>

#include "minimal/common/config_reader.hpp"
#include "minimal/common/plugin_config_label.hpp"

namespace minimal::client::consent_prompts {

ConsentConfig ParseConsentConfig(const nlohmann::json& config) {
    ConsentConfig out;
    config::Reader reader(config, common::PluginConfigLabel(common::kClientPluginConfigDirName,
                                                            "consent-prompts"));
    out.typing_guard = std::chrono::milliseconds(reader.Int(
        "typing_guard_ms", kDefaultTypingGuard.count(), 0, kMaxTypingGuard.count()));
    reader.Finish();
    return out;
}

TypingGuard::TypingGuard(std::shared_ptr<const KeyTiming> timing) : timing_(std::move(timing)) {
    // What the host knows now: a prompt that is up at once (the user was
    // not typing) may see a key before its first frame.
    if (timing_ != nullptr && timing_->last_key) last_key_ = timing_->last_key();
}

void TypingGuard::Settle(KeyClock::time_point now) {
    if (armed_) return;
    const std::optional<KeyClock::time_point> last = last_key_;
    if (timing_ == nullptr || timing_->quiet.count() <= 0 || !last.has_value() ||
        now - *last >= timing_->quiet) {
        armed_ = true;
        typing_ = false;
    }
}

void TypingGuard::Sync() {
    if (timing_ == nullptr) {
        Settle({});
        return;
    }
    if (timing_->last_key) {
        const std::optional<KeyClock::time_point> host = timing_->last_key();
        if (host.has_value() && (!last_key_.has_value() || *host > *last_key_)) last_key_ = host;
    }
    const KeyClock::time_point now = timing_->now();
    Settle(now);
    // Only a footer to change: with nothing taken as typing yet, the prompt
    // looks the same armed or not, and its next key settles it anyway.
    if (armed_ || !typing_ || !timing_->redraw_after || !last_key_.has_value()) return;
    timing_->redraw_after(
        std::chrono::ceil<std::chrono::milliseconds>(*last_key_ + timing_->quiet - now));
}

void TypingGuard::Arm() {
    armed_ = true;
    typing_ = false;
}

bool TypingGuard::Key(bool own) {
    const KeyClock::time_point now = timing_ != nullptr ? timing_->now() : KeyClock::time_point{};
    Settle(now);
    if (timing_ != nullptr) last_key_ = now;
    if (own && armed_) return true;
    armed_ = false;
    typing_ = true;
    return false;
}

void TypingGuard::CarryTyping() {
    armed_ = false;
    typing_ = true;
}

}  // namespace minimal::client::consent_prompts
