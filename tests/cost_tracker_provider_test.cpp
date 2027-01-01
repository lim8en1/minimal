// cost-tracker prices a turn by WHO SERVED IT (cost_model.hpp, top): the
// operator's rates, then the provider's own listed price, then a catalog that
// describes that provider -- and nothing for a server on the operator's own
// machine that reports no price, whatever catalog its model id collides with.

#include <memory>
#include <optional>
#include <string>
#include <vector>

#include <catch2/catch_approx.hpp>
#include <catch2/catch_test_macros.hpp>
#include <nlohmann/json.hpp>

#include "cost_observer.hpp"
#include "cost_settings.hpp"
#include "cost_store.hpp"
#include "cost_view_format.hpp"
#include "minimal/plugins/plugin_storage.hpp"
#include "minimal/testing/temp_dir.hpp"

#include "../plugins/server/cost-tracker/budget_gate.hpp"
#include "../plugins/server/cost-tracker/rpc_service.hpp"
#include "../plugins/server/cost-tracker/session_index.hpp"

using namespace minimal;
using namespace minimal::cost_tracker;

namespace {

// A model id every catalog below prices, and a local server serves too.
constexpr char kColliding[] = "qwen/qwen3.5-9b";

agent::RequestProvider Provider(std::string name, std::string url,
                                std::optional<nlohmann::json> listing = std::nullopt) {
    return agent::RequestProvider{
        std::move(name), std::move(url),
        listing ? std::make_shared<const nlohmann::json>(std::move(*listing)) : nullptr};
}

agent::RequestProvider Local() { return Provider("lmstudio", "http://localhost:1234/v1"); }
agent::RequestProvider OpenRouter() { return Provider("openrouter", "https://openrouter.ai/api/v1"); }

// An OpenRouter-shaped listing row pricing $in/$out per million tokens.
nlohmann::json PricedRow(const std::string& in_per_token, const std::string& out_per_token) {
    return {{"pricing", {{"prompt", in_per_token}, {"completion", out_per_token}}}};
}

struct Harness {
    minimal::testing::TempDir dir;
    plugins::PluginStorage storage{dir.path() / "plugin_storage.db"};
    CostStore store{&storage};
    InFlightUsage in_flight;
    SessionIndex index{store};

    Harness() {
        // OpenRouter's catalog and LiteLLM's, as the default sources cache them.
        store.SetFetchedRates("openrouter",
                              FetchedRates{"t", 1, {{kColliding, Rate{1.0, 2.0}}}});
        Rate deepseek{0.27, 1.1};
        deepseek.platform = "deepseek";
        Rate vertex{9.0, 9.0};
        vertex.platform = "vertex_ai-language-models";
        Rate gemini{1.25, 10.0};
        gemini.platform = "gemini";
        Rate unnamed{5.0, 5.0};  // a catalog entry naming no platform
        store.SetFetchedRates("litellm", FetchedRates{"t", 1,
                                                      {{"deepseek-chat", deepseek},
                                                       {"gemini-2.5-pro", vertex},
                                                       {"gemini/gemini-2.5-pro", gemini},
                                                       {kColliding, unnamed}}});
        // A LiteLLM gateway on this machine, metering what it serves.
        store.SetFetchedRates("gateway", FetchedRates{"t", 1, {{"glm-flash", Rate{0.5, 0.5}}}});
    }

    RateSources Sources(nlohmann::json config = nlohmann::json::object()) const {
        RateSources sources;
        sources.fetched_sources = {
            {"gateway", RateFormat::kLiteLlmProxy, "http://localhost:4000/model/info"},
            {"openrouter", RateFormat::kOpenRouter, "https://openrouter.ai/api/v1/models"},
            {"litellm", RateFormat::kLiteLlm, "https://example.invalid/prices.json"},
        };
        sources.bundled_models = nlohmann::json::parse(
            R"({"glm-4.5": {"platform": "zai", "input": 0.6, "output": 2.2},
                "deepseek-chat": {"input": 3.0, "output": 3.0}})");
        sources.config_rates = std::move(config);
        return sources;
    }

    std::unique_ptr<RateTable> Table(nlohmann::json config = nlohmann::json::object()) {
        auto table = std::make_unique<RateTable>(Sources(std::move(config)), &storage);
        table->RefreshFetched();
        return table;
    }
};

std::optional<double> InputPrice(const RateTable& table, const agent::RequestProvider& provider,
                                 const std::string& model) {
    const auto rate = table.Resolve(PricedProviderOf(provider), model);
    if (!rate) return std::nullopt;
    return rate->input_per_mtok;
}

agent::TurnSummary Summary(const std::string& model, const agent::RequestProvider& provider,
                           std::int64_t input_tokens, std::uint64_t turn) {
    agent::TurnSummary summary;
    summary.model = model;
    summary.provider = provider;
    summary.turn_usage = llm::Usage{static_cast<int>(input_tokens), 0, 0, 0};
    summary.turn = turn;
    summary.first_seq = static_cast<std::int64_t>(turn);
    summary.last_seq = static_cast<std::int64_t>(turn);
    return summary;
}

}  // namespace

TEST_CASE("a local provider whose model id a catalog prices stays unpriced",
          "[cost_tracker][pricing]") {
    Harness h;
    const auto table = h.Table();
    // Every catalog knows the id; none describes a server on this machine.
    CHECK_FALSE(InputPrice(*table, Local(), kColliding));
    CHECK_FALSE(InputPrice(*table, Provider("lo", "http://127.0.0.1:8080/v1"), kColliding));
    CHECK_FALSE(InputPrice(*table, Provider("v6", "http://[::1]:8080/v1"), "deepseek-chat"));
    CHECK_FALSE(InputPrice(*table, Local(), "deepseek-chat"));
    CHECK_FALSE(InputPrice(*table, Local(), "glm-4.5"));   // the bundled table neither
    // The same id on OpenRouter is OpenRouter's price.
    CHECK(InputPrice(*table, OpenRouter(), kColliding) == 1.0);
    CHECK(InputPrice(*table, Provider("or", "https://eu.openrouter.ai/api/v1"), kColliding) == 1.0);
}

TEST_CASE("a self-hosted provider is priced only by what its listing reports",
          "[cost_tracker][pricing]") {
    Harness h;
    const auto table = h.Table();
    // llama.cpp's /models row carries no price: a remote llama.cpp box is
    // unpriced, its colliding ids included.
    const auto llamacpp = Provider("gpu-box", "http://gpu-box.lan:8080/v1",
                                   nlohmann::json{{"object", "model"},
                                                  {"owned_by", "llamacpp"},
                                                  {"meta", {{"n_ctx_train", 32768}}}});
    CHECK_FALSE(InputPrice(*table, llamacpp, kColliding));
    CHECK_FALSE(InputPrice(*table, llamacpp, "deepseek-chat"));
    // A vLLM server that lists a price is priced from it.
    const auto vllm = Provider("vllm", "http://10.0.0.5:8000/v1",
                               nlohmann::json{{"max_model_len", 32768},
                                              {"pricing", {{"prompt", "0.0000002"},
                                                           {"completion", "0.0000004"}}}});
    const auto rate = table->Resolve(PricedProviderOf(vllm), kColliding);
    REQUIRE(rate);
    CHECK(rate->input_per_mtok == Catch::Approx(0.2));
    CHECK(rate->output_per_mtok == Catch::Approx(0.4));
    // OpenRouter's own listing outranks its catalog snapshot.
    const auto listed = Provider("openrouter", "https://openrouter.ai/api/v1",
                                 PricedRow("0.000003", "0.000004"));
    CHECK(InputPrice(*table, listed, kColliding) == 3.0);
    // A LiteLLM gateway's /model/info, merged into its listing.
    const auto litellm = Provider("gw", "http://localhost:4000/v1",
                                  nlohmann::json{{"model_info", {{"input_cost_per_token", 1e-06}}}});
    CHECK(InputPrice(*table, litellm, "anything") == 1.0);
}

TEST_CASE("a catalog prices only the platform it describes", "[cost_tracker][pricing]") {
    Harness h;
    const auto table = h.Table();
    // LiteLLM's entry for the platform the host is.
    CHECK(InputPrice(*table, Provider("ds", "https://api.deepseek.com/v1"), "deepseek-chat") ==
          0.27);
    // Under its "<platform>/<model>" spelling, never another platform's bare entry.
    CHECK(InputPrice(*table,
                     Provider("g", "https://generativelanguage.googleapis.com/v1beta/openai/"),
                     "gemini-2.5-pro") == 1.25);
    // An entry naming no platform prices no recorded provider.
    CHECK_FALSE(InputPrice(*table, Provider("ds", "https://api.deepseek.com/v1"), kColliding));
    // The bundled table: by its entries' platform.
    CHECK(InputPrice(*table, Provider("z", "https://api.z.ai/api/paas/v4"), "glm-4.5") == 0.6);
    CHECK_FALSE(InputPrice(*table, Provider("z", "https://api.z.ai/api/paas/v4"), "deepseek-chat"));
    // A provider on no known platform: no catalog speaks for it.
    CHECK_FALSE(InputPrice(*table, Provider("acme", "https://llm.acme.example/v1"), "deepseek-chat"));
    // A litellm-proxy snapshot prices its own gateway alone -- same host and port.
    CHECK(InputPrice(*table, Provider("gw", "http://localhost:4000/v1"), "glm-flash") == 0.5);
    CHECK_FALSE(InputPrice(*table, Provider("other", "http://localhost:8080/v1"), "glm-flash"));
    CHECK_FALSE(InputPrice(*table, Provider("nameless", ""), "glm-flash"));
    // A record from before providers were recorded: by model id alone, as before.
    REQUIRE(table->Resolve(PricedProvider{}, kColliding));
    CHECK(table->Resolve(PricedProvider{}, kColliding)->input_per_mtok == 1.0);
    CHECK(table->Resolve(PricedProvider{}, "deepseek-chat")->input_per_mtok == 0.27);
}

TEST_CASE("config rates win over everything; a provider-qualified key over a bare one",
          "[cost_tracker][pricing]") {
    Harness h;
    const auto table = h.Table(nlohmann::json::parse(
        R"({"qwen/qwen3.5-9b": {"input": 0.0, "output": 0.0},
            "lmstudio/qwen/qwen3.5-9b": {"input": 7.0, "output": 7.0},
            "deepseek-chat": {"input": 4.0, "output": 4.0}})"));
    // A configured bare rate prices a local model.
    CHECK(InputPrice(*table, Provider("ollama", "http://localhost:11434/v1"), "deepseek-chat") ==
          4.0);
    // The qualified key wins for its provider; every other provider gets the bare one.
    CHECK(InputPrice(*table, Local(), kColliding) == 7.0);
    CHECK(InputPrice(*table, Provider("ollama", "http://localhost:11434/v1"), kColliding) == 0.0);
    // Over a listing's price and a catalog's alike.
    CHECK(InputPrice(*table, Provider("openrouter", "https://openrouter.ai/api/v1",
                                      PricedRow("0.000003", "0.000004")),
                     kColliding) == 0.0);
    CHECK(InputPrice(*table, Provider("ds", "https://api.deepseek.com/v1"), "deepseek-chat") ==
          4.0);
    // A record with no provider has only the bare key.
    CHECK(table->Resolve(PricedProvider{}, kColliding)->input_per_mtok == 0.0);
}

TEST_CASE("a listing's price is read from the shapes listings carry", "[cost_tracker][pricing]") {
    const auto openrouter = ListedRate(nlohmann::json{
        {"pricing",
         {{"prompt", "0.000001"}, {"completion", "0.000002"}, {"input_cache_read", "0.0000001"}}}});
    REQUIRE(openrouter);
    CHECK(openrouter->input_per_mtok == 1.0);
    CHECK(openrouter->output_per_mtok == 2.0);
    CHECK(openrouter->cache_read_per_mtok == Catch::Approx(0.1));
    // A free model is a known $0.
    const auto free = ListedRate(PricedRow("0", "0"));
    REQUIRE(free);
    CHECK(free->input_per_mtok == 0.0);
    // OpenRouter's variable-priced router lists "-1": not a price.
    CHECK_FALSE(ListedRate(PricedRow("-1", "-1")));
    CHECK_FALSE(ListedRate(nlohmann::json{{"pricing", {{"prompt", "0.000001"}}}}));
    // LiteLLM's model_info needs only the input cost.
    const auto info = ListedRate(nlohmann::json{
        {"model_info", {{"input_cost_per_token", 2e-06}, {"output_cost_per_token", nullptr}}}});
    REQUIRE(info);
    CHECK(info->input_per_mtok == 2.0);
    CHECK(info->output_per_mtok == 0.0);
    CHECK_FALSE(ListedRate(nlohmann::json{{"object", "model"}, {"max_model_len", 4096}}));
    CHECK_FALSE(ListedRate(nlohmann::json::array()));
}

TEST_CASE("a provider's url reduces to its host and port", "[cost_tracker][pricing]") {
    CHECK(OriginOf("https://API.OpenAI.com/v1") == UrlOrigin{"api.openai.com", 443});
    CHECK(OriginOf("http://localhost/v1") == UrlOrigin{"localhost", 80});
    CHECK(OriginOf("http://user:pw@gw.example:4000/v1?x=1") == UrlOrigin{"gw.example", 4000});
    CHECK(OriginOf("http://[::1]:8080/v1") == UrlOrigin{"::1", 8080});
    CHECK(OriginOf("https://api.anthropic.com./v1") == UrlOrigin{"api.anthropic.com", 443});
    CHECK(OriginOf("") == UrlOrigin{});
    // A port that is none is the scheme's default -- never one a store refuses.
    CHECK(OriginOf("http://gw.example:-1/v1") == UrlOrigin{"gw.example", 80});
    CHECK(OriginOf("https://gw.example:99999/v1") == UrlOrigin{"gw.example", 443});
    CHECK(OriginOf("http://gw.example:80abc/v1") == UrlOrigin{"gw.example", 80});
    CHECK(OriginOf("gw.example:0") == UrlOrigin{"gw.example", 0});
    CHECK(ProviderPlatform("api.openai.com") == "openai");
    CHECK(ProviderPlatform("openrouter.ai") == "openrouter");
    CHECK(ProviderPlatform("localhost").empty());
    CHECK(ProviderPlatform("evil-openrouter.ai").empty());
}

TEST_CASE("the store keeps each turn's provider; an older record has none",
          "[cost_tracker][pricing]") {
    Harness h;
    TurnRecord turn;
    turn.model = kColliding;
    turn.usage.input_tokens = 10;
    turn.provider = PricedProviderOf(
        Provider("vllm", "http://user:secret@10.0.0.5:8000/v1", PricedRow("0.000001", "0")));
    h.store.AppendTurn("s1", "", "", turn);
    const auto loaded = h.store.Load("s1");
    REQUIRE(loaded.turns.size() == 1);
    const PricedProvider& provider = loaded.turns[0].provider;
    CHECK(provider.name == "vllm");
    CHECK(provider.host == "10.0.0.5");
    CHECK(provider.port == 8000);
    REQUIRE(provider.listed);
    CHECK(provider.listed->input_per_mtok == 1.0);
    // Only host and port are kept, never the url's user info.
    const auto blob = h.storage.Get(kStorageNamespace, std::string(kSessionKeyPrefix) + "s1");
    REQUIRE(blob);
    CHECK(blob->find("secret") == std::string::npos);

    h.storage.Set(kStorageNamespace, std::string(kSessionKeyPrefix) + "old",
                  R"({"turns": [{"model": "m", "in": 5, "out": 0}]})");
    CHECK_FALSE(h.store.Load("old").turns.at(0).provider.recorded());
    // A "pv" is written whole: anything short of it is corruption, never an
    // older record priced by model id alone.
    for (const char* pv : {R"({})", R"({"port": 8000})", R"({"name": "x", "host": "h"})",
                           R"({"name": "x", "host": "h", "port": 99999999})",
                           R"({"name": "x", "host": "h", "port": 18446744073709551615})",
                           R"({"name": "x", "host": "h", "port": -1})",
                           R"({"name": "x", "host": "h", "port": 1, "listed": {"input": "1"}})",
                           R"({"name": "x", "host": "h", "port": 1, "listed": {"input": -1}})",
                           R"({"name": "x", "host": "h", "port": 1, "listed": []})",
                           // A price missing would read as $0.
                           R"({"name": "x", "host": "h", "port": 1, "listed": {"input": 1}})",
                           R"({"name": "x", "host": "h", "port": 1, "listed": {"platform": 7,
                               "input": 1, "output": 1, "cache_read": 0, "cache_write": 0}})"}) {
        CAPTURE(pv);
        h.storage.Set(kStorageNamespace, std::string(kSessionKeyPrefix) + "bad",
                      std::string(R"({"turns": [{"model": "m", "pv": )") + pv + "}]}");
        CHECK_THROWS_AS(h.store.Load("bad"), std::runtime_error);
    }
    // RateToJson's own shape reads back, the platform it writes included.
    h.storage.Set(kStorageNamespace, std::string(kSessionKeyPrefix) + "good",
                  R"({"turns": [{"model": "m", "pv": {"name": "x", "host": "h", "port": 1,
                      "listed": {"input": 1, "output": 2, "cache_read": 0, "cache_write": 0,
                                 "platform": "openai"}}}]})");
    const auto good = h.store.Load("good");
    REQUIRE(good.turns.at(0).provider.listed);
    CHECK(good.turns.at(0).provider.listed->output_per_mtok == 2.0);
}

TEST_CASE("a snapshot cached before entries kept their platform is stale",
          "[cost_tracker][pricing]") {
    // Its LiteLLM entries name no platform, so they price no provider: the
    // next start refetches rather than waiting out rates_refresh_days.
    const auto old = FetchedFromJson(
        R"({"fetched_at_unix": 1797552000, "models": {"m": {"input": 1.0}}})");
    REQUIRE(old);
    CHECK(old->fetched_at_unix == 0);
    Rate rate{1.0, 2.0};
    rate.platform = "openai";
    const auto fresh = FetchedFromJson(FetchedToText(FetchedRates{"t", 42, {{"m", rate}}}));
    REQUIRE(fresh);
    CHECK(fresh->fetched_at_unix == 42);
    CHECK(fresh->models.at("m").platform == "openai");
}

TEST_CASE("totals, totals_many and the status bar show a local turn as unpriced",
          "[cost_tracker][pricing][rpc]") {
    Harness h;
    const auto table = h.Table();
    CostSessionObserver observer(h.store, h.in_flight);
    agent::SessionInfo info;
    info.session_id = "s1";
    // $1/Mtok on OpenRouter: 1M tokens is $1. The same id served locally: unknown.
    observer.OnTurnCompleted(info, Summary(kColliding, OpenRouter(), 1000000, 1));
    observer.OnTurnCompleted(info, Summary(kColliding, Local(), 500000, 2));
    // A running round on the local server: unpriced too.
    agent::RoundUsage round;
    round.model = kColliding;
    round.provider = Local();
    round.usage = llm::Usage{1000, 0, 0, 0};
    round.turn = 3;
    observer.OnProviderRound(info, round);

    CostRpcService service(h.store, *table, CostSettings{}, h.in_flight, h.index);
    const auto reply = service.Handle("totals", R"({"session_id": "s1"})");
    REQUIRE(reply.ok);
    const nlohmann::json body = nlohmann::json::parse(reply.payload);
    CHECK(body.at("total_cost") == 1.0);
    CHECK(body.at("total_cost_known") == false);
    CHECK(body.at("unpriced_turns") == 2);
    CHECK(body.at("turns") == 3);
    const auto many = service.Handle("totals_many", R"({"session_ids": ["s1"]})");
    REQUIRE(many.ok);
    const nlohmann::json page = nlohmann::json::parse(many.payload).at("totals").at("s1");
    CHECK(page.at("total_cost_known") == false);
    CHECK(page.at("unpriced_turns") == 2);
    // The status segment: a floor, flagged unpriced -- never the local
    // turns at OpenRouter's price.
    CHECK(client::cost_view::FormatTotals(body).value_or("") == ">= $1.00 (+unpriced)");

    // Only local turns: no figure at all.
    agent::SessionInfo other;
    other.session_id = "s2";
    observer.OnTurnCompleted(other, Summary(kColliding, Local(), 1000, 4));
    const auto local = service.Handle("totals", R"({"session_id": "s2"})");
    REQUIRE(local.ok);
    CHECK(client::cost_view::FormatTotals(nlohmann::json::parse(local.payload)).value_or("") ==
          "cost? (+unpriced)");

    // A configured rate prices it, past turns included.
    table->SetConfigRates(nlohmann::json::parse(R"({"lmstudio/qwen/qwen3.5-9b": {"input": 2.0}})"));
    const nlohmann::json priced =
        nlohmann::json::parse(service.Handle("totals", R"({"session_id": "s1"})").payload);
    CHECK(priced.at("total_cost_known") == true);
    CHECK(priced.at("total_cost").get<double>() == Catch::Approx(2.002));
}

TEST_CASE("one turn's rounds on two providers of one model keep their own prices",
          "[cost_tracker][pricing]") {
    // A mid-turn /model switch between providers serving the same id: each
    // round is priced by its own provider, not by whichever came last.
    Harness h;
    const auto table = h.Table();
    agent::RoundUsage round;
    round.model = kColliding;
    round.usage = llm::Usage{1000000, 0, 0, 0};
    round.turn = 1;
    round.provider = OpenRouter();
    h.in_flight.RecordRound("s1", round);
    round.provider = Local();
    h.in_flight.RecordRound("s1", round);
    // Two unnamed providers on different hosts stay apart too.
    round.provider = Provider("", "https://openrouter.ai/api/v1");
    h.in_flight.RecordRound("s1", round);
    round.provider = Provider("", "http://localhost:9000/v1");
    h.in_flight.RecordRound("s1", round);
    const auto totals = Aggregate("s1", "", h.in_flight.Records("s1"), table->Resolver());
    CHECK(totals.total_turns == 4);
    CHECK(totals.unpriced_turns == 2);
    CHECK(totals.total_cost == Catch::Approx(2.0));
}

TEST_CASE("a budget fails closed on a local model no catalog may price",
          "[cost_tracker][pricing][budget]") {
    Harness h;
    const auto table = h.Table();
    BudgetGate gate(h.store, *table, h.in_flight, h.index, /*max_session_usd=*/5.0);
    const std::vector<agent::RoundUsage> rounds;
    const nlohmann::json options = nlohmann::json::object();
    const auto ask = [&](const agent::RequestProvider& provider) {
        const agent::RoundGateRequest request{
            "s1", "", "s1", 0, kColliding, provider, 1, 1, rounds, 1000, std::nullopt, options};
        return gate.Check(request);
    };
    const auto refused = ask(Local());
    REQUIRE(refused);
    CHECK(refused->code == kRunBudgetUncheckedCode);
    CHECK(refused->reason.find("has no price") != std::string::npos);
    CHECK_FALSE(ask(OpenRouter()));
}

TEST_CASE("a budget prices the running turn's rounds by their own provider",
          "[cost_tracker][pricing][budget]") {
    // The gate sums the turn's rounds itself (observers may lag): a round on
    // a local server whose only price is a provider-qualified rate must be
    // priced by it, not refused as unpriced nor priced at a catalog's rate.
    Harness h;
    const auto table = h.Table(nlohmann::json::parse(R"({"lmstudio/qwen/qwen3.5-9b": {"input": 0}})"));
    BudgetGate gate(h.store, *table, h.in_flight, h.index, /*max_session_usd=*/5.0);
    agent::RoundUsage earlier;
    earlier.model = kColliding;
    earlier.provider = Local();
    earlier.usage = llm::Usage{100000000, 0, 0, 0};  // $100 at OpenRouter's rate, $0 here
    earlier.turn = 1;
    const std::vector<agent::RoundUsage> rounds{earlier};
    const nlohmann::json options = nlohmann::json::object();
    const agent::RoundGateRequest request{
        "s1", "", "s1", 0, kColliding, Local(), 2, 1, rounds, 1000, std::nullopt, options};
    CHECK_FALSE(gate.Check(request));
}
