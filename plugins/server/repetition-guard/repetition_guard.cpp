#include "repetition_guard.hpp"

#include <algorithm>
#include <string>
#include <utility>
#include <vector>

#include "minimal/common/config_reader.hpp"
#include "minimal/common/fnv.hpp"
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
            [period = *period](std::string& text) { TrimRepeatingTail(text, period); },
            kRepeatedResponseCode};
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

// Folds `result` into `hash` with the call's spill file name left out: a
// capped result names its spill file after the id (`<id>.result.txt`), which
// no two calls share, so the same output would otherwise never compare
// equal. Only that name: a short id ("1") masked everywhere made different
// results hash the same.
std::uint64_t HashResult(std::string_view result, std::string_view id, std::uint64_t hash) {
    if (id.empty()) return common::Fnv1a64(result, hash);
    const std::string spill = std::string(id) + ".result.txt";
    std::size_t from = 0;
    for (std::size_t at = result.find(spill); at != std::string_view::npos;
         at = result.find(spill, from)) {
        hash = common::Fnv1a64(result.substr(from, at - from), hash);
        from = at + spill.size();
    }
    return common::Fnv1a64(result.substr(from), hash);
}

// The tool names of a round, each once, in call order: what the reason shows.
std::string NamesOf(std::span<const agent::RoundCall> calls) {
    std::vector<std::string_view> names;
    for (const auto& call : calls) {
        if (std::find(names.begin(), names.end(), call.name) == names.end()) {
            names.push_back(call.name);
        }
    }
    std::string out;
    for (const auto name : names) {
        if (!out.empty()) out += ", ";
        out += name;
    }
    return out;
}

class RoundRepetitionGuard final : public agent::RoundGuard {
public:
    explicit RoundRepetitionGuard(const RepetitionConfig& config) : detector_(config) {}

    std::optional<agent::RoundStop> OnRound(std::span<const agent::RoundCall> calls) override {
        const auto rounds = detector_.Feed(calls);
        if (!rounds) return std::nullopt;
        const bool one = calls.size() == 1;
        const char* got =
            AllFailed(calls) ? (one ? "error" : "errors") : (one ? "result" : "results");
        return agent::RoundStop{"the model made the same " + std::string(one ? "call" : "calls") +
                                " (" + NamesOf(calls) + ") " + std::to_string(*rounds) +
                                " rounds in a row and got the same " + got +
                                " each time (plugins.d/repetition-guard.json)",
                                kRepeatedRoundCode};
    }

private:
    RoundRepetitionDetector detector_;
};

class RoundRepetitionGuardFactory final : public agent::RoundGuardFactory {
public:
    explicit RoundRepetitionGuardFactory(
        std::shared_ptr<common::LiveValue<RepetitionConfig>> config)
        : config_(std::move(config)) {}

    std::unique_ptr<agent::RoundGuard> Begin(const agent::RoundGuardTurn&) override {
        return std::make_unique<RoundRepetitionGuard>(*config_->Get());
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
    reader.Describe("min_repeated_rounds",
                    {"Tool rounds in a row making the same calls with the same results before "
                     "the turn is stopped. Applies from the next turn.",
                     config::ApplyPolicy::kLive});
    reader.Describe("min_repeated_failed_rounds",
                    {"The same, for rounds whose every result is an error (the same error each "
                     "time). Applies from the next turn.",
                     config::ApplyPolicy::kLive});
    out.min_repeats = static_cast<std::size_t>(
        reader.Int("min_repeats", static_cast<std::int64_t>(out.min_repeats),
                   static_cast<std::int64_t>(kMinRepeatsFloor),
                   static_cast<std::int64_t>(kMinRepeatsCeiling)));
    out.min_bytes = static_cast<std::size_t>(
        reader.Int("min_bytes", static_cast<std::int64_t>(out.min_bytes),
                   static_cast<std::int64_t>(kMinBytesFloor),
                   static_cast<std::int64_t>(kMinBytesCeiling)));
    out.max_period_bytes = static_cast<std::size_t>(
        reader.Int("max_period_bytes", static_cast<std::int64_t>(out.max_period_bytes), 1,
                   static_cast<std::int64_t>(kMaxPeriodCeiling)));
    out.min_repeated_rounds = static_cast<std::size_t>(
        reader.Int("min_repeated_rounds", static_cast<std::int64_t>(out.min_repeated_rounds),
                   static_cast<std::int64_t>(kMinRepeatsFloor)));
    out.min_repeated_failed_rounds = static_cast<std::size_t>(reader.Int(
        "min_repeated_failed_rounds", static_cast<std::int64_t>(out.min_repeated_failed_rounds),
        static_cast<std::int64_t>(kMinRepeatsFloor)));
    reader.Finish();
    return out;
}

std::optional<std::size_t> RepeatingTailPeriod(std::string_view text,
                                               const RepetitionConfig& config) {
    const std::size_t n = text.size();
    // A span never exceeds the text: shorter than min_bytes, nothing can trip.
    if (n < config.min_bytes) return std::nullopt;
    const std::size_t longest = std::min(config.max_period_bytes, n / config.min_repeats);
    // For each period, how far back from the end every byte equals the one a
    // period earlier: the Z-function of the reversed text (at(k) is its k-th
    // byte), z[p] being that run for period p. Walked afresh per period, a
    // tail of one repeated byte just short of min_bytes cost every period the
    // whole run -- O(longest * n) per check on the streaming path; the Z box
    // [box_from, box_to) reuses earlier runs, so this is O(n + longest).
    const auto at = [&](std::size_t k) { return text[n - 1 - k]; };
    std::vector<std::size_t> z(longest + 1, 0);
    std::size_t box_from = 0;
    std::size_t box_to = 0;
    for (std::size_t period = 1; period <= longest; ++period) {
        std::size_t run = period < box_to ? std::min(box_to - period, z[period - box_from]) : 0;
        while (run + period < n && at(run) == at(run + period)) ++run;
        if (period + run > box_to) {
            box_from = period;
            box_to = period + run;
        }
        z[period] = run;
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

bool AllFailed(std::span<const agent::RoundCall> calls) {
    return !calls.empty() &&
           std::all_of(calls.begin(), calls.end(),
                       [](const agent::RoundCall& call) { return call.is_error; });
}

std::optional<std::size_t> RoundRepetitionDetector::Feed(std::span<const agent::RoundCall> calls) {
    // One hash per call, sorted: parallel calls may come back in any order,
    // and the same set is the same round. Replace, not throw, on invalid
    // UTF-8: a tool input the model wrote is not guaranteed to be clean.
    std::vector<std::uint64_t> hashes;
    hashes.reserve(calls.size());
    for (const auto& call : calls) {
        std::uint64_t hash = common::Fnv1a64(call.name);
        hash = common::Fnv1a64(std::string_view("\0", 1), hash);
        hash = common::Fnv1a64(
            call.input.dump(-1, ' ', false, nlohmann::json::error_handler_t::replace), hash);
        hash = common::Fnv1a64(call.is_error ? std::string_view("\1E", 2)
                                             : std::string_view("\1R", 2),
                               hash);
        hashes.push_back(HashResult(call.result, call.id, hash));
    }
    std::sort(hashes.begin(), hashes.end());
    std::uint64_t round = common::kFnv1a64OffsetBasis;
    for (const std::uint64_t hash : hashes) {
        round = common::Fnv1a64(
            std::string_view(reinterpret_cast<const char*>(&hash), sizeof hash), round);
    }
    run_ = last_ == round ? run_ + 1 : 1;
    last_ = round;
    const std::size_t threshold =
        AllFailed(calls) ? config_.min_repeated_failed_rounds : config_.min_repeated_rounds;
    if (run_ < threshold) return std::nullopt;
    return run_;
}

std::shared_ptr<agent::StreamGuardFactory> MakeRepetitionGuardFactory(
    std::shared_ptr<common::LiveValue<RepetitionConfig>> config) {
    return std::make_shared<RepetitionGuardFactory>(std::move(config));
}

std::shared_ptr<agent::RoundGuardFactory> MakeRoundRepetitionGuardFactory(
    std::shared_ptr<common::LiveValue<RepetitionConfig>> config) {
    return std::make_shared<RoundRepetitionGuardFactory>(std::move(config));
}

}  // namespace minimal::repetition_guard
