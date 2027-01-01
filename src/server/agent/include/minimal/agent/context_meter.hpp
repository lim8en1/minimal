#pragma once

// How big the loop's context is, in tokens, between the backend's reports:
// the one place core asks the token counters (llm/token_counter.hpp). The
// compaction trigger, the output-cap clamp, the room a tool round may fill,
// the round gates' figure and the status figures all read it.
//
// The counters are config's: the model's providers.json "token_counter",
// then settings.json tokens.counter, then nothing. A counter that cannot
// count (nullopt), throws or overruns kTokenCountBudget hands the count to
// the next one; failing kTokenCountFailureLimit times in a row, it is skipped
// for kTokenCountBackoff. With no counter left a figure is unknown (nullopt),
// and each consumer falls back to what the backend reported.
//
// An additive counter counts each message once: the per-message counts are
// cached and extended over appends, and start over when the working set is
// rewritten (WorkingHistory::generation) or the model changes. A
// whole-request count is cached for the working set, model and fixed part it
// was taken over, so the figures one round reads share one count.
//
// Calibrated against the backend: each reported usage anchors the figure
// (Anchor), and until the working set is rewritten or the model changes the
// next request is the report plus a count of what was added since -- the
// messages after those the request carried, and any change to the fixed
// part -- so a counter's error stays in the delta, never in the whole. A
// whole-request counter is asked only without an anchor, when no additive
// counter can count the delta, or when the anchored figure plus its delta
// again reaches the caller's limit: near a decision, the exact count. A
// caller that passes no limit never has it asked under an anchor
// (RequestBuilder passes the window then).
//
// Worker-thread only, like the loop that owns it.

#include <chrono>
#include <cstddef>
#include <cstdint>
#include <functional>
#include <map>
#include <memory>
#include <optional>
#include <set>
#include <span>
#include <string>
#include <vector>

#include "minimal/agent/loop_types.hpp"
#include "minimal/agent/working_history.hpp"
#include "minimal/llm/message.hpp"
#include "minimal/llm/provider_config.hpp"
#include "minimal/llm/token_counter.hpp"

namespace minimal::agent {

// The model a meter counts for, by reference to fields its owner updates in
// place (a preset's, which /model and /agent reassign), so the meter always
// counts for the model in use.
struct CountedModel {
    const std::string& backend;
    const llm::ProviderConfig& connection;
    const nlohmann::json& parameters;
    const std::optional<std::string>& token_counter;
};

// The part of a request no compaction removes: the system prompt and the
// tools. `version` names this content (RequestBuilder's cache version): a
// count of it is kept until the version moves.
struct FixedPart {
    const std::optional<std::string>& system;
    const std::vector<llm::ToolDefinition>& tools;
    std::uint64_t version = 0;
};

class ContextMeter {
public:
    using Clock = std::function<std::chrono::steady_clock::time_point()>;

    ContextMeter(CountedModel model, const LoopConfig& config, const SessionContext& session,
                 const WorkingHistory& working, std::function<bool()> is_cancelled,
                 Clock clock = {});

    // What a request carried, taken as it is sent: the report for it anchors
    // the figure. The caller takes one only for the builder's own request (a
    // round offering fewer tools is not: its report would not describe the
    // next one).
    struct Sent {
        std::size_t messages = 0;
        std::uint64_t generation = 0;
        std::string model;
        std::uint64_t fixed_version = 0;
        // The fixed part by the first additive counter, when one counted it.
        std::string fixed_by;
        std::optional<std::int64_t> fixed_tokens;
    };
    Sent Snapshot(const FixedPart& fixed) const;
    // The backend reported `context` tokens (request_context_tokens: input
    // and cache, no output) for the request `sent` describes.
    void Anchor(const Sent& sent, std::int64_t context);
    // True while the last anchor still describes this working set and model.
    bool Anchored() const;
    // The provider refused a request the anchored figure had sized: the
    // anchor goes, and the request is counted whole again.
    void DropAnchor() { anchor_.reset(); }

    // A figure for the whole request (`known`: there is one), and whether it
    // is the anchored one (the last report plus a count of what was added
    // since) rather than a count of the whole. Flags, not an optional: GCC 13
    // at -O2 takes an optional of a small struct for maybe-uninitialized.
    struct Measured {
        std::int64_t tokens = 0;
        bool known = false;
        bool calibrated = false;
    };
    Measured Measure(const FixedPart& fixed,
                     std::optional<std::int64_t> limit = std::nullopt) const;
    // The whole request counted whole, the anchor left out: for two figures
    // that must compare across a rewrite (a compaction's before and after).
    std::optional<std::int64_t> CountWhole(const FixedPart& fixed) const;

    // The whole request: the fixed part and every message of the working set.
    // `limit`: the figure a decision compares against (the compaction
    // trigger, the window); a whole-request counter is asked when the
    // anchored figure comes near it. Measure's tokens.
    std::optional<std::int64_t> RequestTokens(const FixedPart& fixed,
                                              std::optional<std::int64_t> limit = std::nullopt) const;
    // The fixed part alone, by an additive counter.
    std::optional<std::int64_t> FixedTokens(const FixedPart& fixed) const;
    // Every message of the working set, by an additive counter.
    std::optional<std::int64_t> HistoryTokens() const;
    // The counter that answered the last HistoryTokens(): two readings are
    // comparable only when it is the same.
    const std::string& HistoryCounter() const { return history_by_; }
    // The working set's message at `index`, by an additive counter.
    std::optional<std::int64_t> MessageTokens(std::size_t index) const;
    // Messages outside the working set (a round's assistant message before
    // it is committed), by an additive counter.
    std::optional<std::int64_t> CountMessages(std::span<const llm::Message> messages) const;

    // True when this meter can count at all: some counter in its chain is
    // registered. False is the "unknown" state every consumer handles.
    bool HasCounter() const { return !Chain().empty(); }

private:
    struct Link {
        std::string name;
        std::shared_ptr<llm::TokenCounter> counter;
    };
    struct CounterState {
        int failures = 0;  // in a row
        bool warned = false;
        std::chrono::steady_clock::time_point skip_until{};
    };
    // The per-message counts of the working set by one additive counter,
    // kept per counter: one that cannot count a message keeps what it
    // counted, and the next one its own, so neither starts over each call.
    struct HistoryCache {
        std::string model;
        std::uint64_t generation = 0;
        std::vector<std::int64_t> counts;
        std::int64_t sum = 0;
    };
    struct FixedCache {
        std::string model;
        std::uint64_t version = 0;
        std::int64_t value = 0;
    };
    struct WholeCache {
        bool valid = false;
        std::string counter;
        std::string model;
        std::uint64_t generation = 0;
        std::size_t size = 0;
        std::uint64_t version = 0;
        std::int64_t value = 0;
    };

    std::chrono::steady_clock::time_point Now() const;
    bool Cancelled() const;
    // The counters to ask, in order; unregistered names are warned once and
    // left out.
    std::vector<Link> Chain() const;
    // What a cached count is tied to besides the content: the model.
    std::string ModelKey() const;
    // One count through `link`, with the budget, the failure log and the
    // backoff applied. nullopt for "cannot", a failure, or a skipped counter.
    std::optional<std::int64_t> Ask(const Link& link, const std::optional<std::string>& system,
                                     std::span<const llm::ToolDefinition> tools,
                                     std::span<const llm::Message> messages) const;
    // False while `link` is backed off: not asked, and its caches untouched.
    bool Available(const Link& link) const;
    void Failed(const Link& link, CounterState& state, const std::string& reason) const;
    // Through one additive counter, so a sum never mixes two tokenizers.
    std::optional<std::int64_t> HistoryBy(const Link& link) const;
    std::optional<std::int64_t> FixedBy(const Link& link, const FixedPart& fixed) const;
    // The anchored figure and the delta it added, by an additive counter;
    // nullopt without a valid anchor or a counter to count the delta.
    struct Calibrated {
        std::int64_t tokens = 0;
        std::int64_t delta = 0;
    };
    // False when nothing anchors the figure, or no additive counter can
    // count the delta. An out-parameter, not an optional (Measured says
    // why).
    bool Calibrate(const std::vector<Link>& chain, const FixedPart& fixed,
                   Calibrated& out) const;
    // Measure, with the anchor left out when `anchored` is false.
    Measured MeasureWith(const FixedPart& fixed, std::optional<std::int64_t> limit,
                                        bool anchored) const;

    const std::string* backend_;
    const llm::ProviderConfig* connection_;
    const nlohmann::json* parameters_;
    const std::optional<std::string>* token_counter_;
    const LoopConfig& config_;
    const SessionContext& session_;
    const WorkingHistory& working_;
    std::function<bool()> is_cancelled_;
    Clock clock_;

    mutable std::map<std::string, CounterState, std::less<>> states_;
    mutable std::set<std::string, std::less<>> missing_warned_;
    mutable std::map<std::string, HistoryCache, std::less<>> history_;
    mutable std::map<std::string, FixedCache, std::less<>> fixed_;
    // The counter whose cache the last complete HistoryTokens() read.
    mutable std::string history_by_;
    mutable WholeCache whole_;

    struct AnchorState {
        Sent sent;
        std::int64_t context = 0;
    };
    std::optional<AnchorState> anchor_;
};

}  // namespace minimal::agent
