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
//
// The same model can loop in its tool calls instead -- one short response
// after another, each making the same call and getting the same result, a
// full provider request billed per round. A round guard watches that: it
// trips once the same calls have returned the same results for enough rounds
// in a row. Fewer when every result is an error: a call that keeps failing
// the same way is not converging on anything.

#include <cstddef>
#include <cstdint>
#include <memory>
#include <optional>
#include <span>
#include <string>
#include <string_view>

#include <nlohmann/json.hpp>

#include "minimal/agent/round_guard.hpp"
#include "minimal/agent/stream_guard.hpp"
#include "minimal/common/live_value.hpp"

#include "policy.hpp"

namespace minimal::repetition_guard {

// The stop codes (agent::StreamStop/RoundStop::code; stable, a contract
// scripts match on): the stream guard cut a response repeating one block,
// the round guard stopped rounds repeating the same calls and results.
inline constexpr char kRepeatedResponseCode[] = "repeated_response";
inline constexpr char kRepeatedRoundCode[] = "repeated_round";

struct RepetitionConfig {
    std::size_t min_repeats = kDefaultMinRepeats;
    std::size_t min_bytes = kDefaultMinBytes;
    std::size_t max_period_bytes = kDefaultMaxPeriodBytes;
    std::size_t min_repeated_rounds = kDefaultMinRepeatedRounds;
    std::size_t min_repeated_failed_rounds = kDefaultMinRepeatedFailedRounds;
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

// A round whose every result is an error; an empty round is not.
bool AllFailed(std::span<const agent::RoundCall> calls);

// One turn's tool rounds.
class RoundRepetitionDetector {
public:
    explicit RoundRepetitionDetector(RepetitionConfig config) : config_(config) {}

    // Feeds one round. Returns how many rounds in a row it has repeated once
    // that passes the thresholds, nullopt until then.
    std::optional<std::size_t> Feed(std::span<const agent::RoundCall> calls);

private:
    RepetitionConfig config_;
    // The previous round, as a fingerprint of its calls and results.
    std::optional<std::uint64_t> last_;
    std::size_t run_ = 0;
};

// The round-guard factory: one detector per turn, with the config current
// when the turn starts.
std::shared_ptr<agent::RoundGuardFactory> MakeRoundRepetitionGuardFactory(
    std::shared_ptr<common::LiveValue<RepetitionConfig>> config);

}  // namespace minimal::repetition_guard
