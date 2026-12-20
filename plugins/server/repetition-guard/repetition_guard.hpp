#pragma once

// A model stuck in a loop -- "Let me run. Let me issue the call. Let me run."
// for thousands of tokens -- streams until max_tokens and bills every one of
// them. The guard watches one streamed channel (the text, or the thinking)
// and trips once its tail is the same block of bytes repeated past the
// configured thresholds.
//
// Exact repetition only: a loop that varies a word per cycle is not caught,
// and max_tokens still bounds it. That keeps the guard free of false
// positives on prose that merely repeats a phrase.

#include <cstddef>
#include <memory>
#include <optional>
#include <string>
#include <string_view>

#include <nlohmann/json.hpp>

#include "minimal/agent/stream_guard.hpp"
#include "minimal/common/live_value.hpp"

#include "policy.hpp"

namespace minimal::repetition_guard {

struct RepetitionConfig {
    std::size_t min_repeats = kDefaultMinRepeats;
    std::size_t min_bytes = kDefaultMinBytes;
    std::size_t max_period_bytes = kDefaultMaxPeriodBytes;
};

// plugins.d/repetition-guard.json. Throws on a malformed value.
RepetitionConfig ParseRepetitionConfig(const nlohmann::json& config);

// The smallest period p whose repetition covers the tail of `text` past the
// thresholds, or nullopt.
std::optional<std::size_t> RepeatingTailPeriod(std::string_view text,
                                               const RepetitionConfig& config);

// Cuts a tail repeating with `period` down to one cycle, so the stored
// message -- what the model reads back next turn -- does not carry the loop.
void TrimRepeatingTail(std::string& text, std::size_t period);

// One channel of one response.
class RepetitionDetector {
public:
    explicit RepetitionDetector(RepetitionConfig config) : config_(config) {}

    // Appends one delta. Returns the period once the tail repeats past the
    // thresholds, nullopt until then.
    std::optional<std::size_t> Feed(std::string_view delta);

private:
    RepetitionConfig config_;
    // The newest bytes only: enough to hold the longest tripping span.
    std::string tail_;
    std::size_t unchecked_ = 0;
};

// The stream-guard factory: one text and one thinking detector per request,
// with the config current when the request starts.
std::shared_ptr<agent::StreamGuardFactory> MakeRepetitionGuardFactory(
    std::shared_ptr<common::LiveValue<RepetitionConfig>> config);

}  // namespace minimal::repetition_guard
