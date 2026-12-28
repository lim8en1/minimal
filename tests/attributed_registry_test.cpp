#include <catch2/catch_test_macros.hpp>

#include <memory>
#include <stdexcept>
#include <optional>
#include <string>
#include <vector>

#include "minimal/llm/metadata_catalog.hpp"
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

    registry.RemoveByAttribution("first");
    registry.SetAttribution("second");
    REQUIRE(registry.RegisterFallback(catalog));  // the same address, a new registration
    (void)registry.LookupForQuery(query);
    CHECK(capture.Count("failed (broken)") == 2);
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
        // The kind's own answer wins; the fallbacks are not asked.
        minimal::llm::MetadataCatalogRegistry registry;
        auto own = std::make_shared<CountingCatalog>(1);
        auto fallback = std::make_shared<CountingCatalog>(1);
        REQUIRE(registry.Register("openai", own));
        REQUIRE(registry.RegisterFallback(fallback));
        CHECK(registry.LookupForQuery(query).answer.has_value());
        CHECK(fallback->calls == 0);
    }
}
