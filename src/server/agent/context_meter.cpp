#include "minimal/agent/context_meter.hpp"

#include <algorithm>
#include <exception>
#include <utility>

#include "minimal/agent/policy.hpp"

namespace minimal::agent {

namespace {

const std::optional<std::string> kNoSystem;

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
        state.failures = 0;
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

std::optional<std::int64_t> ContextMeter::HistoryWith(const std::vector<Link>& chain) const {
    const auto& messages = working_.messages();
    const std::string model = ModelKey();
    for (const Link& link : chain) {
        if (link.counter->Basis() != llm::CountBasis::Additive) continue;
        if (!history_.valid || history_.counter != link.name || history_.model != model ||
            history_.generation != working_.generation() ||
            history_.counts.size() > messages.size()) {
            history_ = HistoryCache{true, link.name, model, working_.generation(), {}, 0};
        }
        bool complete = true;
        while (history_.counts.size() < messages.size()) {
            const auto one =
                Ask(link, kNoSystem, {}, std::span(&messages[history_.counts.size()], 1));
            if (!one) {
                complete = false;
                break;
            }
            history_.counts.push_back(*one);
            history_.sum += *one;
        }
        if (complete) return history_.sum;
        // Counts from two counters do not add up: the next one starts over.
        history_.valid = false;
    }
    return std::nullopt;
}

std::optional<std::int64_t> ContextMeter::FixedWith(const std::vector<Link>& chain,
                                                    const FixedPart& fixed) const {
    const std::string model = ModelKey();
    for (const Link& link : chain) {
        if (link.counter->Basis() != llm::CountBasis::Additive) continue;
        if (fixed_.valid && fixed_.counter == link.name && fixed_.model == model &&
            fixed_.version == fixed.version) {
            return fixed_.value;
        }
        if (const auto count = Ask(link, fixed.system, fixed.tools, {})) {
            fixed_ = FixedCache{true, link.name, model, fixed.version, *count};
            return count;
        }
    }
    return std::nullopt;
}

std::optional<std::int64_t> ContextMeter::HistoryTokens() const { return HistoryWith(Chain()); }

std::optional<std::int64_t> ContextMeter::FixedTokens(const FixedPart& fixed) const {
    return FixedWith(Chain(), fixed);
}

std::optional<std::int64_t> ContextMeter::MessageTokens(std::size_t index) const {
    if (!HistoryTokens() || index >= history_.counts.size()) return std::nullopt;
    return history_.counts[index];
}

std::optional<std::int64_t> ContextMeter::CountMessages(
    std::span<const llm::Message> messages) const {
    for (const Link& link : Chain()) {
        if (link.counter->Basis() != llm::CountBasis::Additive) continue;
        if (const auto count = Ask(link, kNoSystem, {}, messages)) return count;
    }
    return std::nullopt;
}

std::optional<std::int64_t> ContextMeter::RequestTokens(const FixedPart& fixed) const {
    const auto chain = Chain();
    const std::string model = ModelKey();
    bool additive_tried = false;
    for (const Link& link : chain) {
        if (link.counter->Basis() == llm::CountBasis::WholeRequest) {
            const auto& messages = working_.messages();
            if (whole_.valid && whole_.counter == link.name && whole_.model == model &&
                whole_.generation == working_.generation() && whole_.size == messages.size() &&
                whole_.version == fixed.version) {
                return whole_.value;
            }
            if (const auto count = Ask(link, fixed.system, fixed.tools, messages)) {
                whole_ = WholeCache{true,     link.name,       model, working_.generation(),
                                    messages.size(), fixed.version, *count};
                return count;
            }
            continue;
        }
        // The additive links are one path: every one of them is tried in
        // chain order for both halves, so the first additive link stands for
        // the rest.
        if (additive_tried) continue;
        additive_tried = true;
        const auto fixed_tokens = FixedWith(chain, fixed);
        const auto history_tokens = fixed_tokens ? HistoryWith(chain) : std::nullopt;
        if (fixed_tokens && history_tokens) return *fixed_tokens + *history_tokens;
    }
    return std::nullopt;
}

}  // namespace minimal::agent
