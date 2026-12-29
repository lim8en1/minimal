#include <catch2/catch_test_macros.hpp>

#include <memory>
#include <stdexcept>
#include <optional>
#include <string>
#include <vector>

#include "minimal/llm/metadata_catalog.hpp"
#include "minimal/llm/policy.hpp"
#include "minimal/plugins/attributed_registry.hpp"
#include "log_capture.hpp"

using minimal::plugins::AttributedRegistry;

TEST_CASE("AttributedRegistry: first registration wins and the loser is named",
          "[attributed_registry]") {
    AttributedRegistry<int> registry;
    registry.SetAttribution("alpha");
    REQUIRE(registry.Register("kind", 1));
    registry.SetAttribution("beta");
    CHECK_FALSE(registry.Register("kind", 2));
    registry.ClearAttribution();

    REQUIRE(registry.FindEntry("kind") != nullptr);
    CHECK(*registry.FindEntry("kind") == 1);
    REQUIRE(registry.collisions().size() == 1);
    CHECK(registry.collisions()[0].kind == "kind");
    CHECK(registry.collisions()[0].first_plugin == "alpha");
    CHECK(registry.collisions()[0].second_plugin == "beta");
}

TEST_CASE("AttributedRegistry: ownership queries and removal are per plugin",
          "[attributed_registry]") {
    AttributedRegistry<int> registry;
    REQUIRE(registry.Register("core-kind", 0));  // no attribution: core
    registry.SetAttribution("alpha");
    REQUIRE(registry.Register("b", 1));
    REQUIRE(registry.Register("a", 2));
    registry.SetAttribution("beta");
    REQUIRE(registry.Register("c", 3));
    registry.ClearAttribution();

    CHECK(registry.KeysOwnedBy("alpha") == std::vector<std::string>{"a", "b"});
    CHECK(registry.KeysOwnedBy("") == std::vector<std::string>{"core-kind"});
    CHECK(registry.kinds() == std::vector<std::string>{"a", "b", "c", "core-kind"});

    registry.RemoveByAttribution("alpha");
    CHECK(registry.kinds() == std::vector<std::string>{"c", "core-kind"});
    CHECK_FALSE(registry.Has("a"));
}

TEST_CASE("AttributedRegistry: a rolled-back plugin's collision records go with it",
          "[attributed_registry][regression]") {
    // The loader rolls back a plugin whose hook throws; a collision it left
    // behind was reported as fatal at startup, naming a plugin not loaded.
    AttributedRegistry<int> registry;
    registry.SetAttribution("alpha");
    REQUIRE(registry.Register("kind", 1));
    registry.SetAttribution("beta");
    CHECK_FALSE(registry.Register("kind", 2));
    registry.SetAttribution("gamma");
    CHECK_FALSE(registry.Register("kind", 3));
    registry.ClearAttribution();
    REQUIRE(registry.collisions().size() == 2);

    registry.RemoveByAttribution("beta");
    REQUIRE(registry.collisions().size() == 1);
    CHECK(registry.collisions()[0].second_plugin == "gamma");
    CHECK(*registry.FindEntry("kind") == 1);  // alpha keeps the slot
}

TEST_CASE("AttributedRegistry: removal by a name the registry itself holds",
          "[attributed_registry][regression]") {
    // The name was taken by reference: passing *OwnerOf(kind) let the first
    // erase free it while later entries were still compared against it
    // (caught under ASan; heap-sized so the name is not inline).
    const std::string plugin(48, 'p');
    AttributedRegistry<int> registry;
    registry.SetAttribution(plugin);
    REQUIRE(registry.Register("a", 1));
    REQUIRE(registry.Register("b", 2));
    registry.SetAttribution("other");
    REQUIRE(registry.Register("c", 3));
    registry.ClearAttribution();

    registry.RemoveByAttribution(*registry.OwnerOf("a"));
    CHECK(registry.kinds() == std::vector<std::string>{"c"});
}

namespace {
class NullCatalog : public minimal::llm::MetadataCatalog {
public:
    minimal::llm::MetadataResult Lookup(const minimal::llm::MetadataQuery&,
                                        minimal::llm::MetadataMatch) const override {
        return {};
    }
};
}  // namespace

TEST_CASE("MetadataCatalogRegistry: removal strips a plugin's fallbacks too",
          "[attributed_registry]") {
    minimal::llm::MetadataCatalogRegistry registry;
    registry.SetAttribution("alpha");
    REQUIRE(registry.RegisterFallback(std::make_shared<NullCatalog>()));
    REQUIRE(registry.Register("openai", std::make_shared<NullCatalog>()));
    registry.SetAttribution("beta");
    REQUIRE(registry.RegisterFallback(std::make_shared<NullCatalog>()));
    registry.ClearAttribution();

    CHECK(registry.HasFallbackFrom("alpha"));
    registry.RemoveByAttribution("alpha");
    CHECK_FALSE(registry.HasFallbackFrom("alpha"));
    CHECK(registry.HasFallbackFrom("beta"));
    CHECK(registry.fallbacks().size() == 1);
    CHECK_FALSE(registry.Has("openai"));
}

namespace {
// Answers on its Nth call only (0 = never), counting every call.
struct CountingCatalog : minimal::llm::MetadataCatalog {
    explicit CountingCatalog(int answer_on_call) : answer_on_call(answer_on_call) {}
    minimal::llm::MetadataResult Lookup(const minimal::llm::MetadataQuery& query,
                                        minimal::llm::MetadataMatch) const override {
        ++calls;
        if (calls != answer_on_call) return {std::nullopt, unavailable};
        minimal::llm::MetadataAnswer answer;
        answer.context_window_tokens = static_cast<std::int64_t>(query.model_id.size());
        return {answer, false};
    }
    int answer_on_call;
    bool unavailable = false;  // its "no answer" is not final
    mutable int calls = 0;
};
}  // namespace

TEST_CASE("MetadataCatalogRegistry: each fallback is asked once and its answer is the result",
          "[attributed_registry][regression]") {
    // The bug: FindForQuery probed a fallback with a full Lookup, threw the
    // answer away, and the caller looked up again -- twice the work for the
    // winner, and a catalog that answered the probe could miss the real call.
    minimal::llm::MetadataCatalogRegistry registry;
    auto silent = std::make_shared<CountingCatalog>(0);
    auto once = std::make_shared<CountingCatalog>(1);  // answers its FIRST call only
    REQUIRE(registry.RegisterFallback(silent));
    REQUIRE(registry.RegisterFallback(once));

    minimal::llm::MetadataQuery query;
    query.model_id = "m";
    query.backend = "openai";
    const auto answer = registry.LookupForQuery(query).answer;
    REQUIRE(answer.has_value());
    CHECK(answer->context_window_tokens == 1);  // the answer of the one asked, for "m"
    CHECK(silent->calls == 1);
    CHECK(once->calls == 1);
}

TEST_CASE("MetadataCatalogRegistry: a kind's own catalog without an answer leaves it to the fallbacks",
          "[attributed_registry]") {
    // A catalog that knows a few models of its kind must not silence a
    // fallback that knows them all -- nor may its throw.
    minimal::llm::MetadataCatalogRegistry registry;
    auto own = std::make_shared<CountingCatalog>(0);       // never answers
    auto fallback = std::make_shared<CountingCatalog>(1);  // answers its first call
    REQUIRE(registry.Register("openai", own));
    REQUIRE(registry.RegisterFallback(fallback));

    minimal::llm::MetadataQuery query;
    query.model_id = "m";
    query.backend = "openai";
    const auto answer = registry.LookupForQuery(query).answer;
    REQUIRE(answer.has_value());
    CHECK(own->calls == 1);
    CHECK(fallback->calls == 1);

    struct Throwing : minimal::llm::MetadataCatalog {
        minimal::llm::MetadataResult Lookup(const minimal::llm::MetadataQuery&,
                                            minimal::llm::MetadataMatch) const override {
            throw std::runtime_error("broken");
        }
    };
    REQUIRE(registry.Register("anthropic", std::make_shared<Throwing>()));
    query.backend = "anthropic";
    // The fallback is asked (it answered its one call above, so it has
    // nothing now), and with no answer the miss is unavailable -- asked
    // again later, never remembered as final.
    const auto result = registry.LookupForQuery(query);
    CHECK_FALSE(result.answer.has_value());
    CHECK(result.unavailable);
    CHECK(fallback->calls == 2);
}

TEST_CASE("MetadataCatalogRegistry: a catalog removed with its plugin is forgotten as reported",
          "[attributed_registry]") {
    // The once-per-catalog report keys on the catalog's address, which a
    // catalog registered after a removal may reuse: a rolled-back plugin's
    // record must not silence that one.
    struct Throwing : minimal::llm::MetadataCatalog {
        minimal::llm::MetadataResult Lookup(const minimal::llm::MetadataQuery&,
                                            minimal::llm::MetadataMatch) const override {
            throw std::runtime_error("broken");
        }
    };
    minimal::llm::MetadataCatalogRegistry registry;
    auto catalog = std::make_shared<Throwing>();
    registry.SetAttribution("first");
    REQUIRE(registry.RegisterFallback(catalog));
    minimal::llm::MetadataQuery query;
    query.model_id = "m";
    query.backend = "openai";
    minimal::testing::LogCapture capture;
    (void)registry.LookupForQuery(query);
    (void)registry.LookupForQuery(query);
    CHECK(capture.Count("failed (broken)") == 1);  // once per catalog
    // A fallback's report names the plugin that registered it.
    CHECK(capture.Count("of plugin 'first' failed") == 1);

    registry.RemoveByAttribution("first");
    registry.SetAttribution("second");
    REQUIRE(registry.RegisterFallback(catalog));  // the same address, a new registration
    (void)registry.LookupForQuery(query);
    CHECK(capture.Count("failed (broken)") == 2);
    CHECK(capture.Count("of plugin 'second' failed") == 1);
}

TEST_CASE("MetadataCatalogRegistry: a catalog another plugin still holds stays reported",
          "[attributed_registry]") {
    // Review: removing one plugin forgot the catalog's report although a
    // second plugin's registration of the same catalog survived, so its next
    // failure was reported again.
    struct Throwing : minimal::llm::MetadataCatalog {
        minimal::llm::MetadataResult Lookup(const minimal::llm::MetadataQuery&,
                                            minimal::llm::MetadataMatch) const override {
            throw std::runtime_error("broken");
        }
    };
    minimal::llm::MetadataCatalogRegistry registry;
    auto catalog = std::make_shared<Throwing>();
    registry.SetAttribution("first");
    REQUIRE(registry.Register("openai", catalog));
    registry.SetAttribution("second");
    REQUIRE(registry.RegisterFallback(catalog));
    minimal::llm::MetadataQuery query;
    query.model_id = "m";
    query.backend = "openai";
    minimal::testing::LogCapture capture;
    (void)registry.LookupForQuery(query);
    CHECK(capture.Count("failed (broken)") == 1);

    registry.RemoveByAttribution("first");
    (void)registry.LookupForQuery(query);  // now asked as the second's fallback
    CHECK(capture.Count("failed (broken)") == 1);
}

TEST_CASE("MetadataCatalogRegistry: no answer is unavailable when any catalog asked was",
          "[attributed_registry]") {
    minimal::llm::MetadataCatalogRegistry registry;
    auto own = std::make_shared<CountingCatalog>(0);
    own->unavailable = true;  // no data yet
    auto fallback = std::make_shared<CountingCatalog>(0);  // knows nothing, finally
    REQUIRE(registry.Register("openai", own));
    REQUIRE(registry.RegisterFallback(fallback));
    minimal::llm::MetadataQuery query;
    query.model_id = "m";
    query.backend = "openai";
    auto result = registry.LookupForQuery(query);
    CHECK_FALSE(result.answer.has_value());
    CHECK(result.unavailable);

    // Only final misses: final.
    query.backend = "anthropic";
    result = registry.LookupForQuery(query);
    CHECK_FALSE(result.answer.has_value());
    CHECK_FALSE(result.unavailable);
}

TEST_CASE("MetadataCatalogRegistry: a fallback's unavailability and throw, and an own answer",
          "[attributed_registry]") {
    struct Throwing : minimal::llm::MetadataCatalog {
        minimal::llm::MetadataResult Lookup(const minimal::llm::MetadataQuery&,
                                            minimal::llm::MetadataMatch) const override {
            throw std::runtime_error("broken");
        }
    };
    minimal::llm::MetadataQuery query;
    query.model_id = "m";
    query.backend = "openai";
    {
        // A throwing fallback is no answer; a later one still answers.
        minimal::llm::MetadataCatalogRegistry registry;
        auto answers = std::make_shared<CountingCatalog>(1);
        REQUIRE(registry.RegisterFallback(std::make_shared<Throwing>()));
        REQUIRE(registry.RegisterFallback(answers));
        CHECK(registry.LookupForQuery(query).answer.has_value());
    }
    {
        // An unavailable fallback makes the whole miss not final.
        minimal::llm::MetadataCatalogRegistry registry;
        auto waiting = std::make_shared<CountingCatalog>(0);
        waiting->unavailable = true;
        REQUIRE(registry.RegisterFallback(waiting));
        const auto result = registry.LookupForQuery(query);
        CHECK_FALSE(result.answer.has_value());
        CHECK(result.unavailable);
    }
    {
        // The kind's own answer wins: a fallback fills only what it leaves
        // open (here the window is the own catalog's, 1 for "m").
        minimal::llm::MetadataCatalogRegistry registry;
        auto own = std::make_shared<CountingCatalog>(1);
        auto fallback = std::make_shared<CountingCatalog>(1);
        REQUIRE(registry.Register("openai", own));
        REQUIRE(registry.RegisterFallback(fallback));
        const auto answer = registry.LookupForQuery(query).answer;
        REQUIRE(answer.has_value());
        CHECK(answer->context_window_tokens == 1);
        CHECK(fallback->calls == 1);
    }
}

namespace {
// Answers `answer`, counting calls.
struct FixedCatalog : minimal::llm::MetadataCatalog {
    explicit FixedCatalog(std::optional<minimal::llm::MetadataAnswer> answer, bool unavailable = false)
        : answer(std::move(answer)), unavailable(unavailable) {}
    minimal::llm::MetadataResult Lookup(const minimal::llm::MetadataQuery&,
                                        minimal::llm::MetadataMatch) const override {
        ++calls;
        return {answer, unavailable};
    }
    std::optional<minimal::llm::MetadataAnswer> answer;
    bool unavailable;
    mutable int calls = 0;
};

minimal::llm::MetadataAnswer Answer(std::optional<std::int64_t> window, std::optional<int> cap,
                                    std::vector<std::string> efforts, bool toggle = false) {
    minimal::llm::MetadataAnswer answer;
    answer.context_window_tokens = window;
    answer.max_tokens = cap;
    answer.efforts = std::move(efforts);
    answer.thinking_toggle = toggle;
    return answer;
}

minimal::llm::MetadataQuery OpenAiQuery() {
    minimal::llm::MetadataQuery query;
    query.model_id = "m";
    query.backend = "openai";
    return query;
}
}  // namespace

TEST_CASE("MetadataCatalogRegistry: answers merge field by field in precedence order",
          "[attributed_registry][metadata]") {
    // The window from the first catalog that has one, the ladder -- efforts
    // and toggle together -- likewise: a later catalog fills only gaps.
    minimal::llm::MetadataCatalogRegistry registry;
    auto window_only = std::make_shared<FixedCatalog>(Answer(1000, std::nullopt, {}));
    auto ladder = std::make_shared<FixedCatalog>(Answer(2000, 64, {"low"}));
    auto toggle = std::make_shared<FixedCatalog>(Answer(3000, 128, {"high"}, true));
    REQUIRE(registry.RegisterFallback(window_only));
    REQUIRE(registry.RegisterFallback(ladder));
    REQUIRE(registry.RegisterFallback(toggle));
    const auto result = registry.LookupForQuery(OpenAiQuery());
    REQUIRE(result.answer.has_value());
    CHECK(result.answer->context_window_tokens == 1000);
    CHECK(result.answer->max_tokens == 64);
    CHECK(result.answer->efforts == std::vector<std::string>{"low"});
    CHECK_FALSE(result.answer->thinking_toggle);  // not mixed in from another catalog
    CHECK_FALSE(result.unavailable);
    // Complete after the second: the third is not asked.
    CHECK(toggle->calls == 0);

    // A toggle alone is a ladder: it is not filled from a later catalog.
    minimal::llm::MetadataCatalogRegistry toggled;
    REQUIRE(toggled.RegisterFallback(std::make_shared<FixedCatalog>(Answer(1, 1, {}, true))));
    REQUIRE(toggled.RegisterFallback(std::make_shared<FixedCatalog>(Answer(2, 2, {"low"}))));
    const auto first = toggled.LookupForQuery(OpenAiQuery()).answer;
    REQUIRE(first.has_value());
    CHECK(first->thinking_toggle);
    CHECK(first->efforts.empty());
}

TEST_CASE("MetadataCatalogRegistry: an answer with gaps a catalog without data may fill is unavailable",
          "[attributed_registry][metadata]") {
    minimal::llm::MetadataCatalogRegistry registry;
    REQUIRE(registry.RegisterFallback(std::make_shared<FixedCatalog>(Answer(1000, std::nullopt, {}))));
    REQUIRE(registry.RegisterFallback(std::make_shared<FixedCatalog>(std::nullopt, true)));
    const auto result = registry.LookupForQuery(OpenAiQuery());
    REQUIRE(result.answer.has_value());
    CHECK(result.unavailable);
}

TEST_CASE("MetadataCatalogRegistry: a fallback's priority orders it, ties keep load order",
          "[attributed_registry][metadata]") {
    // Load order is file-name order: a catalog that answers last says so.
    minimal::llm::MetadataCatalogRegistry registry;
    auto late = std::make_shared<FixedCatalog>(Answer(1, std::nullopt, {}));
    auto first = std::make_shared<FixedCatalog>(Answer(2, std::nullopt, {}));
    auto second = std::make_shared<FixedCatalog>(Answer(3, std::nullopt, {}));
    registry.SetAttribution("a-late");
    REQUIRE(registry.RegisterFallback(late, minimal::llm::kDefaultMetadataFallbackPriority + 1));
    registry.SetAttribution("b-first");
    REQUIRE(registry.RegisterFallback(first));
    registry.SetAttribution("c-second");
    REQUIRE(registry.RegisterFallback(second));
    registry.ClearAttribution();
    REQUIRE(registry.fallbacks().size() == 3);
    CHECK(registry.fallbacks()[0] == first);
    CHECK(registry.fallbacks()[1] == second);
    CHECK(registry.fallbacks()[2] == late);
    const auto answer = registry.LookupForQuery(OpenAiQuery()).answer;
    REQUIRE(answer.has_value());
    CHECK(answer->context_window_tokens == 2);
    // Removal keeps the rest in order.
    registry.RemoveByAttribution("b-first");
    REQUIRE(registry.fallbacks().size() == 2);
    CHECK(registry.fallbacks()[0] == second);
    CHECK(registry.fallbacks()[1] == late);
}

TEST_CASE("MetadataEffortLadder: a thinking toggle is a none rung first", "[metadata]") {
    using minimal::llm::MetadataEffortLadder;
    using Rungs = std::vector<std::string>;
    CHECK(MetadataEffortLadder(Answer(std::nullopt, std::nullopt, {})).empty());
    CHECK(MetadataEffortLadder(Answer(std::nullopt, std::nullopt, {}, true)) == Rungs{"none"});
    CHECK(MetadataEffortLadder(Answer(std::nullopt, std::nullopt, {"low", "high"}, true)) ==
          Rungs{"none", "low", "high"});
    // Named already: not twice.
    CHECK(MetadataEffortLadder(Answer(std::nullopt, std::nullopt, {"none", "high"}, true)) ==
          Rungs{"none", "high"});
    CHECK(MetadataEffortLadder(Answer(std::nullopt, std::nullopt, {"low"})) == Rungs{"low"});
}
