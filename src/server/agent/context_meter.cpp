#include "minimal/agent/context_meter.hpp"

#include <algorithm>
#include <exception>
#include <limits>
#include <utility>

#include "minimal/agent/policy.hpp"

namespace minimal::agent {

namespace {

const std::optional<std::string> kNoSystem;

// Counts come from plugins: a wild one must not overflow a sum.
std::int64_t SaturatingAdd(std::int64_t a, std::int64_t b) {
    if (b > 0 && a > std::numeric_limits<std::int64_t>::max() - b) {
        return std::numeric_limits<std::int64_t>::max();
    }
    return a + b;
}

std::string JoinNames(const std::vector<std::string>& names) {
    if (names.empty()) return "none";
    std::string out;
    for (const auto& name : names) {
        if (!out.empty()) out += ", ";
        out += name;
    }
    return out;
}

}  // namespace

ContextMeter::ContextMeter(CountedModel model, const LoopConfig& config,
                           const SessionContext& session, const WorkingHistory& working,
                           std::function<bool()> is_cancelled, Clock clock)
    : backend_(&model.backend),
      connection_(&model.connection),
      parameters_(&model.parameters),
      token_counter_(&model.token_counter),
      config_(config),
      session_(session),
      working_(working),
      is_cancelled_(std::move(is_cancelled)),
      clock_(std::move(clock)) {}

std::chrono::steady_clock::time_point ContextMeter::Now() const {
    return clock_ ? clock_() : std::chrono::steady_clock::now();
}

bool ContextMeter::Cancelled() const { return is_cancelled_ && is_cancelled_(); }

std::vector<ContextMeter::Link> ContextMeter::Chain() const {
    // The model's own counter first, then the default. A model naming ""
    // counts nothing: it opted out, and the default is not its fallback.
    std::vector<std::string> names;
    if (token_counter_->has_value()) {
        if (!(*token_counter_)->empty()) names.push_back(**token_counter_);
    }
    if (!token_counter_->has_value() || !(*token_counter_)->empty()) {
        if (!config_.token_counter.empty() &&
            std::find(names.begin(), names.end(), config_.token_counter) == names.end()) {
            names.push_back(config_.token_counter);
        }
    }
    std::vector<Link> chain;
    if (config_.token_counters == nullptr) return chain;
    for (auto& name : names) {
        auto counter = config_.token_counters->Find(name);
        if (counter == nullptr) {
            // The startup check names it too; this says what the session
            // does about it, once.
            if (missing_warned_.insert(name).second) {
                session_.logger.warn(
                    "session {}: token counter '{}' is not registered (loaded: {}); counting "
                    "without it",
                    session_.session_id, name, JoinNames(config_.token_counters->kinds()));
            }
            continue;
        }
        chain.push_back(Link{std::move(name), std::move(counter)});
    }
    return chain;
}

std::string ContextMeter::ModelKey() const {
    return *backend_ + "\n" + connection_->base_url + "\n" + connection_->model_name;
}

std::optional<std::int64_t> ContextMeter::Ask(const Link& link,
                                              const std::optional<std::string>& system,
                                              std::span<const llm::ToolDefinition> tools,
                                              std::span<const llm::Message> messages) const {
    CounterState& state = states_[link.name];
    const auto now = Now();
    if (now < state.skip_until) return std::nullopt;
    const auto deadline = now + kTokenCountBudget;
    const llm::TokenCountInput input{
        *backend_,
        *connection_,
        *parameters_,
        system,
        tools,
        messages,
        [this, deadline] { return Cancelled() || Now() >= deadline; },
        deadline,
    };
    std::optional<std::int64_t> count;
    std::string failure;
    try {
        count = link.counter->Count(input);
        if (Now() >= deadline) {
            failure = "took longer than " + std::to_string(kTokenCountBudget.count()) + " ms";
        } else if (count && *count < 0) {
            failure = "returned a negative count";
        }
    } catch (const std::exception& error) {
        failure = error.what();
    } catch (...) {
        failure = "a non-standard exception";
    }
    if (failure.empty()) {
        // "Cannot count this" is neither: the streak stands.
        if (count) state.failures = 0;
        return count;
    }
    // A cancel ends the count without saying anything about the counter.
    if (!Cancelled()) Failed(link, state, failure);
    return std::nullopt;
}

void ContextMeter::Failed(const Link& link, CounterState& state, const std::string& reason) const {
    if (!state.warned) {
        state.warned = true;
        session_.logger.warn(
            "session {}: token counter '{}' failed: {}; counting with the next one (said once "
            "per session)",
            session_.session_id, link.name, reason);
    }
    if (++state.failures >= kTokenCountFailureLimit) {
        state.failures = 0;
        state.skip_until = Now() + kTokenCountBackoff;
    }
}

bool ContextMeter::Available(const Link& link) const {
    const auto it = states_.find(link.name);
    return it == states_.end() || Now() >= it->second.skip_until;
}

std::optional<std::int64_t> ContextMeter::HistoryBy(const Link& link) const {
    if (link.counter->Basis() != llm::CountBasis::Additive || !Available(link)) return std::nullopt;
    const auto& messages = working_.messages();
    const std::string model = ModelKey();
    HistoryCache& cache = history_[link.name];
    if (cache.model != model || cache.generation != working_.generation() ||
        cache.counts.size() > messages.size()) {
        cache = HistoryCache{model, working_.generation(), {}, 0};
    }
    while (cache.counts.size() < messages.size()) {
        const auto one = Ask(link, kNoSystem, {}, std::span(&messages[cache.counts.size()], 1));
        // What it counted so far stays: the next call resumes there.
        if (!one) return std::nullopt;
        cache.counts.push_back(*one);
        cache.sum = SaturatingAdd(cache.sum, *one);
    }
    history_by_ = link.name;
    return cache.sum;
}

std::optional<std::int64_t> ContextMeter::FixedBy(const Link& link, const FixedPart& fixed) const {
    if (link.counter->Basis() != llm::CountBasis::Additive || !Available(link)) return std::nullopt;
    const std::string model = ModelKey();
    const auto it = fixed_.find(link.name);
    if (it != fixed_.end() && it->second.model == model && it->second.version == fixed.version) {
        return it->second.value;
    }
    const auto count = Ask(link, fixed.system, fixed.tools, {});
    if (count) fixed_[link.name] = FixedCache{model, fixed.version, *count};
    return count;
}

std::optional<std::int64_t> ContextMeter::HistoryTokens() const {
    for (const Link& link : Chain()) {
        if (const auto count = HistoryBy(link)) return count;
    }
    return std::nullopt;
}

std::optional<std::int64_t> ContextMeter::FixedTokens(const FixedPart& fixed) const {
    for (const Link& link : Chain()) {
        if (const auto count = FixedBy(link, fixed)) return count;
    }
    return std::nullopt;
}

std::optional<std::int64_t> ContextMeter::MessageTokens(std::size_t index) const {
    if (!HistoryTokens()) return std::nullopt;
    const auto& counts = history_.at(history_by_).counts;
    if (index >= counts.size()) return std::nullopt;
    return counts[index];
}

std::optional<std::int64_t> ContextMeter::CountMessages(
    std::span<const llm::Message> messages) const {
    for (const Link& link : Chain()) {
        if (link.counter->Basis() != llm::CountBasis::Additive || !Available(link)) continue;
        if (const auto count = Ask(link, kNoSystem, {}, messages)) return count;
    }
    return std::nullopt;
}

ContextMeter::Sent ContextMeter::Snapshot(const FixedPart& fixed) const {
    Sent sent;
    sent.messages = working_.messages().size();
    sent.generation = working_.generation();
    sent.model = ModelKey();
    sent.fixed_version = fixed.version;
    for (const Link& link : Chain()) {
        if (const auto count = FixedBy(link, fixed)) {
            sent.fixed_by = link.name;
            sent.fixed_tokens = count;
            break;
        }
    }
    return sent;
}

void ContextMeter::Anchor(const Sent& sent, std::int64_t context) {
    if (context <= 0) return;
    anchor_ = AnchorState{sent, context};
    // A whole count of the very request reported is superseded by the
    // report.
    if (whole_.valid && whole_.generation == sent.generation && whole_.size == sent.messages) {
        whole_.valid = false;
    }
}

bool ContextMeter::Anchored() const {
    // A rewrite (fold, elision, rewind) or another model makes the report
    // describe something else.
    return anchor_ && anchor_->sent.generation == working_.generation() &&
           anchor_->sent.model == ModelKey() &&
           anchor_->sent.messages <= working_.messages().size();
}

bool ContextMeter::Calibrate(const std::vector<Link>& chain, const FixedPart& fixed,
                             Calibrated& out) const {
    if (!Anchored()) return false;
    const Sent& sent = anchor_->sent;
    for (const Link& link : chain) {
        if (link.counter->Basis() != llm::CountBasis::Additive) continue;
        // The fixed part's change since the report, by the counter that
        // counted it then: 0 when it is the same content.
        std::int64_t fixed_change = 0;
        if (fixed.version != sent.fixed_version) {
            if (link.name != sent.fixed_by || !sent.fixed_tokens) continue;
            const auto now = FixedBy(link, fixed);
            if (!now) continue;
            fixed_change = *now - *sent.fixed_tokens;
        }
        if (!HistoryBy(link)) continue;
        const auto& counts = history_.at(link.name).counts;
        std::int64_t delta = 0;
        for (std::size_t i = sent.messages; i < counts.size(); ++i) {
            delta = SaturatingAdd(delta, counts[i]);
        }
        const std::int64_t tokens =
            std::max<std::int64_t>(SaturatingAdd(SaturatingAdd(anchor_->context, delta),
                                                 fixed_change),
                                   0);
        out = Calibrated{tokens, delta};
        return true;
    }
    return false;
}

ContextMeter::Measured ContextMeter::Measure(
    const FixedPart& fixed, std::optional<std::int64_t> limit) const {
    return MeasureWith(fixed, limit, /*anchored=*/true);
}

ContextMeter::Measured ContextMeter::MeasureWith(
    const FixedPart& fixed, std::optional<std::int64_t> limit, bool anchored) const {
    const std::string model = ModelKey();
    const auto chain = Chain();
    Calibrated calibration;
    const bool calibrated = anchored && Calibrate(chain, fixed, calibration);
    for (const Link& link : chain) {
        if (link.counter->Basis() == llm::CountBasis::WholeRequest) {
            const auto& messages = working_.messages();
            // Exact for this very working set: it stands over the anchored
            // figure until the set changes.
            if (whole_.valid && whole_.counter == link.name && whole_.model == model &&
                whole_.generation == working_.generation() && whole_.size == messages.size() &&
                whole_.version == fixed.version) {
                return Measured{whole_.value, true, false};
            }
            // Calibrated, and clear of the decision by twice what it guessed:
            // the guess stands, and the call is saved.
            const bool near = !calibrated || (limit && SaturatingAdd(calibration.tokens,
                                                                     calibration.delta) >= *limit);
            if (!near) continue;
            if (const auto count = Ask(link, fixed.system, fixed.tools, messages)) {
                whole_ = WholeCache{true,     link.name,       model, working_.generation(),
                                    messages.size(), fixed.version, *count};
                return Measured{*count, true, false};
            }
            continue;
        }
        if (calibrated) return Measured{calibration.tokens, true, true};
        // Both halves by the same counter: two tokenizers do not add up.
        const auto fixed_tokens = FixedBy(link, fixed);
        const auto history_tokens = fixed_tokens ? HistoryBy(link) : std::nullopt;
        if (fixed_tokens && history_tokens) {
            return Measured{SaturatingAdd(*fixed_tokens, *history_tokens), true, false};
        }
    }
    if (calibrated) return Measured{calibration.tokens, true, true};
    return Measured{};
}

std::optional<std::int64_t> ContextMeter::RequestTokens(const FixedPart& fixed,
                                                        std::optional<std::int64_t> limit) const {
    const Measured measured = Measure(fixed, limit);
    if (!measured.known) return std::nullopt;
    return measured.tokens;
}

std::optional<std::int64_t> ContextMeter::CountWhole(const FixedPart& fixed) const {
    const Measured measured = MeasureWith(fixed, std::nullopt, /*anchored=*/false);
    if (!measured.known) return std::nullopt;
    return measured.tokens;
}

}  // namespace minimal::agent
