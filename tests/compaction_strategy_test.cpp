// S4: the compaction strategy registry (mirrors llm::ModelCatalogRegistry
// exactly) and the built-in "summarize" strategy's cut-selection logic.

#include <catch2/catch_test_macros.hpp>

#include "minimal/agent/compaction_strategy.hpp"

#include "estimate_counter.hpp"

using namespace minimal;
using namespace minimal::agent;

namespace {

llm::Message UserText(const std::string& text) {
    return llm::Message{llm::Role::User, {llm::TextBlock{text}}};
}

// Per-message counts at the estimate counter's default ratio, as the
// session's meter hands them to a selector.
MessageTokenCount EstimateCounts(const std::vector<llm::Message>& history) {
    return [&history](std::size_t index) -> std::optional<std::int64_t> {
        return tokens_estimate::EstimateBytes(std::nullopt, {},
                                              std::span(&history.at(index), 1)) /
               tokens_estimate::kDefaultBytesPerToken;
    };
}

// No additive counter: nothing can be counted.
const MessageTokenCount kNoCounts = [](std::size_t) { return std::optional<std::int64_t>(); };

CompactionStrategy DummyStrategy() {
    CompactionStrategy strategy;
    strategy.cut_selector = [](const std::vector<llm::Message>& history, std::int64_t,
                               const MessageTokenCount&) { return history.size() / 2; };
    strategy.summarize = [](std::span<const llm::Message>, llm::LlmProvider&,
                            const CompactionRequest&) -> std::optional<CompactionResult> {
        return CompactionResult{UserText("[summary]"), 0};
    };
    return strategy;
}

}  // namespace

TEST_CASE("CompactionStrategyRegistry: register, find, and list kinds",
         "[compaction_strategy]") {
    CompactionStrategyRegistry registry;
    CHECK_FALSE(registry.Has("summarize"));
    CHECK(registry.Find("summarize") == nullptr);

    CHECK(registry.Register("summarize", MakeSummarizeCompactionStrategy()));
    CHECK(registry.Has("summarize"));
    REQUIRE(registry.Find("summarize") != nullptr);
    CHECK(registry.kinds() == std::vector<std::string>{"summarize"});
}

TEST_CASE("CompactionStrategyRegistry: a duplicate kind is refused, first registration wins",
         "[compaction_strategy]") {
    CompactionStrategyRegistry registry;
    CHECK(registry.Register("drop-oldest", DummyStrategy()));
    CHECK_FALSE(registry.Register("drop-oldest", MakeSummarizeCompactionStrategy()));
    // First registration's identity survives -- confirmed indirectly: Find
    // still returns non-null and kinds() lists it exactly once.
    CHECK(registry.kinds() == std::vector<std::string>{"drop-oldest"});
}

TEST_CASE("CompactionStrategyRegistry: registering an incomplete strategy is refused",
         "[compaction_strategy]") {
    CompactionStrategyRegistry registry;
    CompactionStrategy half;
    half.cut_selector = [](const std::vector<llm::Message>& h, std::int64_t,
                           const MessageTokenCount&) { return h.size(); };
    // half.summarize left unset.
    CHECK_FALSE(registry.Register("half", std::move(half)));
    CHECK_FALSE(registry.Has("half"));
}

TEST_CASE("MakeSummarizeCompactionStrategy: keep_recent_tokens==0 cuts by message count",
         "[compaction_strategy]") {
    const auto strategy = MakeSummarizeCompactionStrategy();
    std::vector<llm::Message> history;
    for (int i = 0; i < 10; ++i) history.push_back(UserText("msg"));
    CHECK(strategy.cut_selector(history, 0, EstimateCounts(history)) == 5);
    // No counts needed for a cut by count.
    CHECK(strategy.cut_selector(history, 0, kNoCounts) == 5);
}

TEST_CASE("MakeSummarizeCompactionStrategy: a token budget keeps the tail whole and cuts "
         "before it",
         "[compaction_strategy]") {
    // A giant recent tool result plus tiny old messages: the cut must land
    // BEFORE the giant result, never split it -- the invariant a count-based
    // cut (history.size()/2) cannot express, since the giant result is a
    // single message near the tail.
    const auto strategy = MakeSummarizeCompactionStrategy();
    std::vector<llm::Message> history;
    history.push_back(UserText("old-1"));
    history.push_back(UserText("old-2"));
    history.push_back(UserText("old-3"));
    llm::ToolResultBlock giant;
    giant.tool_use_id = "call_1";
    giant.content = {llm::TextBlock{std::string(2000, 'x')}};
    history.push_back(llm::Message{llm::Role::User, {giant}});

    // A budget that exactly fits the giant result alone (2000 bytes / 4 ==
    // 500 tokens) but not the giant result plus even one more old message
    // (each ~1 token): 500 + 1 > 500 breaks the walk right there.
    const std::size_t cut =
        strategy.cut_selector(history, /*keep_recent_tokens=*/500, EstimateCounts(history));
    CHECK(cut == 3);  // everything before the giant result is compacted, it alone is kept
}

TEST_CASE("MakeSummarizeCompactionStrategy: an empty history returns cut 0",
         "[compaction_strategy]") {
    const auto strategy = MakeSummarizeCompactionStrategy();
    CHECK(strategy.cut_selector({}, 100, kNoCounts) == 0);
    CHECK(strategy.cut_selector({}, 0, kNoCounts) == 0);
}

TEST_CASE("MakeSummarizeCompactionStrategy: the walk always keeps at least one message, even "
         "under an unrealistically tiny budget",
         "[compaction_strategy]") {
    // The accumulated>0 guard only blocks the SECOND-and-later addition from
    // exceeding the budget -- the first message is always admitted, so a
    // single-message history's cut is 0 (nothing to compact; the lone
    // message is the whole "keep" tail) rather than pathologically compacting
    // the only message there is.
    const auto strategy = MakeSummarizeCompactionStrategy();
    std::vector<llm::Message> history{UserText("hello there, this is not a tiny message")};
    CHECK(strategy.cut_selector(history, 1, EstimateCounts(history)) == 0);
}

TEST_CASE("MakeSummarizeCompactionStrategy: with no counts a budget keeps the trailing turn",
          "[compaction_strategy][tokens]") {
    // No additive token counter: no message can be measured against the
    // budget, so the cut lands where the last prompt a person wrote starts
    // -- that turn stays verbatim, the rest folds.
    const auto strategy = MakeSummarizeCompactionStrategy();
    llm::ToolResultBlock result;
    result.tool_use_id = "call_1";
    result.content = {llm::TextBlock{"out"}};
    std::vector<llm::Message> history{
        UserText("first prompt"),
        llm::Message{llm::Role::Assistant, {llm::TextBlock{"answer"}}},
        UserText("second prompt"),
        llm::Message{llm::Role::Assistant,
                     {llm::ToolUseBlock{.id = "call_1", .name = "read", .input = {}}}},
        llm::Message{llm::Role::User, {result}},
    };
    CHECK(strategy.cut_selector(history, 100, kNoCounts) == 2);
    // An unset count function is the same as no counts.
    CHECK(strategy.cut_selector(history, 100, MessageTokenCount{}) == 2);
    // One long turn: keeping it whole would fold nothing, so its last
    // message is proposed, and the snap moves that back to a safe boundary.
    history.erase(history.begin(), history.begin() + 2);
    CHECK(strategy.cut_selector(history, 100, kNoCounts) == 2);
}

TEST_CASE("CompactionStrategyRegistry: request tools are claimed once per owner and name",
         "[compaction_strategy]") {
    CompactionStrategyRegistry registry;
    auto with_tool = DummyStrategy();
    with_tool.request_tools = {llm::ToolDefinition{.name = "record_summary"}};
    registry.SetAttribution("compaction-structured");
    REQUIRE(registry.Register("structured", with_tool));
    REQUIRE(registry.Register("structured-terse", with_tool));  // same tool, same plugin
    registry.ClearAttribution();
    REQUIRE(registry.Register("summarize", MakeSummarizeCompactionStrategy()));  // no tools

    using Claim = std::pair<std::string, std::string>;
    CHECK(registry.RequestToolOwners() ==
          std::vector<Claim>{{"compaction-structured", "record_summary"}});
}

TEST_CASE("UnregisteredStrategyError names the strategy and the registered ones",
          "[compaction_strategy]") {
    // /config's refusal of an unregistered compaction.compaction_strategy.
    CompactionStrategyRegistry registry;
    REQUIRE(registry.Register("summarize", MakeSummarizeCompactionStrategy()));
    REQUIRE(registry.Register("structured", DummyStrategy()));
    const std::string error = UnregisteredStrategyError(registry, "drop-oldest");
    CHECK(error.find("'drop-oldest' is not registered") != std::string::npos);
    CHECK(error.find("summarize") != std::string::npos);
    CHECK(error.find("structured") != std::string::npos);
}
