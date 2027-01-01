#include "in_flight.hpp"

namespace minimal::cost_tracker {

namespace {

bool Reported(const llm::Usage& usage) {
    return usage.input_tokens > 0 || usage.output_tokens > 0 ||
           usage.cache_read_input_tokens > 0 || usage.cache_creation_input_tokens > 0;
}

}  // namespace

void InFlightUsage::RecordRound(const std::string& session_id,
                                const agent::RoundUsage& round) {
    PricedProvider provider = PricedProviderOf(round.provider);
    ModelKey key{provider.name, provider.host, provider.port, round.model};
    const std::lock_guard<std::mutex> lock(mtx_);
    auto& model_usage = sessions_[session_id][round.turn][std::move(key)];
    model_usage.provider = std::move(provider);
    if (round.usage_estimated) {
        // The bytes/4 fallback's tokens are fabricated: record that the round
        // HAPPENED (the flag), never its counts -- the same rule
        // cost_observer.cpp applies to a turn whose only round was estimated.
        model_usage.fully_reported = false;
        return;
    }
    // An all-zero round NOT replaced by an estimate (estimate_zero_usage
    // off) billed something unknown all the same: the sum is a lower bound.
    if (round.usage.input_tokens == 0 && round.usage.output_tokens == 0 &&
        round.usage.cache_read_input_tokens == 0 && round.usage.cache_creation_input_tokens == 0) {
        model_usage.fully_reported = false;
        return;
    }
    model_usage.usage.input_tokens += round.usage.input_tokens;
    model_usage.usage.output_tokens += round.usage.output_tokens;
    model_usage.usage.cache_read_input_tokens += round.usage.cache_read_input_tokens;
    model_usage.usage.cache_creation_input_tokens +=
        round.usage.cache_creation_input_tokens;
}

void InFlightUsage::ClearTurn(const std::string& session_id, std::uint64_t turn) {
    // Turn 0 is a turn that never ran (TurnSummary::turn): it has no rounds,
    // and whatever sits under 0 is not its to drop.
    if (turn == 0) return;
    const std::lock_guard<std::mutex> lock(mtx_);
    const auto it = sessions_.find(session_id);
    if (it == sessions_.end()) return;
    it->second.erase(turn);
    if (it->second.empty()) sessions_.erase(it);
}

void InFlightUsage::Clear(const std::string& session_id) {
    const std::lock_guard<std::mutex> lock(mtx_);
    sessions_.erase(session_id);
}

std::vector<TurnRecord> InFlightUsage::Records(const std::string& session_id,
                                               std::uint64_t except_turn) const {
    const std::lock_guard<std::mutex> lock(mtx_);
    const auto it = sessions_.find(session_id);
    if (it == sessions_.end()) return {};
    std::vector<TurnRecord> records;
    for (const auto& [turn, models] : it->second) {
        if (except_turn != 0 && turn == except_turn) continue;
        // A turn is unpriced only when none of its rounds reported -- its
        // record's rule (cost_observer.cpp). A model slice that reported
        // nothing beside one that did is left out, and the turn's other
        // slices go partial: a floor, never an unpriced turn.
        bool turn_reported = false;
        bool turn_whole = true;
        for (const auto& [key, model_usage] : models) {
            if (Reported(model_usage.usage)) turn_reported = true;
            if (!model_usage.fully_reported) turn_whole = false;
        }
        for (const auto& [key, model_usage] : models) {
            const bool reported = Reported(model_usage.usage);
            if (turn_reported && !reported) continue;
            TurnRecord record;
            record.model = std::get<3>(key);
            record.provider = model_usage.provider;
            record.usage.input_tokens = model_usage.usage.input_tokens;
            record.usage.output_tokens = model_usage.usage.output_tokens;
            record.usage.cache_read_tokens = model_usage.usage.cache_read_input_tokens;
            record.usage.cache_write_tokens = model_usage.usage.cache_creation_input_tokens;
            record.usage.usage_reported = reported;
            record.usage.usage_partial = !turn_whole;
            records.push_back(std::move(record));
        }
    }
    return records;
}

}  // namespace minimal::cost_tracker
