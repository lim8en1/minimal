#include "minimal/agent/compaction_strategy.hpp"

#include <algorithm>
#include <span>

#include "minimal/agent/injection_queue.hpp"

namespace minimal::agent {

bool CompactionStrategyRegistry::Register(std::string kind, CompactionStrategy strategy) {
    if (!strategy.cut_selector || !strategy.summarize) return false;
    return AttributedRegistry::Register(std::move(kind), std::move(strategy));
}

namespace {

// Where the history's last turn starts: its last user-text message (a prompt,
// not a tool round's results or a notice). When that is the head -- the
// history is one long turn -- or there is none, the last message: the snap
// moves it back to a safe boundary, so the fold keeps the last round.
std::size_t TrailingTurnStart(const std::vector<llm::Message>& history) {
    for (std::size_t i = history.size(); i > 1; --i) {
        if (IsUserTextMessage(history[i - 1])) return i - 1;
    }
    return history.empty() ? 0 : history.size() - 1;
}

}  // namespace

std::vector<std::pair<std::string, std::string>> CompactionStrategyRegistry::RequestToolOwners()
    const {
    std::vector<std::pair<std::string, std::string>> out;
    for (const auto& kind : kinds()) {
        const std::string* owner = OwnerOf(kind);
        for (const auto& tool : Find(kind)->request_tools) {
            std::pair<std::string, std::string> claim{owner != nullptr ? *owner : "", tool.name};
            if (std::find(out.begin(), out.end(), claim) == out.end()) out.push_back(claim);
        }
    }
    return out;
}

std::map<std::string, std::string> CompactionStrategyRegistry::StrayCallReplies() const {
    std::map<std::string, std::string> out;
    for (const auto& kind : kinds()) {
        const auto* strategy = Find(kind);
        for (const auto& tool : strategy->request_tools) {
            out.emplace(tool.name, strategy->stray_call_reply);
        }
    }
    return out;
}

std::string UnregisteredStrategyError(const CompactionStrategyRegistry& registry,
                                      std::string_view kind) {
    std::string registered;
    for (const auto& name : registry.kinds()) {
        registered += (registered.empty() ? "" : ", ") + name;
    }
    return "compaction strategy '" + std::string(kind) + "' is not registered (registered: " +
           (registered.empty() ? std::string("none") : registered) + ")";
}

std::size_t ProposeSummarizeCut(const std::vector<llm::Message>& history,
                                std::int64_t keep_recent_tokens, const MessageTokenCount& count) {
    if (keep_recent_tokens <= 0) return history.size() / 2;  // no budget: cut by count

    // Walk from the tail, accumulating PER-MESSAGE counts, until the budget
    // would be exceeded. Each message is its own unit -- a giant recent tool
    // result either fits under the budget whole or pushes the cut to just
    // before it, never split mid-message (the same "never orphan a tool
    // call" spirit snap_compaction_boundary enforces structurally; this is
    // the size-side analogue). The counts are the session's cached
    // per-message counts, so the walk asks no counter anything new.
    std::int64_t accumulated = 0;
    std::size_t idx = history.size();
    while (idx > 0) {
        const std::optional<std::int64_t> message_tokens =
            count ? count(idx - 1) : std::optional<std::int64_t>();
        // Nothing can be measured against the budget: keep the trailing turn
        // -- from the last prompt a person wrote on -- and fold the rest. The
        // fold still works, only coarser.
        if (!message_tokens) return TrailingTurnStart(history);
        if (accumulated > 0 && accumulated + *message_tokens > keep_recent_tokens) break;
        accumulated += *message_tokens;
        --idx;
    }
    return idx;
}

CompactionStrategy MakeSummarizeCompactionStrategy() {
    CompactionStrategy strategy;
    strategy.cut_selector = ProposeSummarizeCut;
    strategy.summarize = compact_messages;
    return strategy;
}

}  // namespace minimal::agent
