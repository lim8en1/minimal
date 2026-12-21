#include "repetition_guard.hpp"

#include <algorithm>
#include <utility>

#include "minimal/common/config_reader.hpp"
#include "minimal/common/plugin_config_label.hpp"

namespace minimal::repetition_guard {

namespace {

// The bytes a tripping tail can span: the longest period, repeated enough.
std::size_t WindowBytes(const RepetitionConfig& config) {
    return std::max(config.min_bytes, config.max_period_bytes * config.min_repeats);
}

class RepetitionGuard final : public agent::StreamGuard {
public:
    explicit RepetitionGuard(const RepetitionConfig& config) : text_(config), thinking_(config) {}

    std::optional<agent::StreamStop> OnDelta(agent::StreamChannel channel,
                                             std::string_view delta) override {
        auto& detector = channel == agent::StreamChannel::kText ? text_ : thinking_;
        const auto period = detector.Feed(delta);
        if (!period) return std::nullopt;
        return agent::StreamStop{
            "the model was repeating the same " + std::to_string(*period) + "-byte block of " +
                (channel == agent::StreamChannel::kText ? "text" : "thinking") +
                " over and over (plugins.d/repetition-guard.json)",
            [period = *period](std::string& text) { TrimRepeatingTail(text, period); }};
    }

private:
    // Separate: text and thinking interleave per block. Each channel's own
    // blocks run together, though the trim edits only the newest (README).
    RepetitionDetector text_;
    RepetitionDetector thinking_;
};

class RepetitionGuardFactory final : public agent::StreamGuardFactory {
public:
    explicit RepetitionGuardFactory(std::shared_ptr<common::LiveValue<RepetitionConfig>> config)
        : config_(std::move(config)) {}

    std::unique_ptr<agent::StreamGuard> Begin(const agent::StreamGuardRequest&) override {
        return std::make_unique<RepetitionGuard>(*config_->Get());
    }

private:
    std::shared_ptr<common::LiveValue<RepetitionConfig>> config_;
};

}  // namespace

RepetitionConfig ParseRepetitionConfig(const nlohmann::json& config) {
    RepetitionConfig out;
    config::Reader reader(config, common::PluginConfigLabel(common::kPluginConfigDirName,
                                                            "repetition-guard"));
    // All live: each new response reads the current values.
    reader.Describe("min_repeats", {"Cycles of one block before the response is cut off.",
                                    config::ApplyPolicy::kLive});
    reader.Describe("min_bytes", {"Bytes the repetition must cover before the response is cut "
                                  "off, however many cycles.",
                                  config::ApplyPolicy::kLive});
    reader.Describe("max_period_bytes", {"The longest repeated block looked for.",
                                         config::ApplyPolicy::kLive});
    out.min_repeats = static_cast<std::size_t>(
        reader.Int("min_repeats", static_cast<std::int64_t>(out.min_repeats),
                   static_cast<std::int64_t>(kMinRepeatsFloor),
                   static_cast<std::int64_t>(kMinRepeatsCeiling)));
    out.min_bytes = static_cast<std::size_t>(
        reader.Int("min_bytes", static_cast<std::int64_t>(out.min_bytes), 1,
                   static_cast<std::int64_t>(kMinBytesCeiling)));
    out.max_period_bytes = static_cast<std::size_t>(
        reader.Int("max_period_bytes", static_cast<std::int64_t>(out.max_period_bytes), 1,
                   static_cast<std::int64_t>(kMaxPeriodCeiling)));
    reader.Finish();
    return out;
}

std::optional<std::size_t> RepeatingTailPeriod(std::string_view text,
                                               const RepetitionConfig& config) {
    const std::size_t n = text.size();
    const std::size_t longest = std::min(config.max_period_bytes, n / config.min_repeats);
    for (std::size_t period = 1; period <= longest; ++period) {
        // How far back from the end every byte equals the one a period
        // earlier. Ordinary text breaks this within a byte or two, so the walk
        // costs little except on the repetition it is looking for.
        std::size_t run = 0;
        while (run + period < n && text[n - 1 - run] == text[n - 1 - run - period]) ++run;
        const std::size_t span = run + period;
        if (span >= period * config.min_repeats && span >= config.min_bytes) return period;
    }
    return std::nullopt;
}

std::optional<std::size_t> RepetitionDetector::Feed(std::string_view delta) {
    tail_.append(delta);
    unchecked_ += delta.size();
    if (unchecked_ < kCheckStrideBytes) return std::nullopt;
    unchecked_ = 0;
    // Trimmed in bulk, not per delta: an erase from the front moves the rest.
    const std::size_t window = WindowBytes(config_);
    if (tail_.size() > 2 * window) tail_.erase(0, tail_.size() - window);
    return RepeatingTailPeriod(tail_, config_);
}

void TrimRepeatingTail(std::string& text, std::size_t period) {
    if (period == 0) return;
    while (text.size() >= 2 * period &&
           text.compare(text.size() - period, period, text, text.size() - 2 * period, period) ==
               0) {
        text.resize(text.size() - period);
    }
}

std::shared_ptr<agent::StreamGuardFactory> MakeRepetitionGuardFactory(
    std::shared_ptr<common::LiveValue<RepetitionConfig>> config) {
    return std::make_shared<RepetitionGuardFactory>(std::move(config));
}

}  // namespace minimal::repetition_guard
