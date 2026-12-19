#include <catch2/catch_test_macros.hpp>

#include <memory>
#include <optional>
#include <string>
#include <vector>

#include "minimal/llm/metadata_catalog.hpp"
#include "minimal/plugins/attributed_registry.hpp"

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
    std::optional<minimal::llm::DiscoveredModel> Lookup(const minimal::llm::MetadataQuery&,
                                                        minimal::llm::MetadataMatch) const override {
        return std::nullopt;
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
    std::optional<minimal::llm::DiscoveredModel> Lookup(
        const minimal::llm::MetadataQuery& query, minimal::llm::MetadataMatch) const override {
        ++calls;
        if (calls != answer_on_call) return std::nullopt;
        minimal::llm::DiscoveredModel model;
        model.id = query.model_id;
        return model;
    }
    int answer_on_call;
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
    const auto answer = registry.LookupForQuery(query);
    REQUIRE(answer.has_value());
    CHECK(answer->id == "m");
    CHECK(silent->calls == 1);
    CHECK(once->calls == 1);
}
