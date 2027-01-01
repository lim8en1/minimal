// cost-tracker: rate resolution, cost arithmetic, aggregation, the storage
// wrapper, the observer, /cost and the .rpc service. Compiled directly into
// the test binary like every other bundled plugin's pure logic (plugin.cpp,
// the extern "C" entry points, stays out -- the loader tests cover that shape).

#include <arpa/inet.h>
#include <netinet/in.h>
#include <sys/socket.h>
#include <sys/time.h>
#include <unistd.h>

#include <algorithm>
#include <chrono>
#include <functional>
#include <future>
#include <initializer_list>
#include <map>
#include <memory>
#include <mutex>
#include <optional>
#include <string>
#include <string_view>
#include <thread>
#include <utility>
#include <vector>

#include <catch2/catch_approx.hpp>
#include <catch2/catch_test_macros.hpp>
#include <catch2/matchers/catch_matchers_string.hpp>
#include <nlohmann/json.hpp>
#include <sqlite3.h>
#include <spdlog/sinks/base_sink.h>
#include <spdlog/spdlog.h>
#include <sqlite3.h>

#include "commands_core_fixture.hpp"
#include "minimal/common/config_reader.hpp"
#include "cost_command.hpp"
#include "cost_observer.hpp"
#include "cost_settings.hpp"
#include "cost_store.hpp"
#include "minimal/plugins/plugin_refusal.hpp"
#include "minimal/plugins/plugin_storage.hpp"
#include "minimal/lifetime/pending_tasks.hpp"
#include "loopback_http_server.hpp"
#include "minimal/net/body_pipe.hpp"
#include "minimal/testing/temp_dir.hpp"

// tests/ sits beside the include dirs of EVERY bundled plugin, and checklist
// also ships an rpc_service.hpp -- quoted lookup finds that one first. This
// plugin's own headers are reached the same way commands_core_fixture.hpp
// reaches its plugin: a relative path.
#include "../plugins/server/cost-tracker/commit_read.hpp"
#include "../plugins/server/cost-tracker/policy.hpp"
#include "../plugins/server/cost-tracker/rpc_service.hpp"
#include "../plugins/server/cost-tracker/rates_fetch.hpp"
#include "../plugins/server/cost-tracker/rates_refresh.hpp"
#include "../plugins/server/cost-tracker/endpoint.hpp"
#include "../plugins/server/cost-tracker/group_spend.hpp"
#include "../plugins/server/cost-tracker/session_index.hpp"
#include "../plugins/server/cost-tracker/totals_hub.hpp"

using namespace minimal;
using namespace minimal::cost_tracker;
using Status = commands::CommandResult::Status;

namespace {

// Fetched tiers named as their formats are ("openrouter", "litellm",
// "litellm-proxy"); any other name is a LiteLLM-format mirror.
std::vector<FetchedTier> Tiers(std::initializer_list<const char*> names) {
    std::vector<FetchedTier> tiers;
    for (const char* name : names) {
        const std::string text = name;
        tiers.push_back(FetchedTier{text,
                                    text == "openrouter"      ? RateFormat::kOpenRouter
                                    : text == "litellm-proxy" ? RateFormat::kLiteLlmProxy
                                                              : RateFormat::kLiteLlm,
                                    ""});
    }
    return tiers;
}

struct Harness {
    minimal::testing::TempDir dir;
    plugins::PluginStorage storage{dir.path() / "plugin_storage.db"};
    CostStore store{&storage};
    InFlightUsage in_flight;
    SessionIndex index{store};
};

// One-shot loopback HTTP server, the same shape as http_client_test.cpp's
// LoopbackServer: binds an ephemeral 127.0.0.1 port, serves one canned
// response, then stops. Used here to give exactly ONE of the two rate
// sources a real, successful fetch while the other's URL stays unroutable --
// the partial-success shape FetchAndUpdateRates must not collapse to total
// failure.
class LoopbackJsonServer {
public:
    explicit LoopbackJsonServer(std::string json_body, std::chrono::milliseconds delay = {})
        : delay_(delay) {
        listen_fd_ = ::socket(AF_INET, SOCK_STREAM, 0);
        REQUIRE(listen_fd_ >= 0);
        sockaddr_in address{};
        address.sin_family = AF_INET;
        address.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
        address.sin_port = 0;
        REQUIRE(::bind(listen_fd_, reinterpret_cast<sockaddr*>(&address), sizeof(address)) == 0);
        REQUIRE(::listen(listen_fd_, 1) == 0);
        socklen_t length = sizeof(address);
        REQUIRE(::getsockname(listen_fd_, reinterpret_cast<sockaddr*>(&address), &length) == 0);
        port_ = ntohs(address.sin_port);
        thread_ = std::thread([this, body = std::move(json_body)] { Serve(body); });
    }

    ~LoopbackJsonServer() {
        if (listen_fd_ >= 0) {
            // shutdown() first: on Linux, close() alone does not wake a thread
            // blocked in accept(), and the join below would hang forever.
            ::shutdown(listen_fd_, SHUT_RDWR);
            ::close(listen_fd_);
        }
        if (thread_.joinable()) thread_.join();
    }

    std::string url() const { return "http://127.0.0.1:" + std::to_string(port_) + "/x.json"; }

    // The raw request head the server received; waits for the one exchange.
    std::string received() {
        if (thread_.joinable()) thread_.join();
        return request_;
    }

private:
    void Serve(const std::string& body) {
        timeval tv{5, 0};
        (void)::setsockopt(listen_fd_, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof(tv));
        const int fd = ::accept(listen_fd_, nullptr, nullptr);
        if (fd < 0) return;
        std::string request;
        char buffer[4096];
        while (request.find("\r\n\r\n") == std::string::npos) {
            const ssize_t n = ::recv(fd, buffer, sizeof(buffer), 0);
            if (n <= 0) break;
            request.append(buffer, static_cast<std::size_t>(n));
        }
        request_ = request;
        if (delay_.count() > 0) std::this_thread::sleep_for(delay_);
        const std::string response = "HTTP/1.1 200 OK\r\nContent-Type: application/json\r\n"
                                     "Content-Length: " +
                                     std::to_string(body.size()) + "\r\nConnection: close\r\n\r\n" +
                                     body;
        std::size_t sent = 0;
        while (sent < response.size()) {
#ifdef MSG_NOSIGNAL
            const ssize_t n = ::send(fd, response.data() + sent, response.size() - sent, MSG_NOSIGNAL);
#else
            const ssize_t n = ::write(fd, response.data() + sent, response.size() - sent);
#endif
            if (n <= 0) break;
            sent += static_cast<std::size_t>(n);
        }
        ::close(fd);
    }

    int listen_fd_ = -1;
    int port_ = 0;
    std::chrono::milliseconds delay_;
    std::string request_;
    std::thread thread_;
};

RateSourceSettings Source(std::string name, RateFormat format, std::string url,
                          std::string api_key = {}) {
    RateSourceSettings source;
    source.name = std::move(name);
    source.format = format;
    source.url = std::move(url);
    if (!api_key.empty()) source.api_key = common::SecretHandle::Literal(std::move(api_key));
    return source;
}

// The default list's shape on closed ports: no live network in tests.
std::vector<RateSourceSettings> UnroutableSources() {
    return {Source("openrouter", RateFormat::kOpenRouter, "http://127.0.0.1:1/or.json"),
            Source("litellm", RateFormat::kLiteLlm, "http://127.0.0.1:1/x.json")};
}

TurnRecord Turn(const std::string& model, std::int64_t in, std::int64_t out,
                std::int64_t cr = 0, std::int64_t cw = 0, bool reported = true,
                std::int64_t first_seq = -1, std::int64_t last_seq = -1) {
    TurnRecord record;
    record.model = model;
    record.at_unix_ms = 0;
    record.usage = UsageRecord{in, out, cr, cw, reported};
    record.first_seq = first_seq;
    record.last_seq = last_seq;
    return record;
}

}  // namespace

TEST_CASE("a cost rolls up into a child session's launcher, never a minimal run's",
          "[cost_tracker]") {
    // A child session (depth > 0) is part of its launcher's unit; a run its
    // launcher's process started tops its own and rolls up into nothing.
    CHECK(cost_tracker::RollupParentOf("lead", 1) == "lead");
    CHECK(cost_tracker::RollupParentOf("lead", 2) == "lead");
    CHECK(cost_tracker::RollupParentOf("lead", 0).empty());
    CHECK(cost_tracker::RollupParentOf("", 0).empty());
}

TEST_CASE("rate table parsing keeps usable rows and skips junk", "[cost_tracker]") {
    const nlohmann::json table = nlohmann::json::parse(R"({
        "gpt-4o": {"input": 2.5, "output": 10.0, "cache_read": 1.25, "cache_write": 0},
        "cacheless": {"input": 1.0, "output": 2.0},
        "negative": {"input": -1.0, "output": 2.0},
        "partial": {"input": "free", "output": 2.0},
        "not-object": 7
    })");
    const auto rates = ParseRateTable(table);

    // not-object (7) is skipped; the other four survive.
    REQUIRE(rates.size() == 4);
    CHECK(rates.at("gpt-4o").output_per_mtok == 10.0);
    CHECK(rates.at("gpt-4o").cache_read_per_mtok == 1.25);
    // Absent fields are zero -- correct for a model without cache pricing.
    CHECK(rates.at("cacheless").cache_read_per_mtok == 0.0);
    // A negative price and a non-numeric input are absent, not fatal: one bad
    // row must not lose every other model's price.
    CHECK(rates.at("negative").input_per_mtok == 0.0);
    CHECK(rates.at("partial").input_per_mtok == 0.0);
    CHECK(rates.at("partial").output_per_mtok == 2.0);
}

TEST_CASE("a rate row with no input or output price prices nothing, never $0",
          "[cost_tracker][regression]") {
    // A typo'd or note-only row used to parse as an all-zero rate: the model
    // priced as free, its cost "known".
    const nlohmann::json table = nlohmann::json::parse(R"({
        "typo": {"imput": 2.5, "ouput": 10.0},
        "note": {"note": "ask finance"},
        "cache-only": {"cache_read": 1.0},
        "free": {"input": 0, "output": 0}
    })");
    const auto rates = ParseRateTable(table);
    CHECK(rates.count("typo") == 0);
    CHECK(rates.count("note") == 0);
    CHECK(rates.count("cache-only") == 0);
    REQUIRE(rates.count("free") == 1);   // a genuine free tier still is one
    CHECK(rates.at("free").input_per_mtok == 0.0);
}

TEST_CASE("a project path that is not UTF-8 still records its turns",
          "[cost_tracker][regression]") {
    // A strict dump threw on every write of such a session: its cost history
    // stayed empty and its budget under-counted.
    Harness harness;
    const std::string root = std::string("/work/caf") + static_cast<char>(0xE9) + "/repo";
    REQUIRE_NOTHROW(harness.store.AppendTurn("s1", "", root, Turn("m1", 1000, 0)));
    REQUIRE_NOTHROW(harness.store.AppendTurn("s1", "", root, Turn("m1", 1000, 0)));
    const auto history = harness.store.Load("s1");
    CHECK(history.turns.size() == 2);
    CHECK_FALSE(history.project_root.empty());

    FetchedRates snapshot;
    Rate rate;
    rate.input_per_mtok = 1.0;
    rate.output_per_mtok = 2.0;
    snapshot.models["caf" + std::string(1, static_cast<char>(0xE9))] = rate;
    REQUIRE_NOTHROW(harness.store.SetFetchedRates("litellm", snapshot));
    CHECK(harness.store.GetFetchedRates("litellm").has_value());
}

TEST_CASE("LiteLLM ingestion converts per-token to per-mtok and skips the rest",
          "[cost_tracker]") {
    const nlohmann::json document = nlohmann::json::parse(R"({
        "sample_spec": {"max_tokens": 8192},
        "some-model": {"input_cost_per_token": 0.0000025, "output_cost_per_token": 0.00001,
                       "cache_read_input_token_cost": 0.00000125,
                       "cache_creation_input_token_cost": 0.000003125},
        "embedding-only": {"input_cost_per_token": 0.0000001},
        "image-only": {"input_cost_per_image": 3.0}
    })");
    const auto rates = IngestLiteLlmPrices(document);

    REQUIRE(rates.size() == 1);
    // Per-token 0.0000025 == $2.50 per million tokens.
    CHECK(rates.at("some-model").input_per_mtok == 2.5);
    CHECK(rates.at("some-model").output_per_mtok == 10.0);
    CHECK(rates.at("some-model").cache_read_per_mtok == 1.25);
    CHECK(rates.at("some-model").cache_write_per_mtok == 3.125);
}

TEST_CASE("OpenRouter ingestion parses string pricing and skips the rest", "[cost_tracker]") {
    const nlohmann::json document = nlohmann::json::parse(R"({
        "data": [
            {"id": "z-ai/glm-5.3-flash",
             "pricing": {"prompt": "0.00000015", "completion": "0.0000005",
                         "input_cache_read": "0.00000003"}},
            {"id": "free-model", "pricing": {"prompt": "0", "completion": "0"}},
            {"id": "numeric-values", "pricing": {"prompt": 0.0000025, "completion": 0.00001}},
            {"id": "missing-completion", "pricing": {"prompt": "0.1"}},
            {"id": "junk-price", "pricing": {"prompt": "ask", "completion": "0.1"}},
            {"id": "trailing-junk", "pricing": {"prompt": "0.1 USD", "completion": "0.2"}},
            {"id": "negative", "pricing": {"prompt": "-1", "completion": "0.2"}},
            {"id": "no-pricing"},
            {"id": "", "pricing": {"prompt": "0.1", "completion": "0.2"}}
        ],
        "total_count": 9
    })");
    const auto rates = IngestOpenRouterPrices(document);

    REQUIRE(rates.size() == 3);
    // Per-token 0.00000015 == $0.15 per million tokens.
    CHECK(rates.at("z-ai/glm-5.3-flash").input_per_mtok == 0.15);
    CHECK(rates.at("z-ai/glm-5.3-flash").output_per_mtok == 0.5);
    CHECK(rates.at("z-ai/glm-5.3-flash").cache_read_per_mtok == 0.03);
    // A free tier is a genuine $0 rate (usage still reported, so priced).
    CHECK(rates.at("free-model").input_per_mtok == 0.0);
    CHECK(rates.at("numeric-values").input_per_mtok == 2.5);
    CHECK(rates.at("numeric-values").output_per_mtok == 10.0);

    // No "data" array (or a non-array one) is simply an empty table.
    CHECK(IngestOpenRouterPrices(nlohmann::json::parse(R"({"error": "x"})")).empty());
}

TEST_CASE("LiteLLM proxy ingestion reads model_info under model_name, input alone suffices",
          "[cost_tracker]") {
    const nlohmann::json document = nlohmann::json::parse(R"({"data": [
        {"model_name": "full", "model_info": {"input_cost_per_token": 0.000002,
            "output_cost_per_token": 0.000008, "cache_read_input_token_cost": 0.0000005}},
        {"model_name": "free-internal", "model_info": {"input_cost_per_token": 0}},
        {"model_name": "no-input", "model_info": {"output_cost_per_token": 0.000001}},
        {"model_name": "", "model_info": {"input_cost_per_token": 0.000001}},
        {"model_name": "no-info"},
        7
    ]})");
    const auto rates = IngestLiteLlmProxyPrices(document);
    REQUIRE(rates.size() == 2);
    CHECK(rates.at("full").input_per_mtok == 2.0);
    CHECK(rates.at("full").output_per_mtok == 8.0);
    CHECK(rates.at("full").cache_read_per_mtok == 0.5);
    // A zero price from the gateway's own meter is a known (free) rate.
    CHECK(rates.at("free-internal").input_per_mtok == 0.0);
    CHECK(rates.at("free-internal").output_per_mtok == 0.0);
    CHECK(IngestLiteLlmProxyPrices(nlohmann::json::array()).empty());

    // The dispatcher routes each format to its own ingest.
    CHECK(IngestPrices(RateFormat::kLiteLlmProxy, document).size() == 2);
    CHECK(IngestPrices(RateFormat::kOpenRouter, document).empty());
    CHECK(IngestPrices(RateFormat::kLiteLlm, document).empty());
}

namespace {

// What a rates parse came to: each model's rate as its JSON, or the
// exception's message.
std::string RatesOutcome(const std::function<std::map<std::string, Rate>()>& parse) {
    try {
        nlohmann::json out = nlohmann::json::object();
        for (const auto& [model, rate] : parse()) out[model] = RateToJson(rate);
        return out.dump();
    } catch (const std::exception& error) {
        return std::string("threw: ") + error.what();
    }
}

// ParsePrices over `text` read as a download arrives: through a pipe, in
// `piece`-byte chunks.
std::map<std::string, Rate> PricesThroughPipe(RateFormat format, std::string_view text,
                                              std::size_t piece) {
    std::map<std::string, Rate> rates;
    minimal::net::BodyPipe pipe([&](minimal::net::BodyPipe::Iterator first,
                                    minimal::net::BodyPipe::Iterator last) {
        rates = ParsePrices(format, first, last);
    });
    for (std::size_t at = 0; at < text.size(); at += piece) pipe.Feed(text.substr(at, piece));
    pipe.Finish();
    return rates;
}

// A LiteLLM-shaped catalog of `entries` entries, each with the members
// ingestion skips as well as the ones it reads, and an OpenRouter-shaped and
// a proxy-shaped list of as many rows.
std::vector<std::string> SyntheticRateDocuments(int entries) {
    nlohmann::json litellm = {{"sample_spec", {{"max_tokens", 1}, {"mode", "chat"}}}};
    nlohmann::json openrouter = {{"data", nlohmann::json::array()}, {"total_count", entries}};
    nlohmann::json proxy = {{"data", nlohmann::json::array()}};
    for (int i = 0; i < entries; ++i) {
        std::string id = "vendor/model-";
        id += std::to_string(i);
        const double price = 1e-7 * (i + 1);
        nlohmann::json entry = {{"max_tokens", 8192}, {"max_input_tokens", 200000},
                                {"input_cost_per_token", price},
                                {"output_cost_per_token", 4 * price},
                                {"litellm_provider", i % 3 == 0 ? "openai" : "anthropic"},
                                {"mode", "chat"}, {"supports_vision", true},
                                {"supported_regions", {"global", "us"}}};
        if (i % 4 == 0) entry["cache_read_input_token_cost"] = price / 10;
        if (i % 9 == 0) entry.erase("output_cost_per_token");
        litellm[id] = entry;
        openrouter["data"].push_back(
            {{"id", id}, {"name", "A model"}, {"architecture", {{"modality", "text->text"}}},
             {"pricing", {{"prompt", std::to_string(price)}, {"completion", "0.000002"},
                          {"input_cache_read", i % 2 == 0 ? "0.0000001" : "x"}}}});
        proxy["data"].push_back({{"model_name", id}, {"model_info", entry}});
    }
    return {litellm.dump(), openrouter.dump(), proxy.dump()};
}

}  // namespace

TEST_CASE("rates: the streamed parse ingests what the DOM parse ingested",
          "[cost_tracker][invariant]") {
    std::vector<std::string> texts = SyntheticRateDocuments(60);
    for (const char* text : {
             // The ingestion tests' documents.
             R"({"sample_spec": {"max_tokens": 8192},
                 "some-model": {"input_cost_per_token": 0.0000025, "output_cost_per_token": 0.00001,
                                "cache_read_input_token_cost": 0.00000125,
                                "cache_creation_input_token_cost": 0.000003125},
                 "embedding-only": {"input_cost_per_token": 0.0000001},
                 "image-only": {"input_cost_per_image": 3.0}})",
             R"({"data": [
                 {"id": "z-ai/glm-5.3-flash", "pricing": {"prompt": "0.00000015",
                  "completion": "0.0000005", "input_cache_read": "0.00000003"}},
                 {"id": "free-model", "pricing": {"prompt": "0", "completion": "0"}},
                 {"id": "numeric-values", "pricing": {"prompt": 0.0000025, "completion": 0.00001}},
                 {"id": "missing-completion", "pricing": {"prompt": "0.1"}},
                 {"id": "junk-price", "pricing": {"prompt": "ask", "completion": "0.1"}},
                 {"id": "negative", "pricing": {"prompt": "-1", "completion": "0.2"}},
                 {"id": "no-pricing"},
                 {"id": "", "pricing": {"prompt": "0.1", "completion": "0.2"}}],
                 "total_count": 9})",
             R"({"data": [
                 {"model_name": "full", "model_info": {"input_cost_per_token": 0.000002,
                  "output_cost_per_token": 0.000008, "cache_read_input_token_cost": 0.0000005}},
                 {"model_name": "free-internal", "model_info": {"input_cost_per_token": 0}},
                 {"model_name": "no-input", "model_info": {"output_cost_per_token": 0.000001}},
                 {"model_name": "", "model_info": {"input_cost_per_token": 0.000001}},
                 {"model_name": "no-info"}, 7]})",
             // Not a rates document, and not JSON.
             "[]", "5", "null", "{}", R"({"error": "x"})", "", "{", R"({"a": 1,})",
             R"({"data": []} x)", "{\"a\": \"\xff\"}",
             R"([{"m": {"input_cost_per_token": 1, "output_cost_per_token": 1}}])",
             R"([{"data": [{"id": "m", "model_name": "m", "pricing": {"prompt": "1", "completion": "1"},
                  "model_info": {"input_cost_per_token": 1}}]}])",
             // A name given twice is the second, whatever either is.
             R"({"m": {"input_cost_per_token": 1, "output_cost_per_token": 1}, "m": 5})",
             R"({"m": 5, "m": {"input_cost_per_token": 1, "output_cost_per_token": 2}})",
             R"({"m": {"input_cost_per_token": 1, "output_cost_per_token": 1},
                 "m": {"input_cost_per_token": 3, "output_cost_per_token": 4, "litellm_provider": 7}})",
             R"({"data": [{"id": "a", "pricing": {"prompt": "1", "completion": "1"}}],
                 "data": [{"id": "b", "pricing": {"prompt": "2", "completion": "2"}}]})",
             R"({"data": [{"model_name": "a", "model_info": {"input_cost_per_token": 1}}],
                 "data": {"x": {"model_name": "b", "model_info": {"input_cost_per_token": 1}}}})",
             R"({"data": [{"id": "a", "pricing": {"prompt": "1", "completion": "1"}}], "data": 5})",
             // A row named twice: the first prices it.
             R"({"data": [{"id": "a", "pricing": {"prompt": "1", "completion": "1"}},
                          {"pricing": {"prompt": "2", "completion": "2"}, "id": "a"}]})",
             // Prices of every type, and out of range.
             R"({"a": {"input_cost_per_token": "1", "output_cost_per_token": 1},
                 "b": {"input_cost_per_token": 1e400, "output_cost_per_token": 1},
                 "c": {"input_cost_per_token": -0.0, "output_cost_per_token": 18446744073709551615},
                 "d": {"input_cost_per_token": true, "output_cost_per_token": null},
                 "e": {"input_cost_per_token": [1], "output_cost_per_token": {"x": 1}}})",
             // Rows where the list is not, nested deep, or nested in rows.
             R"({"x": {"data": [{"id": "a", "pricing": {"prompt": "1", "completion": "1"}}]},
                 "data": [[{"id": "b", "pricing": {"prompt": "1", "completion": "1"}}],
                          {"id": "c", "pricing": {"prompt": "1", "completion": "1"},
                           "deep": [[[[{"id": "d", "pricing": {"prompt": "1", "completion": "1"}}]]]]},
                          {"model_name": "e", "model_info": {"input_cost_per_token": 1,
                           "deep": {"a": [{"b": {"c": [1, 2, {"d": 3}]}}]}}}]})",
             R"({"m": {"input_cost_per_token": 1, "output_cost_per_token": 1,
                       "deep": [[[[{"input_cost_per_token": 5}]]]], "nested": {"m": {"x": {}}}}})",
         }) {
        texts.emplace_back(text);
    }
    for (const auto& text : texts) {
        CAPTURE(text);
        for (const auto format :
             {RateFormat::kLiteLlm, RateFormat::kOpenRouter, RateFormat::kLiteLlmProxy}) {
            CAPTURE(RateFormatName(format));
            const auto dom = RatesOutcome(
                [&] { return IngestPrices(format, nlohmann::json::parse(text)); });
            const auto streamed = RatesOutcome([&] { return ParsePrices(format, text); });
            CHECK(streamed == dom);
            // Read as a download arrives: chunks that end inside tokens.
            for (const std::size_t piece : {std::size_t{7}, std::size_t{4096}}) {
                CAPTURE(piece);
                CHECK(RatesOutcome([&] { return PricesThroughPipe(format, text, piece); }) == dom);
            }
        }
    }
    // The synthetic documents price what they list, each in its own format.
    CHECK(ParsePrices(RateFormat::kLiteLlm, texts[0]).size() == 53);
    CHECK(ParsePrices(RateFormat::kOpenRouter, texts[1]).size() == 60);
    CHECK(ParsePrices(RateFormat::kLiteLlmProxy, texts[2]).size() == 60);
}

namespace {

// The cached snapshot as it was read before it was read model by model: the
// whole document's DOM, then its models object.
std::string DomSnapshotOutcome(const std::string& text) {
    nlohmann::json document;
    try {
        document = nlohmann::json::parse(text);
    } catch (const std::exception&) {
        return "nullopt";
    }
    if (!document.is_object()) return "nullopt";
    const auto models = document.find("models");
    if (models == document.end() || !models->is_object()) return "nullopt";
    std::int64_t unix_at = 0;
    if (const auto at = document.find("fetched_at_unix");
        at != document.end() && at->is_number_integer()) {
        unix_at = at->get<std::int64_t>();
    }
    const auto schema = document.find("schema");
    if (schema == document.end() || !schema->is_number_integer() ||
        schema->get<std::int64_t>() < 2) {
        unix_at = 0;
    }
    const auto at = document.find("fetched_at");
    const bool has_at = at != document.end() && at->is_string();
    nlohmann::json out = {{"at", has_at ? *at : nlohmann::json("")},
                          {"unix", unix_at},
                          {"models", nlohmann::json::object()}};
    for (const auto& [model, rate] : ParseRateTable(*models)) {
        out["models"][model] = RateToJson(rate);
    }
    return out.dump();
}

std::string SnapshotOutcome(const std::string& text) {
    const auto rates = FetchedFromJson(text);
    if (!rates) return "nullopt";
    nlohmann::json out = {{"at", rates->fetched_at}, {"unix", rates->fetched_at_unix},
                          {"models", nlohmann::json::object()}};
    for (const auto& [model, rate] : rates->models) out["models"][model] = RateToJson(rate);
    return out.dump();
}

}  // namespace

TEST_CASE("fetched-rates blob: read model by model, as the whole document's DOM read it",
          "[cost_tracker][invariant]") {
    FetchedRates written;
    written.fetched_at = "2026-08-31T00:00:00Z";
    written.fetched_at_unix = 1780000000;
    written.models = ParsePrices(RateFormat::kLiteLlm, SyntheticRateDocuments(40)[0]);
    std::vector<std::string> texts = {FetchedToText(written)};
    for (const char* text : {
             "", "{", "[]", "5", "{}", R"({"models": []})", R"({"models": 5})",
             R"({"models": {}} x)", R"([{"models": {"m": {"input": 1}}}])",
             R"({"schema": 2, "fetched_at": "x", "fetched_at_unix": 7,
                 "models": {"m": {"input": 1, "output": 2, "platform": "p"}, "n": {"imput": 1},
                            "o": 5, "p": [{"input": 1}], "q": {"input": -1, "output": "2"}}})",
             R"({"schema": 1, "fetched_at_unix": 7, "fetched_at": 3,
                 "models": {"m": {"input": 1}}})",
             // A name given twice is the second, whatever either is.
             R"({"models": {"m": {"input": 1}, "m": {"output": 2}}})",
             R"({"models": {"m": {"input": 1}, "m": 5}})",
             R"({"models": {"m": {"input": 1}}, "models": {"n": {"input": 2}}})",
             R"({"models": {"m": {"input": 1}}, "models": [{"n": {"input": 2}}]})",
             // Models anywhere but the root's models object are no models.
             R"({"other": {"m": {"input": 1}}, "models": {"n": {"input": 2,
                 "deep": [[[{"m": {"input": 3}}]]], "more": {"x": {"input": 4}}}}})",
         }) {
        texts.emplace_back(text);
    }
    for (const auto& text : texts) {
        CAPTURE(text);
        CHECK(SnapshotOutcome(text) == DomSnapshotOutcome(text));
    }
    // A model id that is not UTF-8 is replaced, never a blob the next start
    // cannot read.
    FetchedRates odd;
    odd.models["caf\xe9"] = Rate{1.0, 2.0, 0.0, 0.0};
    const auto read = FetchedFromJson(FetchedToText(odd));
    REQUIRE(read);
    CHECK(read->models.size() == 1);
}

TEST_CASE("fetched-rates blob round-trips and rejects corruption", "[cost_tracker]") {
    FetchedRates rates;
    rates.fetched_at = "2026-08-31T00:00:00Z";
    rates.fetched_at_unix = 1780000000;
    rates.models["m1"] = Rate{1.0, 2.0, 0.5, 0.0};
    const auto decoded = FetchedFromJson(FetchedToText(rates));

    REQUIRE(decoded);
    CHECK(decoded->fetched_at == "2026-08-31T00:00:00Z");
    CHECK(decoded->fetched_at_unix == 1780000000);
    REQUIRE(decoded->models.count("m1") == 1);
    CHECK(decoded->models.at("m1").output_per_mtok == 2.0);

    CHECK(!FetchedFromJson("not json"));
    CHECK(!FetchedFromJson(R"([])"));
    CHECK(!FetchedFromJson(R"({"fetched_at": "x"})"));

    // The machine timestamp is optional: a blob written before it existed
    // decodes with the struct's 0 -- which the staleness gate reads as stale,
    // so an old cache always triggers one refresh rather than pinning.
    const auto legacy = FetchedFromJson(
        R"({"fetched_at": "2026-08-31T00:00:00Z", "models": {"m1": {"input": 1.0, "output": 2.0}}})");
    REQUIRE(legacy);
    CHECK(legacy->fetched_at_unix == 0);
    CHECK(legacy->models.at("m1").input_per_mtok == 1.0);
}

TEST_CASE("cost arithmetic bills every tier and refuses unreported usage",
          "[cost_tracker][invariant]") {
    const Rate rate{2.0, 8.0, 0.5, 12.5};
    // 1M in, 0.5M out, 0.25M cache-read, 0.1M cache-write:
    CHECK(CostFor(rate, UsageRecord{1000000, 500000, 250000, 100000, true}) == 2.0 + 4.0 + 0.125 + 1.25);
    // THE HONESTY RULE: all-zero reported usage is the known proxy gap -- a
    // missing price is not a price of zero.
    CHECK(CostFor(rate, UsageRecord{0, 0, 0, 0, false}) == 0.0);
}

TEST_CASE("aggregation groups per model and keeps unpriced turns honest",
          "[cost_tracker][invariant]") {
    const std::vector<TurnRecord> turns = {
        Turn("m1", 1000000, 0),             // priced: $2
        Turn("m1", 1000000, 0),             // priced: $2
        Turn("m2", 1000000, 1000000),       // no rate: unpriced
        Turn("m3", 1000000, 0, 0, 0, false) // unreported: unpriced
    };
    const auto totals = Aggregate("s1", "", turns, [](const PricedProvider&, const std::string& model) {
        return model == "m1" ? std::optional<Rate>{Rate{2.0, 8.0}} : std::nullopt;
    });

    REQUIRE(totals.models.size() == 3);
    CHECK(totals.models[0].model == "m1");
    CHECK(totals.models[0].turns == 2);
    CHECK(totals.models[0].cost == 4.0);
    CHECK(totals.models[0].cost_known);
    CHECK(totals.models[1].model == "m2");
    CHECK(totals.models[1].unpriced_turns == 1);
    CHECK(!totals.models[1].cost_known);
    CHECK(totals.models[2].turns == 1);
    CHECK(totals.models[2].unpriced_turns == 1);
    // Total cost covers priced turns only; the flag says the number is partial.
    CHECK(totals.total_cost == 4.0);
    CHECK(!totals.total_cost_known);
    CHECK(totals.total_turns == 4);
    CHECK(totals.unpriced_turns == 2);
}

TEST_CASE("switching models mid-session sums re-visited and distinct models correctly",
          "[cost_tracker][invariant]") {
    // by_model is keyed by model id, not by "the current model" or a
    // contiguous run -- so a session that goes cloud(A) -> local(B) ->
    // cloud(A) again must fold both A runs into ONE bucket (not lose the
    // first), and cloud(A) -> local(B) -> cloud(C) must keep A and C as
    // separate priced buckets that both contribute to total_cost. Order
    // and interleaving must not matter.
    const std::vector<TurnRecord> revisited = {
        Turn("cloud-a", 1000000, 0),               // priced: $2
        Turn("local-b", 1000000, 1000000, 0, 0, false),  // unreported: unpriced
        Turn("cloud-a", 1000000, 0),               // priced: $2, SAME model again
    };
    const auto resolve_a_only = [](const PricedProvider&, const std::string& model) {
        return model == "cloud-a" ? std::optional<Rate>{Rate{2.0, 8.0}} : std::nullopt;
    };
    const auto revisited_totals = Aggregate("s1", "", revisited, resolve_a_only);
    REQUIRE(revisited_totals.models.size() == 2);  // one bucket per DISTINCT model, not per run
    const auto& a_bucket = revisited_totals.models[0].model == "cloud-a" ? revisited_totals.models[0]
                                                                         : revisited_totals.models[1];
    CHECK(a_bucket.turns == 2);
    CHECK(a_bucket.cost == 4.0);   // both runs' $2 summed into the one bucket
    CHECK(a_bucket.cost_known);
    CHECK(revisited_totals.total_cost == 4.0);
    CHECK_FALSE(revisited_totals.total_cost_known);  // local-b's unpriced turn still taints it

    const std::vector<TurnRecord> two_clouds = {
        Turn("cloud-a", 1000000, 0),                     // priced: $2
        Turn("local-b", 1000000, 1000000, 0, 0, false),  // unreported: unpriced
        Turn("cloud-c", 1000000, 0),                     // priced: $3, a DIFFERENT model
    };
    const auto resolve_a_and_c = [](const PricedProvider&, const std::string& model) -> std::optional<Rate> {
        if (model == "cloud-a") return Rate{2.0, 8.0};
        if (model == "cloud-c") return Rate{3.0, 8.0};
        return std::nullopt;
    };
    const auto two_cloud_totals = Aggregate("s1", "", two_clouds, resolve_a_and_c);
    REQUIRE(two_cloud_totals.models.size() == 3);
    // total_cost is A's $2 + C's $3, regardless of the unpriced leg between them.
    CHECK(two_cloud_totals.total_cost == 5.0);
    CHECK_FALSE(two_cloud_totals.total_cost_known);
}

TEST_CASE("the config tier swaps live; the other tiers stay", "[cost_tracker]") {
    Harness harness;
    RateSources sources;
    sources.bundled_models = nlohmann::json::parse(R"({"m": {"input": 1.0, "output": 1.0}})");
    sources.config_rates = nlohmann::json::parse(R"({"m": {"input": 100.0, "output": 100.0}})");
    RateTable table(sources, &harness.storage);
    REQUIRE(table.Resolve({}, "m")->input_per_mtok == 100.0);

    table.SetConfigRates(nlohmann::json::parse(R"({"m": {"input": 50.0, "output": 50.0}})"));
    CHECK(table.Resolve({}, "m")->input_per_mtok == 50.0);
    table.SetConfigRates(nlohmann::json::object());  // the override removed
    CHECK(table.Resolve({}, "m")->input_per_mtok == 1.0);  // the bundled tier shows through
}

TEST_CASE("rate resolution is config > fetched sources in list order > bundled",
          "[cost_tracker][invariant]") {
    Harness harness;
    harness.store.SetFetchedRates("litellm", FetchedRates{
        "t", 0, {{"m", Rate{10.0, 10.0}}, {"only-litellm", Rate{7.0, 7.0}}}});
    harness.store.SetFetchedRates("openrouter", FetchedRates{
        "t", 0, {{"m", Rate{20.0, 20.0}}, {"only-openrouter", Rate{30.0, 30.0}}}});

    RateSources sources;
    sources.fetched_sources = Tiers({"openrouter", "litellm"});
    sources.bundled_models = nlohmann::json::parse(R"({"m": {"input": 1.0, "output": 1.0}})");
    sources.config_rates = nlohmann::json::parse(R"({"m": {"input": 100.0, "output": 100.0}})");
    RateTable table(sources, &harness.storage);
    table.RefreshFetched();

    REQUIRE(table.Resolve({}, "m"));
    CHECK(table.Resolve({}, "m")->input_per_mtok == 100.0);
    // A slug both snapshots carry resolves to the earlier source's price.
    sources.config_rates = nlohmann::json::object();
    RateTable no_config(sources, &harness.storage);
    no_config.RefreshFetched();
    REQUIRE(no_config.Resolve({}, "m"));
    CHECK(no_config.Resolve({}, "m")->input_per_mtok == 20.0);
    REQUIRE(no_config.Resolve({}, "only-openrouter"));
    CHECK(no_config.Resolve({}, "only-openrouter")->input_per_mtok == 30.0);
    REQUIRE(no_config.Resolve({}, "only-litellm"));
    CHECK(no_config.Resolve({}, "only-litellm")->input_per_mtok == 7.0);
    CHECK(!no_config.Resolve({}, "absolutely-unknown"));

    // The store write a later process makes is picked up by RefreshFetched --
    // the snapshot outranking the stale bundled copy is what makes fetching
    // useful without a restart.
    sources.config_rates = nlohmann::json::object();
    RateTable reload(sources, &harness.storage);
    reload.RefreshFetched();
    REQUIRE(reload.Resolve({}, "m"));
    CHECK(reload.Resolve({}, "m")->input_per_mtok == 20.0);

    // One corrupt snapshot blob clears only ITS tier: the LiteLLM data must
    // survive a corrupt OpenRouter blob (and vice versa).
    harness.storage.Set("cost-tracker", "rates/fetched/openrouter", "{not json");
    RateTable with_corrupt(sources, &harness.storage);
    with_corrupt.RefreshFetched();
    REQUIRE(with_corrupt.Resolve({}, "only-litellm"));
    CHECK(with_corrupt.Resolve({}, "only-litellm")->input_per_mtok == 7.0);
    CHECK(!with_corrupt.Resolve({}, "only-openrouter"));

    // Reordering the list reorders the tiers; a source no longer listed is
    // not consulted even though its snapshot is still stored.
    harness.store.SetFetchedRates("openrouter", FetchedRates{
        "t", 0, {{"m", Rate{20.0, 20.0}}, {"only-openrouter", Rate{30.0, 30.0}}}});
    sources.fetched_sources = Tiers({"litellm", "openrouter"});
    RateTable reordered(sources, &harness.storage);
    reordered.RefreshFetched();
    CHECK(reordered.Resolve({}, "m")->input_per_mtok == 10.0);
    sources.fetched_sources = Tiers({"litellm"});
    RateTable dropped(sources, &harness.storage);
    dropped.RefreshFetched();
    CHECK(!dropped.Resolve({}, "only-openrouter"));
}

TEST_CASE("a storage error on refresh keeps the previous prices instead of throwing",
          "[cost_tracker][rates_refresh]") {
    // Regression: RefreshFetched let a SQLite error escape -- out of the
    // registration hook (a Fatal for the bundled plugin) and out of the
    // refresh worker's thread body (std::terminate).
    Harness harness;
    harness.store.SetFetchedRates("openrouter",
                                  FetchedRates{"t", 42, {{"m", Rate{20.0, 20.0}}}});
    RateSources sources;
    sources.fetched_sources = Tiers({"openrouter"});
    RateTable table(sources, &harness.storage);
    table.RefreshFetched();
    REQUIRE(table.Resolve({}, "m"));
    // The startup gate reads the headers this parse already produced.
    const auto headers = table.FetchedHeaders({"openrouter"});
    REQUIRE(headers);
    REQUIRE(headers->size() == 1);
    REQUIRE(headers->front());
    CHECK(headers->front()->fetched_at_unix == 42);
    CHECK(headers->front()->models.empty());
    CHECK_FALSE(table.FetchedHeaders({"litellm"}));

    // Break the store under the open connection: every read now fails.
    sqlite3* raw = nullptr;
    REQUIRE(sqlite3_open((harness.dir.path() / "plugin_storage.db").c_str(), &raw) == SQLITE_OK);
    REQUIRE(sqlite3_exec(raw, "DROP TABLE plugin_kv;", nullptr, nullptr, nullptr) == SQLITE_OK);
    sqlite3_close(raw);
    REQUIRE_THROWS(harness.storage.Get("cost-tracker", "rates/fetched/openrouter"));

    REQUIRE_NOTHROW(table.RefreshFetched());
    REQUIRE(table.Resolve({}, "m"));
    CHECK(table.Resolve({}, "m")->input_per_mtok == 20.0);
    REQUIRE(table.FetchedHeaders({"openrouter"}));
    CHECK(table.FetchedHeaders({"openrouter"})->front()->fetched_at_unix == 42);
}

TEST_CASE("the store round-trips history and pins the parent", "[cost_tracker]") {
    Harness harness;
    harness.store.AppendTurn("s1", "root", "", Turn("m1", 10, 5, 2, 1, true));
    harness.store.AppendTurn("s1", "root", "", Turn("m1", 0, 0, 0, 0, false));

    const auto history = harness.store.Load("s1");
    CHECK(history.parent_session_id == "root");
    REQUIRE(history.turns.size() == 2);
    CHECK(history.turns[0].usage.input_tokens == 10);
    CHECK(history.turns[0].usage.cache_write_tokens == 1);
    CHECK(history.turns[1].usage.usage_reported == false);

    // The parent is pinned by the first turn: SessionInfo repeats it, and the
    // blob must not flip-flop if a later payload ever carried a different one.
    harness.store.AppendTurn("s1", "different", "", Turn("m1", 1, 1));
    CHECK(harness.store.Load("s1").parent_session_id == "root");

    const auto ids = harness.store.SessionIds();
    REQUIRE(ids.size() == 1);
    CHECK(ids[0] == "s1");

    CHECK(harness.store.Load("missing").turns.empty());
}

TEST_CASE("the store degrades with null storage and throws on corruption",
          "[cost_tracker]") {
    CostStore orphan(nullptr);
    CHECK(!orphan.available());
    // A no-op append, not a crash: recording must survive a host without the
    // storage seam.
    orphan.AppendTurn("s1", "", "", Turn("m", 1, 1));
    CHECK(orphan.Load("s1").turns.empty());
    CHECK(orphan.SessionIds().empty());
    CHECK(!orphan.GetFetchedRates("litellm"));

    Harness harness;
    harness.storage.Set("cost-tracker", "sessions/s1", "{not json");
    CHECK_THROWS_AS(harness.store.Load("s1"), std::runtime_error);
}

TEST_CASE("a wrong-typed stored field throws instead of decoding to a default",
          "[cost_tracker][invariant]") {
    // A string token count used to decode as 0 tokens (priced $0), and a
    // non-array "turns" as no turns -- after which the next AppendTurn
    // rewrote the blob with only the new turn. Both are corruption: they
    // throw, as the header promises. Absent fields stay tolerated.
    Harness harness;
    harness.storage.Set("cost-tracker", "sessions/s1",
                        R"({"turns":[{"model":"m","in":"500","out":10,"reported":true}]})");
    CHECK_THROWS_WITH(harness.store.Load("s1"), Catch::Matchers::ContainsSubstring("\"in\""));
    harness.storage.Set("cost-tracker", "sessions/s2", R"({"turns":[{"model":"m","reported":1}]})");
    CHECK_THROWS_AS(harness.store.Load("s2"), std::runtime_error);
    harness.storage.Set("cost-tracker", "sessions/s3", R"({"turns":{"0":{"model":"m"}}})");
    CHECK_THROWS_WITH(harness.store.Load("s3"),
                      Catch::Matchers::ContainsSubstring("\"turns\""));
    CHECK_THROWS(harness.store.AppendTurn("s3", "", "", Turn("m", 1, 1)));
    CHECK(harness.storage.Get("cost-tracker", "sessions/s3") ==
          std::optional<std::string>(R"({"turns":{"0":{"model":"m"}}})"));

    harness.storage.Set("cost-tracker", "sessions/s5", R"({"parent_session_id":42,"turns":[]})");
    CHECK_THROWS_WITH(harness.store.Load("s5"),
                      Catch::Matchers::ContainsSubstring("\"parent_session_id\""));

    // An integer past int64 is corruption too: the promised runtime_error,
    // never a library exception nor a value wrapped negative.
    harness.storage.Set("cost-tracker", "sessions/s6",
                        R"({"turns":[{"model":"m","at":18446744073709551615}]})");
    CHECK_THROWS_WITH(harness.store.Load("s6"), Catch::Matchers::ContainsSubstring("\"at\""));

    harness.storage.Set("cost-tracker", "sessions/s4", R"({"turns":[{"model":"m","in":7}]})");
    const auto sparse = harness.store.Load("s4");
    REQUIRE(sparse.turns.size() == 1);
    CHECK(sparse.turns[0].usage.input_tokens == 7);
}

TEST_CASE("negative token counts in a stored blob clamp to zero on decode",
          "[cost_tracker][invariant]") {
    // DecodeTurn accepted any integer: a corrupt (or hostile) blob with
    // negative tokens poisoned the totals. Fields clamp at zero on decode.
    Harness harness;
    harness.storage.Set(
        "cost-tracker", "sessions/s1",
        R"({"turns":[{"model":"m","in":-500,"out":-10,"cr":-1,"cw":-1,"reported":true}]})");
    const auto history = harness.store.Load("s1");
    REQUIRE(history.turns.size() == 1);
    CHECK(history.turns[0].usage.input_tokens == 0);
    CHECK(history.turns[0].usage.output_tokens == 0);
    CHECK(history.turns[0].usage.cache_read_tokens == 0);
    CHECK(history.turns[0].usage.cache_write_tokens == 0);
}

TEST_CASE("AppendTurn refuses an empty session id instead of storing under a degenerate key",
          "[cost_tracker][invariant]") {
    Harness harness;
    CHECK_THROWS_AS(harness.store.AppendTurn("", "", "", Turn("m", 1, 1)), std::runtime_error);
    CHECK(harness.store.SessionIds().empty());
}

TEST_CASE("the observer records turns with zero-usage honesty", "[cost_tracker]") {
    Harness harness;
    CostSessionObserver observer(harness.store, harness.in_flight);

    agent::SessionInfo info;
    info.session_id = "s1";
    info.launched_by_session_id = "root";
    info.depth = 1;
    info.project_root = "/work/repo";

    agent::TurnSummary good;
    good.model = "gpt-4o";
    // The turn's ACROSS-rounds sum is what gets priced, not the last round's
    // occupancy-shaped count.
    good.turn_usage = llm::Usage{100, 50, 20, 10};
    observer.OnTurnCompleted(info, good);

    agent::TurnSummary failed;  // StopReason::Unknown, zero usage: the failure shape
    failed.model = "gpt-4o";
    failed.turn_usage_fully_reported = false;   // a failed turn's sum is a floor
    observer.OnTurnCompleted(info, failed);

    // A turn that sent no request (zero usage, nothing unreported: a gate
    // refused its first request) billed nothing, and records nothing.
    agent::TurnSummary refused;
    refused.model = "gpt-4o";
    refused.stop_reason = llm::StopReason::Guarded;
    observer.OnTurnCompleted(info, refused);

    const auto history = harness.store.Load("s1");
    REQUIRE(history.parent_session_id == "root");
    CHECK(history.project_root == "/work/repo");   // forwarded for project scopes
    REQUIRE(history.turns.size() == 2);
    CHECK(history.turns[0].model == "gpt-4o");
    CHECK(history.turns[0].usage.input_tokens == 100);
    CHECK(history.turns[0].usage.usage_reported);
    CHECK(!history.turns[1].usage.usage_reported);
}

TEST_CASE("the observer prices the whole turn, not the last round", "[cost_tracker]") {
    // A multi-round turn bills every round -- each is a separate provider
    // request. TurnSummary::usage is the LAST round's count (occupancy
    // semantics); pricing that would drop rounds 1..n-1 from the bill.
    Harness harness;
    CostSessionObserver observer(harness.store, harness.in_flight);

    agent::SessionInfo info;
    info.session_id = "s1";
    agent::TurnSummary multi;
    multi.model = "gpt-4o";
    multi.usage = llm::Usage{3000, 30, 0, 0};  // the last round only
    multi.turn_usage = llm::Usage{1000 + 2000 + 3000, 10 + 20 + 30, 0, 0};
    observer.OnTurnCompleted(info, multi);

    const auto history = harness.store.Load("s1");
    REQUIRE(history.turns.size() == 1);
    CHECK(history.turns[0].usage.input_tokens == 6000);
    CHECK(history.turns[0].usage.output_tokens == 60);
    CHECK(history.turns[0].usage.usage_reported);
}

TEST_CASE("a turn with any unreported round prices its reported rounds as a floor",
          "[cost_tracker][invariant]") {
    // The zero-usage fallback mirrors its bytes/4 estimate into the usage
    // fields so the status bar can render; an estimated ROUND makes the
    // turn's summed count a lower bound. The reported rounds were billed: a
    // 500-round turn is not "unknown" because one round fell into the gap.
    // Priced, flagged partial, and the total says it is a floor.
    Harness harness;
    CostSessionObserver observer(harness.store, harness.in_flight);

    agent::SessionInfo info;
    info.session_id = "s1";

    agent::TurnSummary partial;
    partial.model = "gpt-4o";
    partial.turn_usage = llm::Usage{1'000'000, 0, 0, 0};  // only the reported rounds' sum
    partial.turn_usage_fully_reported = false;
    observer.OnTurnCompleted(info, partial);

    const auto history = harness.store.Load("s1");
    REQUIRE(history.turns.size() == 1);
    CHECK(history.turns[0].usage.usage_reported);
    CHECK(history.turns[0].usage.usage_partial);
    const auto totals = Aggregate("s1", "", history.turns,
                                  [](const PricedProvider&, const std::string&) {
                                      return std::optional<Rate>{Rate{2.0, 8.0}};
                                  });
    CHECK(totals.models[0].partial_turns == 1);
    CHECK(totals.models[0].unpriced_turns == 0);
    CHECK(totals.models[0].cost == 2.0);
    CHECK(!totals.models[0].cost_known);
    CHECK(totals.total_cost == 2.0);
    CHECK(!totals.total_cost_known);
    CHECK(totals.partial_turns == 1);
    CHECK(FormatSessionTotals(totals).find(">= $2.0000") != std::string::npos);
}

TEST_CASE("a failed turn's billed rounds price as a floor; a first-request failure stays unknown",
          "[cost_tracker][invariant]") {
    // The shape Session reports after a turn threw (AgentLoop::TakeFailedTurn):
    // the rounds it billed, never claimed whole. A quota refusal after 3,991
    // rounds once recorded {"model":"","in":0,...} -- $0 for ~$63 of spend.
    Harness harness;
    CostSessionObserver observer(harness.store, harness.in_flight);
    agent::SessionInfo info;
    info.session_id = "s1";

    agent::TurnSummary failed;
    failed.model = "gpt-4o";
    failed.stop_reason = llm::StopReason::Unknown;
    failed.turn_usage = llm::Usage{2'000'000, 500'000, 0, 0};
    failed.turn_usage_fully_reported = false;
    observer.OnTurnCompleted(info, failed);

    agent::TurnSummary failed_first;  // failed before any response: nothing billed that we know of
    failed_first.model = "gpt-4o";
    failed_first.turn_usage_fully_reported = false;
    observer.OnTurnCompleted(info, failed_first);

    const auto history = harness.store.Load("s1");
    REQUIRE(history.turns.size() == 2);
    CHECK(history.turns[0].model == "gpt-4o");
    CHECK(history.turns[0].usage.usage_reported);
    CHECK(history.turns[0].usage.usage_partial);
    CHECK_FALSE(history.turns[1].usage.usage_reported);
    const auto totals = Aggregate("s1", "", history.turns,
                                  [](const PricedProvider&, const std::string&) {
                                      return std::optional<Rate>{Rate{2.0, 8.0}};
                                  });
    CHECK(totals.total_cost == 2.0 * 2 + 8.0 * 0.5);
    CHECK(!totals.total_cost_known);
    CHECK(totals.partial_turns == 1);
    CHECK(totals.unpriced_turns == 1);
    CHECK(totals.total_turns == 2);
}

TEST_CASE("the store round-trips the partial flag; older blobs decode as whole",
          "[cost_tracker]") {
    Harness harness;
    TurnRecord partial = Turn("m1", 10, 5);
    partial.usage.usage_partial = true;
    harness.store.AppendTurn("s1", "", "", partial);
    harness.store.AppendTurn("s1", "", "", Turn("m1", 10, 5));
    auto history = harness.store.Load("s1");
    REQUIRE(history.turns.size() == 2);
    CHECK(history.turns[0].usage.usage_partial);
    CHECK_FALSE(history.turns[1].usage.usage_partial);

    // A turn written before the flag existed carries no "partial" key.
    const nlohmann::json old_blob = {
        {"turns", nlohmann::json::array({{{"model", "m1"}, {"in", 10}, {"out", 5},
                                          {"reported", true}}})}};
    harness.storage.Set("cost-tracker", "sessions/old", old_blob.dump());
    history = harness.store.Load("old");
    REQUIRE(history.turns.size() == 1);
    CHECK(history.turns[0].usage.usage_reported);
    CHECK_FALSE(history.turns[0].usage.usage_partial);
}

TEST_CASE("turn records carry transcript seq bounds; old blobs decode with the sentinel",
          "[cost_tracker]") {
    Harness harness;
    harness.store.AppendTurn("s1", "root", "", Turn("m1", 10, 5, 0, 0, true, /*first_seq=*/1,
                                                /*last_seq=*/1));
    harness.store.AppendTurn("s1", "root", "", Turn("m1", 1, 1, 0, 0, true, 3, 5));

    const auto history = harness.store.Load("s1");
    REQUIRE(history.turns.size() == 2);
    CHECK(history.turns[0].first_seq == 1);
    CHECK(history.turns[0].last_seq == 1);
    CHECK(history.turns[1].last_seq == 5);

    // An OLD-SCHEMA blob, written before the seq bounds existed: tolerant
    // decode yields the -1 sentinel, which is what keeps such records from
    // ever being cut on a rewind.
    harness.storage.Set("cost-tracker", "sessions/old",
                        R"({"parent_session_id": "root", "turns": [)"
                        R"({"model": "m", "at": 0, "in": 1, "out": 1, "cr": 0, "cw": 0, )"
                        R"("reported": true}]})");
    const auto legacy = harness.store.Load("old");
    REQUIRE(legacy.turns.size() == 1);
    CHECK(legacy.turns[0].usage.input_tokens == 1);
    CHECK(legacy.turns[0].first_seq == -1);
    CHECK(legacy.turns[0].last_seq == -1);
}

TEST_CASE("rewind removes the records past the cut; redo and unclassifiable records stay",
          "[cost_tracker][invariant]") {
    // /rewind + retry used to double-count: the discarded turns stayed in the
    // history blob and the re-executed turns appended on top.
    Harness harness;
    CostSessionObserver observer(harness.store, harness.in_flight);
    agent::SessionInfo info;
    info.session_id = "s1";

    auto completed = [&observer, &info](std::int64_t first, std::int64_t last) {
        agent::TurnSummary summary;
        summary.model = "m1";
        summary.first_seq = first;
        summary.last_seq = last;
        summary.turn_usage.output_tokens = 1;   // billed: a turn that sent nothing records nothing
        observer.OnTurnCompleted(info, summary);
    };
    completed(1, 1);
    completed(3, 3);
    completed(5, 7);

    // Redo (-1) is a no-op: which records the restored tail maps to is
    // unknowable here.
    observer.OnSessionRewound(info, -1);
    CHECK(harness.store.Load("s1").turns.size() == 3);

    // Rewind to seq 3: the cut lands ON the target user message (RunRewind
    // marks rows with seq >= that discarded), so the turn starting there and
    // everything after are gone; the earlier turn stays.
    observer.OnSessionRewound(info, 3);
    const auto history = harness.store.Load("s1");
    REQUIRE(history.turns.size() == 1);
    CHECK(history.turns[0].last_seq == 1);

    // A record without seq bounds (old blob) cannot be classified: never cut.
    SessionHistory mixed;
    mixed.turns.push_back(Turn("m", 1, 1));  // sentinel seqs
    mixed.turns.push_back(Turn("m", 1, 1, 0, 0, true, 4, 4));
    harness.store.Save("s2", mixed);
    agent::SessionInfo other;
    other.session_id = "s2";
    observer.OnSessionRewound(other, 4);
    const auto survivors = harness.store.Load("s2").turns;
    REQUIRE(survivors.size() == 1);
    CHECK(survivors[0].last_seq == -1);
}

TEST_CASE("plugin settings parse from the config slice with defaults",
          "[cost_tracker]") {
    const auto defaults = ParseCostSettings(nlohmann::json::object());
    REQUIRE(defaults.rate_sources.size() == 2);
    CHECK(defaults.rate_sources[0].name == "openrouter");
    CHECK(defaults.rate_sources[0].format == RateFormat::kOpenRouter);
    CHECK(defaults.rate_sources[1].name == "litellm");
    CHECK(defaults.rate_sources[1].format == RateFormat::kLiteLlm);
    CHECK(!defaults.rate_sources[1].url.empty());
    CHECK(!defaults.rate_sources[0].api_key.configured());
    CHECK(defaults.rates_fetch_timeout_ms == 30000);

    const auto custom = ParseCostSettings(nlohmann::json::parse(R"({
        "rate_sources": [
            {"format": "litellm-proxy", "url": "http://gw/model/info", "api_key": "inline-key"},
            {"name": "mirror", "format": "litellm", "url": "http://mirror/x.json"},
            {"format": "litellm", "url": "http://other/x.json"}
        ],
        "rates_fetch_timeout_ms": 5})"));
    REQUIRE(custom.rate_sources.size() == 3);
    CHECK(custom.rate_sources[0].name == "litellm-proxy");  // name defaults to format
    CHECK(custom.rate_sources[0].format == RateFormat::kLiteLlmProxy);
    REQUIRE(custom.rate_sources[0].api_key.configured());
    CHECK(custom.rate_sources[0].api_key.Get().value == "inline-key");
    CHECK(custom.rate_sources[1].name == "mirror");
    CHECK(custom.rate_sources[1].url == "http://mirror/x.json");
    CHECK(custom.rate_sources[2].name == "litellm");
    std::vector<std::string> names;
    for (const auto& tier : custom.FetchedTiers()) names.push_back(tier.name);
    CHECK(names == std::vector<std::string>{"litellm-proxy", "mirror", "litellm"});
    CHECK(custom.rates_fetch_timeout_ms == 5);
    CHECK(ParseCostSettings({{"rate_sources", nlohmann::json::array()}}).rate_sources.empty());

    // Junk is refused by name rather than silently replaced by a default.
    using Catch::Matchers::ContainsSubstring;
    CHECK_THROWS_WITH(ParseCostSettings({{"rate_sources", 3}}),
                      ContainsSubstring("plugins.d/cost-tracker.json: rate_sources: must be a list"));
    CHECK_THROWS_WITH(
        ParseCostSettings(nlohmann::json::parse(R"({"rate_sources": [{"url": "http://x"}]})")),
        ContainsSubstring("rate_sources[0].format: is required"));
    CHECK_THROWS_WITH(ParseCostSettings(nlohmann::json::parse(
                          R"({"rate_sources": [{"format": "csv", "url": "http://x"}]})")),
                      ContainsSubstring("rate_sources[0].format"));
    CHECK_THROWS_WITH(ParseCostSettings(nlohmann::json::parse(
                          R"({"rate_sources": [{"format": "litellm"}]})")),
                      ContainsSubstring("rate_sources[0].url"));
    CHECK_THROWS_WITH(ParseCostSettings(nlohmann::json::parse(
                          R"({"rate_sources": [{"format": "litellm", "url": "http://a"},)"
                          R"( {"format": "litellm", "url": "http://b"}]})")),
                      ContainsSubstring("rate_sources[1].name"));
    CHECK_THROWS_WITH(ParseCostSettings(nlohmann::json::parse(
                          R"({"rate_sources": [{"name": "../x", "format": "litellm", "url": "http://a"}]})")),
                      ContainsSubstring("rate_sources[0].name"));
    CHECK_THROWS_WITH(ParseCostSettings(nlohmann::json::parse(
                          R"({"rate_sources": [{"format": "litellm", "url": "http://a", "uri": 1}]})")),
                      ContainsSubstring("rate_sources[0].uri: unknown field"));
    CHECK_THROWS_WITH(ParseCostSettings({{"rates_fetch_url", "x"}}),
                      ContainsSubstring("rates_fetch_url: unknown field"));
    CHECK_THROWS_WITH(ParseCostSettings({{"rates_fetch_timeout_ms", -1}}),
                      ContainsSubstring("rates_fetch_timeout_ms: must be at least 1"));
    CHECK_THROWS_WITH(ParseCostSettings({{"rates_url", "x"}}),
                      ContainsSubstring("rates_url: unknown field"));
}

TEST_CASE("/cost reports a session's totals and its unpriced turns",
          "[cost_tracker][commands]") {
    Harness harness;
    RateSources sources;
    sources.config_rates = nlohmann::json::parse(R"({"m1": {"input": 2.0, "output": 8.0}})");
    RateTable rates(sources, &harness.storage);
    harness.store.AppendTurn("s1", "", "", Turn("m1", 1000000, 500000));
    harness.store.AppendTurn("s1", "", "", Turn("mystery", 1, 1));

    testing::CommandFixture fixture;
    fixture.registry.Register(
        std::make_unique<CostCommand>(harness.store, rates, harness.in_flight));

    const auto result = fixture.Run("cost");
    REQUIRE(result.status == Status::kOk);
    CHECK(result.message.find("m1") != std::string::npos);
    // 1M in @ $2 + 0.5M out @ $8 = $6.
    CHECK(result.message.find("$6.0000") != std::string::npos);
    CHECK(result.message.find("mystery") != std::string::npos);
    CHECK(result.message.find("unpriced") != std::string::npos);
}

TEST_CASE("/cost includes the running turn's rounds before the turn is recorded",
          "[cost_tracker][commands]") {
    // A headless `minimal run` is one turn: store-only, /cost said "no recorded cost
    // yet" for the whole run while the totals RPC already showed spend.
    Harness harness;
    RateSources sources;
    sources.config_rates = nlohmann::json::parse(R"({"m1": {"input": 2.0, "output": 8.0}})");
    RateTable rates(sources, &harness.storage);
    testing::CommandFixture fixture;
    fixture.registry.Register(std::make_unique<CostCommand>(harness.store, rates, harness.in_flight));

    agent::RoundUsage round;
    round.model = "m1";
    round.usage.input_tokens = 1000000;  // $2
    harness.in_flight.RecordRound("s1", round);
    auto result = fixture.Run("cost");
    REQUIRE(result.status == Status::kOk);
    CHECK(result.message.find("$2.0000") != std::string::npos);
    CHECK(result.message.find("running turn") != std::string::npos);

    // Recorded turns and the running one sum; once the turn commits (store
    // append + Clear) it is counted once, and the note goes.
    harness.store.AppendTurn("s1", "", "", Turn("m1", 1000000, 500000));  // $6
    result = fixture.Run("cost");
    CHECK(result.message.find("$8.0000") != std::string::npos);
    harness.in_flight.Clear("s1");
    result = fixture.Run("cost");
    CHECK(result.message.find("$6.0000") != std::string::npos);
    CHECK(result.message.find("running turn") == std::string::npos);
}

TEST_CASE("the /cost table sizes columns to content and never fakes a price",
          "[cost_tracker][commands]") {
    // Dynamic widths: a long model id must not push the later columns out of
    // alignment (the fixed setw(19) failure this replaced).
    SessionTotals one_model;
    ModelTotals priced;
    priced.model = "long-model-name";
    priced.turns = 2;
    priced.input_tokens = 1'000'000;
    priced.output_tokens = 0;
    priced.cost = 2.0;  // 1M in @ $2/Mtok
    one_model.models.push_back(priced);
    one_model.total_turns = 2;
    one_model.total_cost = 2.0;
    const auto text = FormatSessionTotals(one_model);
    const auto lines = [&] {
        std::vector<std::string> out;
        std::string current;
        for (const char c : text) {
            if (c == '\n') {
                out.push_back(std::exchange(current, {}));
            } else {
                current.push_back(c);
            }
        }
        if (!current.empty()) out.push_back(current);
        return out;
    }();
    REQUIRE(lines.size() == 3);
    // Expected rows built piecewise (widths are content-derived: model 15,
    // turns 5, in 9, out 3, cost 7) so the spaces cannot be miscounted.
    const auto pad = [](std::string text, const std::size_t width, const bool right) {
        text.insert(right ? text.begin() : text.end(), width - text.size(), ' ');
        return text;
    };
    const std::string sep = "  ";
    CHECK(lines[0] == "  " + pad("model", 15, false) + sep + pad("turns", 5, true) + sep +
                          pad("in", 9, true) + sep + pad("out", 3, true) + sep +
                          pad("cost", 7, true));
    CHECK(lines[1] == "  " + pad("long-model-name", 15, false) + sep + pad("2", 5, true) + sep +
                          pad("1,000,000", 9, true) + sep + pad("0", 3, true) + sep +
                          pad("$2.0000", 7, true));
    CHECK(lines[2] == "  total 2 turn(s), est. $2.0000");

    // A model id longer than the header widens the column, and every row
    // still pads to the same width (the shorter id's row pads the model
    // cell, the long one fills it).
    SessionTotals two_models;
    ModelTotals short_row = priced;
    short_row.model = "m2";
    two_models.models.push_back(short_row);
    two_models.models.push_back(priced);
    two_models.total_turns = 4;
    two_models.total_cost = 4.0;
    const auto two_text = FormatSessionTotals(two_models);
    CHECK(two_text.find("  " + pad("m2", 15, false) + sep + pad("2", 5, true) + sep +
                        pad("1,000,000", 9, true) + sep + pad("0", 3, true) + sep +
                        pad("$2.0000", 7, true) + "\n") != std::string::npos);

    // THE HONESTY RULE: an unpriced row renders "?", never "$0.0000" and
    // never the old "+" suffix -- a missing price is not a price of zero.
    SessionTotals unknown;
    ModelTotals unpriced = priced;
    unpriced.cost = 0.0;
    unpriced.cost_known = false;
    unpriced.unpriced_turns = 1;
    unknown.models.push_back(unpriced);
    unknown.total_turns = 1;
    unknown.total_cost_known = false;
    unknown.unpriced_turns = 1;
    const auto unknown_text = FormatSessionTotals(unknown);
    CHECK(unknown_text.find("?") != std::string::npos);
    CHECK(unknown_text.find("$0.0000") == std::string::npos);
    CHECK(unknown_text.find('+') == std::string::npos);
    CHECK(unknown_text.find(
              "(1 turn(s) unpriced -- prices refresh at server start; refresh now with "
              "minimal plugin call cost-tracker refresh_rates)") != std::string::npos);

    // Partially priced: the priced portion is shown as a floor, ">= $X".
    SessionTotals partial = unknown;
    partial.models.front().cost = 6.0;
    partial.total_cost = 6.0;
    const auto partial_text = FormatSessionTotals(partial);
    CHECK(partial_text.find(">= $6.0000") != std::string::npos);
    CHECK(partial_text.find("$0.0000") == std::string::npos);

    // Priced from a lower-bound count (a failed turn): a floor too, with its
    // own note -- a price refresh cannot fix it, so the unpriced note's
    // advice would mislead.
    SessionTotals lower_bound = one_model;
    lower_bound.models.front().cost_known = false;
    lower_bound.models.front().partial_turns = 1;
    lower_bound.total_cost_known = false;
    lower_bound.partial_turns = 1;
    const auto lower_text = FormatSessionTotals(lower_bound);
    CHECK(lower_text.find(">= $") != std::string::npos);
    CHECK(lower_text.find("1 turn(s) partly reported") != std::string::npos);
    CHECK(lower_text.find("refresh_rates") == std::string::npos);

    // An all-zero cache column is noise (OpenAI-shaped backends): dropped.
    CHECK(text.find("cache r/w") == std::string::npos);
    // Present again as soon as any cache tokens exist.
    SessionTotals cached = one_model;
    cached.models.front().cache_read_tokens = 17'536;
    CHECK(FormatSessionTotals(cached).find("cache r/w") != std::string::npos);
}

TEST_CASE("/cost handles the empty and degraded cases", "[cost_tracker][commands]") {
    Harness harness;
    RateTable rates(RateSources{}, &harness.storage);
    testing::CommandFixture fixture;
    fixture.registry.Register(std::make_unique<CostCommand>(harness.store, rates, harness.in_flight));

    CHECK(fixture.Run("cost").message.find("no recorded cost") != std::string::npos);
    // An argument /cost does not take is refused, never read as "this session".
    const auto unknown = fixture.Run("cost", {"s-other"});
    CHECK(unknown.status == Status::kError);
    CHECK(unknown.message.find("s-other") != std::string::npos);
    CHECK(fixture.Run("cost", {"all", "extra"}).status == Status::kError);

    // A separate fixture: a second /cost on the same registry would be a name
    // collision, the failure mode the startup check exists to catch.
    CostStore orphan(nullptr);
    testing::CommandFixture degraded_fixture;
    degraded_fixture.registry.Register(std::make_unique<CostCommand>(orphan, rates, harness.in_flight));
    const auto degraded = degraded_fixture.Run("cost");
    CHECK(degraded.status == Status::kError);
    CHECK(degraded.message.find("storage") != std::string::npos);
}

TEST_CASE("/cost all lists every session with subagents adjacent to their parent",
          "[cost_tracker][commands]") {
    Harness harness;
    RateSources sources;
    sources.config_rates = nlohmann::json::parse(R"({"m1": {"input": 2.0, "output": 0.0}})");
    RateTable rates(sources, &harness.storage);
    harness.store.AppendTurn("child", "root1", "", Turn("m1", 1000000, 0));
    harness.store.AppendTurn("root1", "", "", Turn("m1", 2000000, 0));
    harness.store.AppendTurn("root2", "", "", Turn("m1", 3000000, 0));

    testing::CommandFixture fixture;
    fixture.registry.Register(std::make_unique<CostCommand>(harness.store, rates, harness.in_flight));
    const auto result = fixture.Run("cost", {"all"});
    REQUIRE(result.status == Status::kOk);

    const auto child = result.message.find("child");
    const auto root1 = result.message.find("root1");
    const auto root2 = result.message.find("root2");
    REQUIRE(child != std::string::npos);
    REQUIRE(root1 != std::string::npos);
    REQUIRE(root2 != std::string::npos);
    // Roots by spend: root2 ($6) before root1 ($4); the child sits next to
    // its parent root1, after it.
    CHECK(root2 < root1);
    CHECK(child > root1);
    CHECK(result.message.find("(subagent of root1)") != std::string::npos);
}

TEST_CASE("/cost all interleaves subagents with MULTIPLE roots, not grouped by parent id",
          "[cost_tracker][commands]") {
    // Regression: the old comparator bucketed ALL children into one trailing
    // block sorted by parent id (a string), decoupled from the roots'
    // spend-based order. With a lexically-late root (zroot, $10) outspending
    // a lexically-early one (aroot, $1), the old order was zroot, aroot,
    // achild, zchild -- zchild ends up dead last, nowhere near its actual
    // parent zroot, which sorted first. A single-child fixture (the older
    // test above) can't tell the two shapes apart; this needs two.
    Harness harness;
    RateSources sources;
    sources.config_rates = nlohmann::json::parse(R"({"m1": {"input": 2.0, "output": 0.0}})");
    RateTable rates(sources, &harness.storage);
    harness.store.AppendTurn("zroot", "", "", Turn("m1", 5000000, 0));       // $10
    harness.store.AppendTurn("zchild", "zroot", "", Turn("m1", 500000, 0));  // $1
    harness.store.AppendTurn("aroot", "", "", Turn("m1", 500000, 0));        // $1
    harness.store.AppendTurn("achild", "aroot", "", Turn("m1", 500000, 0));  // $1

    testing::CommandFixture fixture;
    fixture.registry.Register(std::make_unique<CostCommand>(harness.store, rates, harness.in_flight));
    const auto result = fixture.Run("cost", {"all"});
    REQUIRE(result.status == Status::kOk);

    const auto zroot = result.message.find("zroot");
    const auto zchild = result.message.find("zchild");
    const auto aroot = result.message.find("aroot");
    const auto achild = result.message.find("achild");
    REQUIRE(zroot != std::string::npos);
    REQUIRE(zchild != std::string::npos);
    REQUIRE(aroot != std::string::npos);
    REQUIRE(achild != std::string::npos);
    // zroot outspends aroot, so it sorts first; each child sits immediately
    // after its OWN parent, not after every root.
    CHECK(zroot < zchild);
    CHECK(zchild < aroot);
    CHECK(aroot < achild);
}

TEST_CASE("/cost all says how many unreadable histories it left out",
          "[cost_tracker][commands]") {
    // It skipped them silently: the list read as complete.
    Harness harness;
    RateSources sources;
    sources.config_rates = nlohmann::json::parse(R"({"m1": {"input": 2.0, "output": 0.0}})");
    RateTable rates(sources, &harness.storage);
    harness.store.AppendTurn("good", "", "", Turn("m1", 500000, 0));
    harness.storage.Set(kStorageNamespace, std::string(kSessionKeyPrefix) + "broken", "{nope");
    testing::CommandFixture fixture;
    fixture.registry.Register(std::make_unique<CostCommand>(harness.store, rates, harness.in_flight));
    const auto result = fixture.Run("cost", {"all"});
    REQUIRE(result.status == Status::kOk);
    CHECK(result.message.find("good") != std::string::npos);
    CHECK(result.message.find("1 session(s) with unreadable cost history not counted") !=
          std::string::npos);
}

TEST_CASE("the .rpc service answers totals, list and malformed calls",
          "[cost_tracker][rpc]") {
    Harness harness;
    RateSources sources;
    sources.config_rates = nlohmann::json::parse(R"({"m1": {"input": 2.0, "output": 8.0}})");
    RateTable rates(sources, &harness.storage);
    harness.store.AppendTurn("s1", "root", "", Turn("m1", 1000000, 500000));
    CostRpcService service(harness.store, rates, CostSettings{}, harness.in_flight,
                           harness.index);

    const auto totals = service.Handle("totals", R"({"session_id": "s1"})");
    REQUIRE(totals.ok);
    const nlohmann::json body = nlohmann::json::parse(totals.payload);
    CHECK(body.at("session_id") == "s1");
    CHECK(body.at("parent_session_id") == "root");
    CHECK(body.at("total_cost") == 6.0);
    CHECK(body.at("total_cost_known") == true);
    CHECK(body.at("currency") == "USD");
    CHECK(body.at("models").at(0).at("model") == "m1");

    const auto list = service.Handle("list", "");
    REQUIRE(list.ok);
    const nlohmann::json sessions = nlohmann::json::parse(list.payload);
    REQUIRE(sessions.at("sessions").size() == 1);

    // A missing session is a plugin-domain refusal, not a crash.
    CHECK(!service.Handle("totals", R"({"session_id": "nope"})").ok);
    CHECK(!service.Handle("totals", "").ok);                       // no session_id
    CHECK(!service.Handle("totals", "{broken").ok);                // malformed JSON
    CHECK(!service.Handle("no-such-method", "").ok);               // unknown method
    CHECK(service.Handle("no-such-method", "").error.find("no-such-method") !=
          std::string::npos);
    // The reply names what does exist: refresh-rates is one underscore away.
    CHECK(service.Handle("refresh-rates", "").error ==
          "unknown method 'refresh-rates' (known: totals, totals_many, list, spend, refresh_rates)");
}

TEST_CASE("the in-flight accumulator merges rounds per model and clears on demand",
          "[cost_tracker]") {
    InFlightUsage in_flight;
    agent::SessionInfo info;
    info.session_id = "s1";

    agent::RoundUsage round;
    round.model = "m1";
    round.usage = llm::Usage{100, 10, 5, 0};
    in_flight.RecordRound("s1", round);
    round.model = "m2";  // a mid-turn model switch keeps per-model rows
    round.usage = llm::Usage{200, 20, 0, 0};
    in_flight.RecordRound("s1", round);

    const auto records = in_flight.Records("s1");
    REQUIRE(records.size() == 2);
    CHECK(records[0].model == "m1");
    CHECK(records[0].usage.input_tokens == 100);
    CHECK(records[0].usage.usage_reported);
    CHECK(records[1].model == "m2");
    CHECK(records[1].usage.input_tokens == 200);

    // Sessions do not bleed into each other.
    CHECK(in_flight.Records("s2").empty());

    in_flight.Clear("s1");
    CHECK(in_flight.Records("s1").empty());
}

TEST_CASE("an estimated round is recorded as existing but never as tokens",
          "[cost_tracker][invariant]") {
    // The bytes/4 fallback fabricates counts; the provisional total must not
    // price them. It must also not silently pretend the round was fine: the
    // session's live rows go partial, which is what renders ">= $X".
    InFlightUsage in_flight;

    agent::RoundUsage reported;
    reported.model = "m1";
    reported.usage = llm::Usage{100, 10, 0, 0};
    in_flight.RecordRound("s1", reported);

    agent::RoundUsage estimated;
    estimated.model = "m1";
    estimated.usage = llm::Usage{9999, 999, 0, 0};  // the fabricated estimate
    estimated.usage_estimated = true;
    in_flight.RecordRound("s1", estimated);

    const auto records = in_flight.Records("s1");
    REQUIRE(records.size() == 1);
    CHECK(records[0].usage.input_tokens == 100);
    // The reported round prices; the estimated one makes the live total a
    // floor (">= $X"), never a figure claimed whole.
    CHECK(records[0].usage.usage_reported);
    CHECK(records[0].usage.usage_partial);

    // An all-zero round with no estimate (estimate_zero_usage off) is
    // unreported all the same.
    InFlightUsage no_estimate;
    no_estimate.RecordRound("s1", reported);
    agent::RoundUsage zero;
    zero.model = "m1";
    no_estimate.RecordRound("s1", zero);
    const auto zero_records = no_estimate.Records("s1");
    REQUIRE(zero_records.size() == 1);
    CHECK(zero_records[0].usage.usage_reported);
    CHECK(zero_records[0].usage.usage_partial);
}

TEST_CASE("the observer feeds rounds live and retires them at turn end",
          "[cost_tracker]") {
    // THE UX CONTRACT: a round is visible in the live view the moment it
    // lands, and the authoritative turn record replaces it exactly once --
    // never both (double count), never neither (drop).
    Harness harness;
    CostSessionObserver observer(harness.store, harness.in_flight);
    agent::SessionInfo info;
    info.session_id = "s1";

    agent::RoundUsage round;
    round.model = "m1";
    round.usage = llm::Usage{1000, 10, 0, 0};
    round.turn = 1;   // core numbers turns from 1
    observer.OnProviderRound(info, round);
    observer.OnProviderRound(info, round);

    auto live = harness.in_flight.Records("s1");
    REQUIRE(live.size() == 1);
    CHECK(live[0].usage.input_tokens == 2000);

    agent::TurnSummary summary;
    summary.model = "m1";
    summary.turn = 1;
    summary.turn_usage = llm::Usage{3000, 30, 0, 0};  // rounds 1+2+3, the last
    observer.OnTurnCompleted(info, summary);          // one landed after the polls

    CHECK(harness.in_flight.Records("s1").empty());   // live rows retired...
    const auto history = harness.store.Load("s1");
    REQUIRE(history.turns.size() == 1);
    CHECK(history.turns[0].usage.input_tokens == 3000);  // ...record keeps all three
}

TEST_CASE("a deleted session's in-flight rounds go with it, even when its end was dropped",
          "[cost_tracker][regression]") {
    // The observer queue is bounded: a dropped OnSessionEnded left the
    // session's provisional rounds keyed by a dead id for the process
    // lifetime. Deletion is the backstop; the stored history stays.
    Harness harness;
    CostSessionObserver observer(harness.store, harness.in_flight);
    agent::SessionInfo info;
    info.session_id = "s1";
    agent::RoundUsage round;
    round.model = "m1";
    round.usage = llm::Usage{1000, 10, 0, 0};
    round.turn = 1;
    observer.OnProviderRound(info, round);
    harness.store.AppendTurn("s1", "", "", Turn("m1", 1000, 0));
    REQUIRE_FALSE(harness.in_flight.Records("s1").empty());
    observer.OnSessionDeleted("s1");
    CHECK(harness.in_flight.Records("s1").empty());
    CHECK(harness.store.Load("s1").turns.size() == 1);
}

TEST_CASE("the session index merges its lazy build with the edges noted before it",
          "[cost_tracker]") {
    // The build reads the store outside the map's lock, so Note() can land
    // first: both sides end up in the index, by the first-write rule.
    Harness harness;
    harness.store.AppendTurn("child", "root", "", Turn("m1", 1000, 0));
    harness.index.Note("live", "root");   // a live child with no stored turn yet
    harness.index.Note("child", "");      // a root-by-default the store corrects
    const auto subtree = harness.index.Subtree("root");
    CHECK(subtree == std::vector<std::string>{"root", "live", "child"});
    CHECK(harness.index.Ancestors("child") == std::vector<std::string>{"root"});
}

TEST_CASE("the .rpc totals roll up the whole subagent subtree and the live rounds",
          "[cost_tracker][rpc]") {
    // The status line polls the FOCUSED session; a subagent's spend is
    // recorded under the child's own id. Without the roll-up the operator's
    // bill silently excludes everything the subagents did -- the exact
    // complaint this feature exists to answer.
    Harness harness;
    RateSources sources;
    sources.config_rates = nlohmann::json::parse(R"({"m1": {"input": 2.0, "output": 0.0}})");
    RateTable rates(sources, &harness.storage);
    harness.store.AppendTurn("root", "", "", Turn("m1", 1000000, 0));    // $2
    harness.store.AppendTurn("child", "root", "", Turn("m1", 500000, 0));    // $1
    harness.store.AppendTurn("grandchild", "child", "", Turn("m1", 250000, 0));  // $0.50
    harness.store.AppendTurn("other", "", "", Turn("m1", 1000000, 0));   // must NOT merge
    CostRpcService service(harness.store, rates, CostSettings{}, harness.in_flight,
                           harness.index);

    agent::RoundUsage round;  // a live round mid-turn on the child
    round.model = "m1";
    round.usage = llm::Usage{125000, 0, 0, 0};
    harness.in_flight.RecordRound("child", round);

    const auto reply = service.Handle("totals", R"({"session_id": "root"})");
    REQUIRE(reply.ok);
    const nlohmann::json body = nlohmann::json::parse(reply.payload);
    CHECK(body.at("total_cost") == 3.75);
    CHECK(body.at("includes_subagents") == true);
    CHECK(body.at("in_flight") == true);

    // A leaf asks for itself plus nothing: same arithmetic, honest flags.
    harness.in_flight.Clear("child");
    const auto leaf = service.Handle("totals", R"({"session_id": "grandchild"})");
    REQUIRE(leaf.ok);
    const nlohmann::json leaf_body = nlohmann::json::parse(leaf.payload);
    CHECK(leaf_body.at("total_cost") == 0.5);
    CHECK(leaf_body.at("includes_subagents") == false);
    CHECK(leaf_body.at("in_flight") == false);

    // A fresh session with only live rounds and NO stored blob yet still
    // answers -- the first turn's cost must not wait for its record.
    InFlightUsage fresh;
    fresh.RecordRound("new", round);
    CostRpcService fresh_service(harness.store, rates, CostSettings{}, fresh, harness.index);
    const auto live_only = fresh_service.Handle("totals", R"({"session_id": "new"})");
    REQUIRE(live_only.ok);
    CHECK(nlohmann::json::parse(live_only.payload).at("total_cost") == 0.25);
}

TEST_CASE("the .rpc totals_many answers totals for a page of sessions in one call",
          "[cost_tracker][rpc]") {
    // The member tree asks for its page's rows at once: each id answers what
    // "totals" would (its subtree, its live rounds); one with nothing
    // recorded is left out, not a refusal of the whole page.
    Harness harness;
    RateSources sources;
    sources.config_rates = nlohmann::json::parse(R"({"m1": {"input": 2.0, "output": 0.0}})");
    RateTable rates(sources, &harness.storage);
    harness.store.AppendTurn("root", "", "", Turn("m1", 1000000, 0));        // $2
    harness.store.AppendTurn("child", "root", "", Turn("m1", 500000, 0));    // $1
    harness.store.AppendTurn("other", "", "", Turn("m1", 250000, 0));        // $0.50
    CostRpcService service(harness.store, rates, CostSettings{}, harness.in_flight,
                           harness.index);
    agent::RoundUsage round;
    round.model = "m1";
    round.usage = llm::Usage{125000, 0, 0, 0};
    harness.in_flight.RecordRound("child", round);   // $0.25, mid-turn

    const auto reply = service.Handle(
        "totals_many", R"({"session_ids": ["root", "child", "nothing", "child"]})");
    REQUIRE(reply.ok);
    const nlohmann::json body = nlohmann::json::parse(reply.payload);
    const auto& totals = body.at("totals");
    REQUIRE(totals.size() == 2);
    CHECK(totals.at("root").at("total_cost") == 3.25);
    CHECK(totals.at("root").at("includes_subagents") == true);
    CHECK(totals.at("child").at("total_cost") == 1.25);
    CHECK(totals.at("child").at("in_flight") == true);
    CHECK_FALSE(totals.contains("nothing"));
    CHECK_FALSE(totals.contains("other"));
    // The same figure "totals" gives.
    const auto one = service.Handle("totals", R"({"session_id": "root"})");
    REQUIRE(one.ok);
    CHECK(nlohmann::json::parse(one.payload).at("total_cost") == 3.25);

    // None asked: none answered.
    const auto empty = service.Handle("totals_many", R"({"session_ids": []})");
    REQUIRE(empty.ok);
    CHECK(nlohmann::json::parse(empty.payload).at("totals").empty());

    // Malformed calls are refused.
    CHECK(!service.Handle("totals_many", "").ok);
    CHECK(!service.Handle("totals_many", R"({"session_ids": "root"})").ok);
    CHECK(!service.Handle("totals_many", R"({"session_ids": ["root", 7]})").ok);
    CHECK(!service.Handle("totals_many", R"({"session_ids": [""]})").ok);
    // The refusal names the bad entry, and nothing is answered past one.
    CHECK(service.Handle("totals_many", R"({"session_ids": ["root", 7]})").error ==
          "\"session_ids\"[1] is not a string");
    CHECK(service.Handle("totals_many", R"({"session_ids": ["", "root"]})").error ==
          "\"session_ids\"[0] is empty");
    nlohmann::json too_many{{"session_ids", nlohmann::json::array()}};
    for (std::size_t i = 0; i <= minimal::cost_tracker::kMaxTotalsManySessions; ++i) {
        too_many["session_ids"].push_back("s" + std::to_string(i));
    }
    const auto refused = service.Handle("totals_many", too_many.dump());
    CHECK_FALSE(refused.ok);
    CHECK(refused.error == "totals_many takes at most " +
                               std::to_string(minimal::cost_tracker::kMaxTotalsManySessions) +
                               " session ids a call, not " +
                               std::to_string(minimal::cost_tracker::kMaxTotalsManySessions + 1));
    // Exactly the cap is taken.
    too_many["session_ids"].erase(too_many["session_ids"].size() - 1);
    CHECK(service.Handle("totals_many", too_many.dump()).ok);

    // No store: refused, not an empty answer that reads as nothing spent.
    CostStore orphan(nullptr);
    SessionIndex orphan_index{orphan};
    CostRpcService orphan_service(orphan, rates, CostSettings{}, harness.in_flight, orphan_index);
    const auto unavailable =
        orphan_service.Handle("totals_many", R"({"session_ids": ["root"]})");
    CHECK_FALSE(unavailable.ok);
    CHECK(unavailable.error.find("unavailable") != std::string::npos);
    // ...and so is every other method that reads the history: an empty list
    // or an all-zero spend window read as a real "nothing spent".
    for (const auto& [method, body] : std::vector<std::pair<std::string, std::string>>{
             {"list", "{}"},
             {"spend", R"({"by": "day"})"},
             {"totals", R"({"session_id": "root"})"}}) {
        CAPTURE(method);
        const auto refused = orphan_service.Handle(method, body);
        CHECK_FALSE(refused.ok);
        CHECK(refused.error.find("unavailable") != std::string::npos);
    }

    // Nested ids share their blobs; a corrupt one is skipped for each of
    // them alike, and the rest still answers. A service that has not folded
    // the blob yet: one that has remembers it until the store writes it.
    harness.storage.Set("cost-tracker", "sessions/child", "{not json");
    CostRpcService fresh(harness.store, rates, CostSettings{}, harness.in_flight, harness.index);
    const auto skipped =
        fresh.Handle("totals_many", R"({"session_ids": ["root", "child"]})");
    REQUIRE(skipped.ok);
    const auto skipped_totals = nlohmann::json::parse(skipped.payload).at("totals");
    CHECK(skipped_totals.at("root").at("total_cost") == 2.25);   // its own $2 + the live $0.25
    CHECK(skipped_totals.at("child").at("total_cost") == 0.25);
    CHECK(skipped_totals.at("root").at("total_cost_known") == false);
}

TEST_CASE("cost-tracker: a stop abandons the rates download instead of waiting it out",
          "[cost_tracker][rates]") {
    // Regression: shutdown joined the startup refresh, so a server that
    // failed at startup exited only once a slow rates server answered (~18 s
    // seen). A listener that accepts and never answers stands in for it.
    const int listener = ::socket(AF_INET, SOCK_STREAM, 0);
    REQUIRE(listener >= 0);
    // Closed however the test ends: a failed REQUIRE below must not leak it.
    struct CloseListener {
        int fd;
        ~CloseListener() { ::close(fd); }
    } close_listener{listener};
    sockaddr_in addr{};
    addr.sin_family = AF_INET;
    addr.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    REQUIRE(::bind(listener, reinterpret_cast<sockaddr*>(&addr), sizeof(addr)) == 0);
    REQUIRE(::listen(listener, 4) == 0);
    socklen_t len = sizeof(addr);
    REQUIRE(::getsockname(listener, reinterpret_cast<sockaddr*>(&addr), &len) == 0);
    const std::string url = "http://127.0.0.1:" + std::to_string(ntohs(addr.sin_port)) + "/r.json";

    Harness harness;
    RateTable rates(RateSources{}, &harness.storage);
    CostSettings settings;
    settings.rate_sources = {Source("silent", RateFormat::kOpenRouter, url)};
    settings.rates_fetch_timeout_ms = 30000;
    const auto started = std::chrono::steady_clock::now();
    const auto outcome = FetchAndUpdateRates(settings, harness.store, rates, [started] {
        return std::chrono::steady_clock::now() - started > std::chrono::milliseconds(200);
    });
    CHECK_FALSE(outcome.ok);
    CHECK(std::chrono::steady_clock::now() - started < std::chrono::seconds(5));
}

TEST_CASE("a failed rates fetch keeps the old table", "[cost_tracker]") {
    Harness harness;
    RateSources sources;
    sources.config_rates = nlohmann::json::parse(R"({"m1": {"input": 2.0, "output": 0.0}})");
    RateTable rates(sources, &harness.storage);
    harness.store.AppendTurn("s1", "", "", Turn("m1", 1000000, 0));

    // Unroutable ports for BOTH sources: every fetch entry point (the startup
    // auto-refresh, `minimal plugin call`, the .rpc method) must fail cleanly
    // and the price must survive. (No live network in tests; this hits
    // nothing.) Drives FetchAndUpdateRates directly -- it is the shared path
    // all three run on.
    CostSettings settings;
    settings.rate_sources = UnroutableSources();
    settings.rates_fetch_timeout_ms = 2000;

    const auto outcome = FetchAndUpdateRates(settings, harness.store, rates);
    CHECK_FALSE(outcome.ok);
    CHECK_FALSE(outcome.error.empty());

    // No sources at all is a clean failure too, never a crash.
    CostSettings none;
    none.rate_sources.clear();
    CHECK_FALSE(FetchAndUpdateRates(none, harness.store, rates).ok);

    const auto totals = Aggregate("s1", "", harness.store.Load("s1").turns,
                                  rates.Resolver());
    CHECK(totals.total_cost == 2.0);
}

TEST_CASE("one snapshot fetching successfully still refreshes the table when the other fails",
          "[cost_tracker]") {
    // The regression: FetchAndUpdateRates used to wrap BOTH cache writes in
    // one try/catch, so a persisted LiteLLM snapshot was reported as a total
    // failure (and RateTable::RefreshFetched() was skipped) whenever
    // anything about the OTHER source's handling went wrong afterward. Here
    // one source genuinely fetches (a real loopback server) while the other's
    // URL is unroutable, exercising the exact partial-success path end to end:
    // the successful snapshot must reach the live table regardless.
    Harness harness;
    LoopbackJsonServer litellm_server(R"({
        "only-litellm": {"input_cost_per_token": 0.000001, "output_cost_per_token": 0.000002}
    })");

    CostSettings settings;
    settings.rate_sources = {Source("openrouter", RateFormat::kOpenRouter,
                                    "http://127.0.0.1:1/or.json"),  // unroutable
                             Source("litellm", RateFormat::kLiteLlm, litellm_server.url())};
    settings.rates_fetch_timeout_ms = 2000;
    RateSources sources;
    sources.fetched_sources = settings.FetchedTiers();
    RateTable rates(sources, &harness.storage);
    harness.store.AppendTurn("s1", "", "", Turn("only-litellm", 1000000, 0));

    const auto outcome = FetchAndUpdateRates(settings, harness.store, rates);
    CHECK(outcome.ok);                       // partial success is still success
    REQUIRE(outcome.sources.size() == 2);
    CHECK(outcome.sources[0].name == "openrouter");
    CHECK(outcome.sources[0].updated == 0);
    CHECK_FALSE(outcome.sources[0].error.empty());
    CHECK(outcome.sources[1].updated == 1);
    CHECK(outcome.sources[1].error.empty());
    CHECK_FALSE(outcome.warning.empty());    // the OpenRouter failure is surfaced...
    CHECK(outcome.error.empty());            // ...but does not read as a hard error

    // The live table actually picked up the fresh price -- RefreshFetched()
    // ran despite the other source's failure.
    const auto totals = Aggregate("s1", "", harness.store.Load("s1").turns,
                                  rates.Resolver());
    CHECK(totals.total_cost == 1.0);  // 1e6 tokens * $1/mtok input
}

TEST_CASE("a rate source read as it arrives: its prices, or why there are none",
          "[cost_tracker][rates]") {
    // Each source's answer is ingested as it arrives; what fails says where.
    const auto texts = SyntheticRateDocuments(60);
    minimal::test::LoopbackHttpServer litellm(
        {minimal::test::HttpResponseOf(200, "OK", "application/json", texts[0])});
    minimal::test::LoopbackHttpServer broken({minimal::test::HttpResponseOf(
        200, "OK", "application/json", R"({"data": [{"id": "m", "pricing": tru}]})")});
    minimal::test::LoopbackHttpServer down(
        {minimal::test::HttpResponseOf(500, "Internal Server Error", "text/plain", "{}")});
    Harness harness;
    CostSettings settings;
    settings.rate_sources = {Source("litellm", RateFormat::kLiteLlm, litellm.url("/x.json")),
                             Source("broken", RateFormat::kOpenRouter, broken.url("/x.json")),
                             Source("down", RateFormat::kOpenRouter, down.url("/x.json"))};
    settings.rates_fetch_timeout_ms = 5000;
    RateSources sources;
    sources.fetched_sources = settings.FetchedTiers();
    RateTable rates(sources, &harness.storage);

    const auto outcome = FetchAndUpdateRates(settings, harness.store, rates);
    REQUIRE(outcome.sources.size() == 3);
    CHECK(outcome.sources[0].updated == 53);
    CHECK(outcome.sources[0].error.empty());
    const auto cached = harness.store.GetFetchedRates("litellm");
    REQUIRE(cached);
    CHECK(RatesOutcome([&] { return cached->models; }) ==
          RatesOutcome([&] { return ParsePrices(RateFormat::kLiteLlm, texts[0]); }));
    CHECK(outcome.sources[1].updated == 0);
    CHECK_THAT(outcome.sources[1].error,
               Catch::Matchers::StartsWith("broken snapshot is not valid JSON: ") &&
                   Catch::Matchers::ContainsSubstring("parse error"));
    CHECK(outcome.sources[2].error == "down fetch failed: HTTP 500");
}

TEST_CASE("a rates refresh with no plugin storage refuses instead of reporting prices kept",
          "[cost_tracker][rates][regression]") {
    // It used to count every fetched model as "updated" while the snapshots
    // were never stored -- and the table then dropped them.
    CostStore orphan(nullptr);
    RateTable rates(RateSources{}, nullptr);
    CostSettings settings;
    settings.rate_sources = {Source("litellm", RateFormat::kLiteLlm, "http://127.0.0.1:1/x.json")};
    const auto outcome = FetchAndUpdateRates(settings, orphan, rates);
    CHECK_FALSE(outcome.ok);
    CHECK(outcome.updated == 0);
    CHECK(outcome.error.find("storage") != std::string::npos);
}

TEST_CASE("rate sources are fetched concurrently, not sequentially",
          "[cost_tracker]") {
    // Every loopback server sleeps 300ms before answering. Sequential fetches
    // (the pre-fix shape) would take >=600ms end to end; concurrent fetches
    // take ~300ms plus overhead. Three sources run sequentially would take
    // >=900ms; the 2x threshold leaves a loaded CI runner room for jitter
    // (1.5x failed there by 2ms) while still failing clearly if the GETs
    // ever go back to running one after the other.
    Harness harness;
    RateSources sources;
    RateTable rates(sources, &harness.storage);

    constexpr auto kDelay = std::chrono::milliseconds(300);
    LoopbackJsonServer litellm_server(
        R"({"m1": {"input_cost_per_token": 0.000001, "output_cost_per_token": 0.000001}})",
        kDelay);
    LoopbackJsonServer openrouter_server(
        R"({"data":[{"id":"m2","pricing":{"prompt":"0.000001","completion":"0.000001"}}]})", kDelay);

    LoopbackJsonServer proxy_server(
        R"({"data":[{"model_name":"m3","model_info":{"input_cost_per_token":0.000001}}]})", kDelay);

    CostSettings settings;
    settings.rate_sources = {Source("litellm", RateFormat::kLiteLlm, litellm_server.url()),
                             Source("openrouter", RateFormat::kOpenRouter, openrouter_server.url()),
                             Source("gw", RateFormat::kLiteLlmProxy, proxy_server.url())};
    settings.rates_fetch_timeout_ms = 5000;

    const auto start = std::chrono::steady_clock::now();
    const auto outcome = FetchAndUpdateRates(settings, harness.store, rates);
    const auto elapsed = std::chrono::steady_clock::now() - start;

    CHECK(outcome.ok);
    CHECK(outcome.updated == 3);
    for (const auto& source : outcome.sources) CHECK(source.updated == 1);
    CHECK(elapsed < kDelay * 2);  // well under the 3x sequential sum
}

TEST_CASE("a rate source's api_key is sent as a bearer; an unkeyed one sends none",
          "[cost_tracker]") {
    Harness harness;
    LoopbackJsonServer keyed(
        R"({"data":[{"model_name":"m","model_info":{"input_cost_per_token":0.000001}}]})");
    LoopbackJsonServer open(R"({"m2": {"input_cost_per_token": 0.000001, "output_cost_per_token": 0.000001}})");

    CostSettings settings;
    settings.rate_sources = {Source("gw", RateFormat::kLiteLlmProxy, keyed.url(), "sekrit"),
                             Source("litellm", RateFormat::kLiteLlm, open.url())};
    settings.rates_fetch_timeout_ms = 2000;
    RateSources sources;
    sources.fetched_sources = settings.FetchedTiers();
    RateTable rates(sources, &harness.storage);

    const auto outcome = FetchAndUpdateRates(settings, harness.store, rates);
    CHECK(outcome.ok);
    CHECK(keyed.received().find("Authorization: Bearer sekrit\r\n") != std::string::npos);
    CHECK(open.received().find("Authorization") == std::string::npos);
    // Each snapshot lands under its own source's key and reaches the table.
    CHECK(harness.store.GetFetchedRates("gw"));
    CHECK(harness.store.GetFetchedRates("litellm"));
    CHECK(rates.Resolve({}, "m"));
    CHECK(rates.Resolve({}, "m2"));
}

TEST_CASE("the startup refresh gate fetches only when a snapshot is stale", "[cost_tracker]") {
    Harness harness;
    CostSettings settings;  // default 7-day horizon

    const auto now = std::chrono::duration_cast<std::chrono::seconds>(
                         std::chrono::system_clock::now().time_since_epoch())
                         .count();
    const FetchedRates fresh{"t", now, {{"m", Rate{1.0, 1.0}}}};
    const FetchedRates old{"t", now - 8 * 86400, {{"m", Rate{1.0, 1.0}}}};
    const FetchedRates boundary{"t", now - 6 * 86400, {{"m", Rate{1.0, 1.0}}}};

    using Snapshots = std::vector<std::optional<FetchedRates>>;
    // No cache at all: the first boot fetches.
    CHECK(RefreshRatesDue(Snapshots{std::nullopt, std::nullopt}, settings));
    // Any tier stale (or timestamp-less: a pre-fetched_at_unix cache) is
    // enough -- one tier of prices silently aging out is what the gate exists
    // to prevent.
    CHECK(RefreshRatesDue(Snapshots{old, fresh}, settings));
    CHECK(RefreshRatesDue(Snapshots{fresh, fresh, old}, settings));
    CHECK(RefreshRatesDue(Snapshots{FetchedRates{"t", 0, {}}, fresh}, settings));
    CHECK(RefreshRatesDue(Snapshots{fresh, std::nullopt}, settings));
    // Fresh everywhere: skip. (The boundary case sits one day inside the
    // 7-day window; "at least 7 days" is covered by `old`.)
    CHECK_FALSE(RefreshRatesDue(Snapshots{fresh, fresh}, settings));
    CHECK_FALSE(RefreshRatesDue(Snapshots{fresh, boundary}, settings));
    // No sources configured: nothing to fetch, whatever the horizon.
    CHECK_FALSE(RefreshRatesDue(Snapshots{}, settings));
    // rates_refresh_days == 0 means fetch on every start, fresh or not.
    CostSettings always;
    always.rates_refresh_days = 0;
    CHECK(RefreshRatesDue(Snapshots{fresh, fresh}, always));
    CHECK_FALSE(RefreshRatesDue(Snapshots{}, always));
}

TEST_CASE("the startup refresh runs in the background and teardown joins it", "[cost_tracker]") {
    Harness harness;
    RateSources sources;
    sources.config_rates = nlohmann::json::parse(R"({"m1": {"input": 2.0, "output": 0.0}})");
    RateTable rates(sources, &harness.storage);
    // Unroutable ports: the worker runs its full (bounded) fetch and fails,
    // which is exactly the shape the teardown join must tolerate.
    CostSettings settings;
    settings.rate_sources = UnroutableSources();
    settings.rates_fetch_timeout_ms = 2000;

    RatesRefresher refresher(settings, harness.store, rates, &harness.storage, nullptr);
    // No cache: the gate opens.
    refresher.MaybeStart();

    // Shutdown is the real teardown path (minimal_plugin_shutdown): it joins
    // the worker. The suite surviving it (no hang, no ASan use-after-free) IS
    // the assertion; the order mirrors main()'s -- the join first, then
    // everything the worker can still touch.
    refresher.Shutdown();
}

TEST_CASE("the startup refresh is a pending task while it runs, and shutdown cancels it",
          "[cost_tracker][rates_refresh]") {
    // A listener that accepts and never answers: the fetch stays in flight
    // until something stops it, so nothing below races its natural end.
    const int listener = ::socket(AF_INET, SOCK_STREAM, 0);
    REQUIRE(listener >= 0);
    // Closed however the test ends: a failed REQUIRE below must not leak it.
    struct CloseListener {
        int fd;
        ~CloseListener() { ::close(fd); }
    } close_listener{listener};
    sockaddr_in addr{};
    addr.sin_family = AF_INET;
    addr.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    REQUIRE(::bind(listener, reinterpret_cast<sockaddr*>(&addr), sizeof(addr)) == 0);
    REQUIRE(::listen(listener, 4) == 0);
    socklen_t len = sizeof(addr);
    REQUIRE(::getsockname(listener, reinterpret_cast<sockaddr*>(&addr), &len) == 0);
    const std::string url = "http://127.0.0.1:" + std::to_string(ntohs(addr.sin_port)) + "/r.json";

    Harness harness;
    RateTable rates(RateSources{}, &harness.storage);
    CostSettings settings;
    settings.rate_sources = {Source("silent", RateFormat::kOpenRouter, url)};
    settings.rates_fetch_timeout_ms = 60000;
    lifetime::PendingTasks tasks;
    RatesRefresher refresher(settings, harness.store, rates, &harness.storage, &tasks);
    // Joined however the test ends: a failed REQUIRE must not destroy a
    // joinable worker.
    struct Join {
        RatesRefresher& refresher;
        ~Join() { refresher.Shutdown(); }
    } join{refresher};

    // Pending from MaybeStart's return -- begun on the registering thread,
    // before any server could listen -- not from whenever the worker runs.
    refresher.MaybeStart();
    REQUIRE(tasks.Count() == 1);
    CHECK(tasks.Snapshot().front().name == "cost-tracker: rates refresh");

    // The server's cancel signal abandons the download; the task ends with
    // the worker, well before the fetch's own timeout.
    tasks.CancelAll();
    const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(30);
    while (tasks.Count() != 0 && std::chrono::steady_clock::now() < deadline) {
        std::this_thread::sleep_for(std::chrono::milliseconds(10));
    }
    CHECK(tasks.Count() == 0);
}

namespace {

class LineSink final : public spdlog::sinks::base_sink<std::mutex> {
public:
    std::vector<std::string> lines;

protected:
    void sink_it_(const spdlog::details::log_msg& msg) override {
        lines.emplace_back(msg.payload.data(), msg.payload.size());
    }
    void flush_() override {}
};

}  // namespace

TEST_CASE("rates refresh: a source no longer configured has its cached prices dropped",
          "[cost_tracker][rates_refresh]") {
    Harness harness;
    RateTable rates(RateSources{}, &harness.storage);
    CostSettings settings;
    settings.rate_sources = UnroutableSources();   // openrouter, litellm
    settings.rates_refresh_days = 7;
    const auto now = std::chrono::duration_cast<std::chrono::seconds>(
                         std::chrono::system_clock::now().time_since_epoch())
                         .count();
    for (const char* name : {"openrouter", "litellm", "LiteLLM", "OpenRouter"}) {
        harness.store.SetFetchedRates(name, FetchedRates{"2026-10-07T10:00:00Z", now - 60, {}});
    }

    auto sink = std::make_shared<LineSink>();
    const auto previous = spdlog::default_logger();
    spdlog::set_default_logger(std::make_shared<spdlog::logger>("capture", sink));
    {
        RatesRefresher refresher(settings, harness.store, rates, &harness.storage, nullptr);
        refresher.MaybeStart();   // fresh: prunes, fetches nothing
        refresher.Shutdown();
    }
    spdlog::set_default_logger(previous);

    // The renamed spellings are gone; the configured ones stay, and stay fresh.
    CHECK_FALSE(harness.store.GetFetchedRates("LiteLLM").has_value());
    CHECK_FALSE(harness.store.GetFetchedRates("OpenRouter").has_value());
    CHECK(harness.store.GetFetchedRates("openrouter").has_value());
    CHECK(harness.store.GetFetchedRates("litellm").has_value());
    REQUIRE(sink->lines.size() == 2);
    CHECK(sink->lines[0] ==
          "cost-tracker: dropped the cached prices of LiteLLM, OpenRouter -- no longer in "
          "rate_sources");

    // Nothing left to prune: no line about it.
    CHECK(harness.store.PruneFetchedRates({"openrouter", "litellm"}).empty());
}

TEST_CASE("rates refresh: fresh snapshots say so at startup and fetch nothing",
          "[cost_tracker][rates_refresh]") {
    Harness harness;
    RateTable rates(RateSources{}, &harness.storage);
    CostSettings settings;
    settings.rate_sources = UnroutableSources();
    settings.rates_refresh_days = 7;
    const auto now = std::chrono::duration_cast<std::chrono::seconds>(
                         std::chrono::system_clock::now().time_since_epoch())
                         .count();
    harness.store.SetFetchedRates("openrouter", FetchedRates{"2026-10-07T10:00:00Z", now - 60, {}});
    harness.store.SetFetchedRates("litellm", FetchedRates{"2026-10-06T10:00:00Z", now - 3600, {}});

    auto sink = std::make_shared<LineSink>();
    const auto previous = spdlog::default_logger();
    spdlog::set_default_logger(std::make_shared<spdlog::logger>("capture", sink));
    {
        RatesRefresher refresher(settings, harness.store, rates, &harness.storage, nullptr);
        refresher.MaybeStart();
        refresher.Shutdown();   // nothing started: returns at once
    }
    spdlog::set_default_logger(previous);

    REQUIRE(sink->lines.size() == 1);
    CHECK(sink->lines[0] ==
          "cost-tracker: pricing snapshots are fresh (oldest fetched 2026-10-06T10:00:00Z, "
          "refreshed every 7 day(s)); not refreshing at startup");
}

namespace {

// Collects what the hub pushes; Push() fails once `alive` is cleared -- the
// subscriber-went-away signal the RPC layer's sink gives.
class RecordingSink final : public plugins::PluginSubscriptionSink {
public:
    bool Push(std::string json_payload) override {
        std::lock_guard<std::mutex> lock(mtx_);
        ++pushes_;
        if (!alive_) return false;
        payloads_.push_back(nlohmann::json::parse(json_payload));
        return true;
    }
    void Kill() {
        std::lock_guard<std::mutex> lock(mtx_);
        alive_ = false;
    }
    int PushCount() {
        std::lock_guard<std::mutex> lock(mtx_);
        return pushes_;
    }
    // The latest "totals" push for `session_id`, if any.
    std::optional<nlohmann::json> Totals(const std::string& session_id) {
        std::lock_guard<std::mutex> lock(mtx_);
        for (auto it = payloads_.rbegin(); it != payloads_.rend(); ++it) {
            if (it->value("type", "") == "totals" && it->value("session_id", "") == session_id) {
                return *it;
            }
        }
        return std::nullopt;
    }
    bool SawHeartbeat() {
        std::lock_guard<std::mutex> lock(mtx_);
        for (const auto& payload : payloads_) {
            if (payload.value("type", "") == "heartbeat") return true;
        }
        return false;
    }

private:
    std::mutex mtx_;
    bool alive_ = true;
    int pushes_ = 0;
    std::vector<nlohmann::json> payloads_;
};

template <typename Pred>
bool WaitUntil(Pred&& pred, std::chrono::milliseconds timeout = std::chrono::seconds(3)) {
    const auto start = std::chrono::steady_clock::now();
    while (std::chrono::steady_clock::now() - start < timeout) {
        if (pred()) return true;
        std::this_thread::sleep_for(std::chrono::milliseconds(1));
    }
    return pred();
}

}  // namespace

TEST_CASE("the session index walks subtrees and ancestors, learning edges live",
          "[cost_tracker]") {
    Harness harness;
    harness.store.AppendTurn("root", "", "", Turn("m1", 1, 0));
    harness.store.AppendTurn("child", "root", "", Turn("m1", 1, 0));
    harness.store.AppendTurn("other", "", "", Turn("m1", 1, 0));

    CHECK(harness.index.Subtree("root") == std::vector<std::string>{"root", "child"});
    CHECK(harness.index.Ancestors("child") == std::vector<std::string>{"root"});
    CHECK(harness.index.Ancestors("root").empty());

    // After the lazy build, a new subagent is only known through Note() --
    // the observer's job; without it the roll-up would silently miss it.
    harness.index.Note("grandchild", "child");
    CHECK(harness.index.Subtree("root") ==
          std::vector<std::string>{"root", "child", "grandchild"});
    CHECK(harness.index.Ancestors("grandchild") == std::vector<std::string>{"child", "root"});

    // A forged cycle still terminates.
    harness.index.Note("a", "b");
    harness.index.Note("b", "a");
    CHECK(harness.index.Subtree("a").size() == 2);
    CHECK(harness.index.Ancestors("a").size() == 1);
}

TEST_CASE("the observer's rounds push live totals to the session and its ancestors",
          "[cost_tracker][rpc]") {
    Harness harness;
    RateSources sources;
    sources.config_rates = nlohmann::json::parse(R"({"m1": {"input": 2.0, "output": 0.0}})");
    RateTable rates(sources, &harness.storage);
    harness.store.AppendTurn("root", "", "", Turn("m1", 1000000, 0));    // $2
    CostRpcService service(harness.store, rates, CostSettings{}, harness.in_flight,
                           harness.index);
    TotalsHub hub(harness.index,
                  [&service](const std::vector<std::string>& ids) {
                      return service.SubtreeTotalsMany(ids);
                  },
                  std::chrono::milliseconds(10), std::chrono::milliseconds(1));
    CostSessionObserver observer(harness.store, harness.in_flight, &harness.index, &hub);

    auto sink = std::make_shared<RecordingSink>();
    hub.AddSink(sink);

    // A subagent the index has never seen spends mid-turn: both it and its
    // parent's roll-up are pushed.
    agent::SessionInfo info;
    info.session_id = "child";
    info.launched_by_session_id = "root";
    info.depth = 1;
    agent::RoundUsage round;
    round.model = "m1";
    round.usage = llm::Usage{500000, 0, 0, 0};   // $1
    observer.OnProviderRound(info, round);

    REQUIRE(WaitUntil([&] { return sink->Totals("root").has_value(); }));
    REQUIRE(WaitUntil([&] { return sink->Totals("child").has_value(); }));
    CHECK(sink->Totals("root")->at("total_cost") == 3.0);
    CHECK(sink->Totals("root")->at("includes_subagents") == true);
    CHECK(sink->Totals("root")->at("in_flight") == true);
    CHECK(sink->Totals("child")->at("total_cost") == 1.0);

    // Idle: heartbeats keep the stream stoppable.
    CHECK(WaitUntil([&] { return sink->SawHeartbeat(); }));

    // A subscriber that went away is dropped, not pushed to forever.
    sink->Kill();
    REQUIRE(WaitUntil([&] { return sink->PushCount() > 0; }));
    std::this_thread::sleep_for(std::chrono::milliseconds(50));
    const int after_drop = sink->PushCount();
    std::this_thread::sleep_for(std::chrono::milliseconds(50));
    CHECK(sink->PushCount() == after_drop);
    hub.Shutdown();
}

TEST_CASE("a storage error building the index does not take the push thread down",
          "[cost_tracker][rpc]") {
    // Ancestor expansion ran outside the per-id try: the index's first build
    // listing the store threw out of the hub's thread -- std::terminate. And
    // the index marked itself built before that listing, so it stayed empty
    // for good; it retries now.
    Harness harness;
    harness.store.AppendTurn("child", "root", "", Turn("m1", 1000, 0));
    const auto exec = [&harness](const char* sql) {
        sqlite3* raw = nullptr;
        REQUIRE(sqlite3_open((harness.dir.path() / "plugin_storage.db").c_str(), &raw) ==
                SQLITE_OK);
        REQUIRE(sqlite3_exec(raw, sql, nullptr, nullptr, nullptr) == SQLITE_OK);
        REQUIRE(sqlite3_close(raw) == SQLITE_OK);
    };
    exec("ALTER TABLE plugin_kv RENAME TO plugin_kv_hidden;");
    REQUIRE_THROWS(harness.store.SessionIds());  // the fault the index build meets

    TotalsHub hub(harness.index,
                  [](const std::vector<std::string>& ids) {
                      return std::vector<std::optional<nlohmann::json>>(
                          ids.size(), nlohmann::json{{"turns", 1}});
                  },
                  std::chrono::milliseconds(10), std::chrono::milliseconds(1));
    auto sink = std::make_shared<RecordingSink>();
    hub.AddSink(sink);
    hub.MarkDirty("s1");
    // The session is still pushed, and the thread lives on to push the next.
    CHECK(WaitUntil([&] { return sink->Totals("s1").has_value(); }, std::chrono::seconds(30)));

    // The store recovers: the next query builds the index, child -> root.
    exec("ALTER TABLE plugin_kv_hidden RENAME TO plugin_kv;");
    hub.MarkDirty("child");
    CHECK(WaitUntil([&] { return sink->Totals("child").has_value(); },
                    std::chrono::seconds(30)));
    CHECK(WaitUntil([&] { return sink->Totals("root").has_value(); },
                    std::chrono::seconds(30)));
    hub.Shutdown();
}

TEST_CASE("a push computes a session and its ancestors in one batch", "[cost_tracker][rpc]") {
    // Regression: each widened id was computed alone, so a grandchild's turn
    // read the grandchild's history three times (its own subtree, its
    // parent's, the root's) and folded it three times.
    Harness harness;
    harness.store.AppendTurn("root", "", "", Turn("m1", 1, 0));
    harness.store.AppendTurn("child", "root", "", Turn("m1", 1, 0));
    harness.store.AppendTurn("grandchild", "child", "", Turn("m1", 1, 0));
    std::mutex mtx;
    std::vector<std::vector<std::string>> batches;  // read on this thread only
    TotalsHub hub(
        harness.index,
        [&](const std::vector<std::string>& ids) {
            std::lock_guard<std::mutex> lock(mtx);
            batches.push_back(ids);
            return std::vector<std::optional<nlohmann::json>>(ids.size(),
                                                              nlohmann::json{{"turns", 1}});
        },
        std::chrono::milliseconds(10), std::chrono::milliseconds(1));
    auto sink = std::make_shared<RecordingSink>();
    hub.AddSink(sink);
    hub.MarkDirty("grandchild");
    REQUIRE(WaitUntil([&] { return sink->Totals("root").has_value(); }));
    hub.Shutdown();
    std::lock_guard<std::mutex> lock(mtx);
    REQUIRE(batches.size() == 1);
    CHECK(batches[0] == std::vector<std::string>{"child", "grandchild", "root"});
    CHECK(sink->Totals("child").has_value());
    CHECK(sink->Totals("grandchild").has_value());
}

TEST_CASE("one pass over overlapping subtrees answers what each alone would",
          "[cost_tracker][rpc]") {
    // Each member is folded once and the roll-ups sum the members' totals:
    // the figures, flags and parents match the turn-by-turn fold.
    Harness harness;
    RateSources sources;
    sources.config_rates = nlohmann::json::parse(R"({"m1": {"input": 2.0, "output": 8.0}})");
    RateTable rates(sources, &harness.storage);
    harness.store.AppendTurn("root", "", "", Turn("m1", 1000000, 250000));
    harness.store.AppendTurn("child", "root", "", Turn("m1", 500000, 0));
    harness.store.AppendTurn("child", "root", "", Turn("m2", 10, 10));          // no rate
    harness.store.AppendTurn("grandchild", "child", "", Turn("m1", 7, 0, 0, 0, false));
    TurnRecord partial = Turn("m1", 250000, 0);
    partial.usage.usage_partial = true;
    harness.store.AppendTurn("grandchild", "child", "", partial);
    agent::RoundUsage round;
    round.model = "m1";
    round.usage = llm::Usage{125000, 0, 0, 0};
    harness.in_flight.RecordRound("grandchild", round);
    CostRpcService service(harness.store, rates, CostSettings{}, harness.in_flight,
                           harness.index);

    const std::vector<std::string> ids{"grandchild", "root", "nothing", "child"};
    const auto many = service.SubtreeTotalsMany(ids);
    REQUIRE(many.size() == ids.size());
    for (std::size_t i = 0; i < ids.size(); ++i) {
        CAPTURE(ids[i]);
        CHECK(many[i] == service.SubtreeTotals(ids[i]));
    }
    CHECK_FALSE(many[2].has_value());
    const nlohmann::json& root = *many[1];
    CHECK(root.at("turns") == 6);
    CHECK(root.at("unpriced_turns") == 2);  // m2 has no rate; one turn unreported
    CHECK(root.at("partial_turns") == 1);
    CHECK(root.at("total_cost_known") == false);
    CHECK(root.at("in_flight") == true);
    CHECK(root.at("total_cost").get<double>() == Catch::Approx(2.0 + 2.0 + 1.0 + 0.5 + 0.25));
    CHECK(many[3]->at("parent_session_id") == "root");

    // The turn-by-turn fold of the same turns gives the same rows.
    std::vector<TurnRecord> all;
    for (const auto& id : {"root", "child", "grandchild"}) {
        const auto history = harness.store.Load(id);
        all.insert(all.end(), history.turns.begin(), history.turns.end());
    }
    const auto live = harness.in_flight.Records("grandchild");
    all.insert(all.end(), live.begin(), live.end());
    const nlohmann::json folded =
        TotalsAsJson(Aggregate("root", "", all, rates.Resolver()));
    CHECK(root.at("models") == folded.at("models"));
}

TEST_CASE("a rewound-away session pushes turns:0, not its old figure", "[cost_tracker][rpc]") {
    Harness harness;
    RateTable rates(RateSources{}, &harness.storage);
    harness.store.AppendTurn("s1", "", "", Turn("m1", 1000, 0, 0, 0, true, 5, 6));
    CostRpcService service(harness.store, rates, CostSettings{}, harness.in_flight,
                           harness.index);
    TotalsHub hub(harness.index,
                  [&service](const std::vector<std::string>& ids) {
                      return service.SubtreeTotalsMany(ids);
                  },
                  std::chrono::milliseconds(10), std::chrono::milliseconds(1));
    CostSessionObserver observer(harness.store, harness.in_flight, &harness.index, &hub);
    auto sink = std::make_shared<RecordingSink>();
    hub.AddSink(sink);

    agent::SessionInfo info;
    info.session_id = "s1";
    observer.OnSessionRewound(info, 0);
    REQUIRE(WaitUntil([&] { return sink->Totals("s1").has_value(); }));
    CHECK(sink->Totals("s1")->at("turns") == 0);
    hub.Shutdown();
}

TEST_CASE("the endpoint answers calls like .rpc and serves only the totals stream",
          "[cost_tracker][rpc]") {
    Harness harness;
    RateSources sources;
    sources.config_rates = nlohmann::json::parse(R"({"m1": {"input": 2.0, "output": 8.0}})");
    RateTable rates(sources, &harness.storage);
    harness.store.AppendTurn("s1", "root", "", Turn("m1", 1000000, 500000));
    CostRpcService service(harness.store, rates, CostSettings{}, harness.in_flight,
                           harness.index);
    TotalsHub hub(harness.index,
                  [&service](const std::vector<std::string>& ids) {
                      return service.SubtreeTotalsMany(ids);
                  });
    CostEndpoint endpoint(service, hub);

    const std::string payload = R"({"session_id": "s1"})";
    CHECK(nlohmann::json::parse(endpoint.Call("totals", payload)) ==
          nlohmann::json::parse(service.Handle("totals", payload).payload));
    // A plugin-domain refusal fails the call as a PluginRefusal: an answer,
    // not a plugin fault.
    CHECK_THROWS_AS(endpoint.Call("totals", R"({"session_id": "nope"})"),
                    plugins::PluginRefusal);

    CHECK(endpoint.Subscribe("totals", "{}", std::make_shared<RecordingSink>()));
    CHECK(!endpoint.Subscribe("list", "{}", std::make_shared<RecordingSink>()));
    hub.Shutdown();
}

TEST_CASE("cost-tracker refuses a bad configured price, naming the entry; a partial one is fine",
          "[cost_tracker][config]") {
    // A negative or non-number price used to vanish silently in the rate
    // table: the model then priced as unknown with no hint why.
    const auto ok = ParseCostSettings(nlohmann::json::parse(
        R"({"rates": {"gpt-x": {"input": 1.5}, "claude-y": {"input": 3, "output": 15}}})"));
    CHECK(ok.rates.at("gpt-x").at("input") == 1.5);
    CHECK_THROWS_WITH(
        ParseCostSettings(nlohmann::json::parse(R"({"rates": {"gpt-x": {"input": -1}}})")),
        Catch::Matchers::ContainsSubstring("rates.gpt-x.input"));
    CHECK_THROWS_WITH(
        ParseCostSettings(nlohmann::json::parse(R"({"rates": {"gpt-x": {"input": "cheap"}}})")),
        Catch::Matchers::ContainsSubstring("rates.gpt-x.input"));
    CHECK_THROWS_WITH(
        ParseCostSettings(nlohmann::json::parse(R"({"rates": {"gpt-x": {"inptu": 1}}})")),
        Catch::Matchers::ContainsSubstring("rates.gpt-x.inptu"));
}

TEST_CASE("a billed compaction call is its own record, priced once, kept on rewind",
          "[cost_tracker][billing]") {
    // The summarizer's call was never billed. It lands as its own record at
    // its own model's rate -- never in the in-flight rounds, so the totals
    // count it once -- and a rewind keeps it: the call happened.
    Harness harness;
    CostSessionObserver observer(harness.store, harness.in_flight);
    agent::SessionInfo info;
    info.session_id = "s1";

    observer.OnBilledCall(info, agent::BilledCall{"small-model", llm::Usage{5000, 300, 0, 0},
                                                  false, "compaction", {}});
    auto history = harness.store.Load("s1");
    REQUIRE(history.turns.size() == 1);
    CHECK(history.turns[0].model == "small-model");
    CHECK(history.turns[0].usage.input_tokens == 5000);
    CHECK(history.turns[0].usage.usage_reported);
    CHECK(harness.in_flight.Records("s1").empty());

    // Estimated: recorded as having happened, never priced.
    observer.OnBilledCall(info, agent::BilledCall{"small-model", llm::Usage{4000, 0, 0, 0},
                                                  true, "compaction", {}});
    history = harness.store.Load("s1");
    REQUIRE(history.turns.size() == 2);
    CHECK_FALSE(history.turns[1].usage.usage_reported);

    observer.OnSessionRewound(info, 0);
    CHECK(harness.store.Load("s1").turns.size() == 2);
}

namespace {

// One run group: "g" with members s1 and s2 ("s1" is the command fixture's
// session).
GroupDirectory OneGroup(std::vector<std::string> members = {"s1", "s2"}) {
    GroupDirectory groups;
    groups.group_of = [members](const std::string& id) -> std::optional<agent::SessionGroupInfo> {
        if (std::find(members.begin(), members.end(), id) == members.end()) return std::nullopt;
        agent::SessionGroupInfo info;
        info.group_id = "g";
        info.name = "research";
        info.title = "Market research";
        return info;
    };
    groups.members = [members](const std::string& id) -> std::optional<std::vector<std::string>> {
        if (id != "g") return std::nullopt;
        return members;
    };
    return groups;
}

}  // namespace

TEST_CASE("group directory: a host without core's session support answers no group question",
          "[cost_tracker][groups]") {
    CHECK_FALSE(SessionSupportGroups(nullptr).available());
    // A registry without the service: "cannot tell", never "in no group".
    plugins::ServiceRegistry services;
    CHECK_FALSE(SessionSupportGroups(&services).available());
}

TEST_CASE("group rollup: the totals RPC sums every member's subtree, split by member",
          "[cost_tracker][rpc][groups]") {
    Harness harness;
    RateSources sources;
    sources.config_rates = nlohmann::json::parse(R"({"m1": {"input": 2.0, "output": 8.0}})");
    RateTable rates(sources, &harness.storage);
    harness.store.AppendTurn("s1", "", "", Turn("m1", 1000000, 0));        // $2
    harness.store.AppendTurn("s1-sub", "s1", "", Turn("m1", 500000, 0));   // $1, s1's subagent
    harness.store.AppendTurn("s2", "", "", Turn("m1", 0, 500000));         // $4
    harness.store.AppendTurn("outsider", "", "", Turn("m1", 1000000, 0));  // not a member
    agent::RoundUsage round;
    round.model = "m1";
    round.usage.input_tokens = 250000;   // $0.50, s2 still running
    round.turn = 3;
    harness.in_flight.RecordRound("s2", round);
    CostRpcService service(harness.store, rates, CostSettings{}, harness.in_flight, harness.index,
                           SpendClock::System(), {}, OneGroup());

    const auto reply = service.Handle("totals", R"({"group": "g"})");
    REQUIRE(reply.ok);
    const auto body = nlohmann::json::parse(reply.payload);
    CHECK(body.at("group_id") == "g");
    CHECK(body.at("total_cost") == 7.5);
    CHECK(body.at("in_flight") == true);
    REQUIRE(body.at("members").size() == 2);
    // Most spend first; each member with its subagents.
    CHECK(body.at("members").at(0).at("session_id") == "s2");
    CHECK(body.at("members").at(0).at("total_cost") == 4.5);
    CHECK(body.at("members").at(0).at("in_flight") == true);
    CHECK(body.at("members").at(1).at("session_id") == "s1");
    CHECK(body.at("members").at(1).at("total_cost") == 3.0);
    CHECK(body.at("members").at(1).at("includes_subagents") == true);

    // An unreadable member history is not $0: the member and the group are
    // floors.
    harness.storage.Set(kStorageNamespace, std::string(kSessionKeyPrefix) + "s1-sub", "{no");
    const auto floor = nlohmann::json::parse(service.Handle("totals", R"({"group": "g"})").payload);
    CHECK(floor.at("skipped_sessions") == 1);
    CHECK(floor.at("total_cost_known") == false);
    CHECK(floor.at("members").at(1).at("session_id") == "s1");
    CHECK(floor.at("members").at(1).at("total_cost_known") == false);
    CHECK(floor.at("members").at(0).at("total_cost_known") == true);

    CHECK_FALSE(service.Handle("totals", R"({"group": "nope"})").ok);
    CHECK_FALSE(service.Handle("totals", R"({"group": 5})").ok);
    CHECK_FALSE(service.Handle("totals", R"({"group": "g", "session_id": "s1"})").ok);
    CostRpcService blind(harness.store, rates, CostSettings{}, harness.in_flight, harness.index);
    const auto refused = blind.Handle("totals", R"({"group": "g"})");
    CHECK_FALSE(refused.ok);
    CHECK(refused.error.find("cannot list run groups") != std::string::npos);
}

TEST_CASE("/cost group shows the session's group total, split by member",
          "[cost_tracker][commands][groups]") {
    Harness harness;
    RateSources sources;
    sources.config_rates = nlohmann::json::parse(R"({"m1": {"input": 2.0, "output": 8.0}})");
    RateTable rates(sources, &harness.storage);
    harness.store.AppendTurn("s1", "", "", Turn("m1", 1000000, 0));   // $2
    harness.store.AppendTurn("s2", "", "", Turn("m1", 0, 500000));    // $4

    SECTION("a member's session") {
        testing::CommandFixture fixture;
        fixture.registry.Register(std::make_unique<CostCommand>(
            harness.store, rates, harness.in_flight, SpendClock::System(), StoredProjects{},
            &harness.index, OneGroup()));
        const auto result = fixture.Run("cost", {"group"});
        REQUIRE(result.status == Status::kOk);
        CHECK(result.message.find("group research (Market research): 2 member(s)") !=
              std::string::npos);
        CHECK(result.message.find("est. $6.0000") != std::string::npos);
        const auto s2 = result.message.find("$4.0000  s2");
        const auto s1 = result.message.find("$2.0000  s1");
        CHECK(s2 != std::string::npos);
        CHECK(s1 != std::string::npos);
        CHECK(s2 < s1);
    }
    SECTION("a member's subagent reports its root's group") {
        harness.index.Note("s1", "root");   // the fixture's session is root's subagent
        testing::CommandFixture fixture;
        fixture.registry.Register(std::make_unique<CostCommand>(
            harness.store, rates, harness.in_flight, SpendClock::System(), StoredProjects{},
            &harness.index, OneGroup({"root", "s2"})));
        const auto result = fixture.Run("cost", {"group"});
        REQUIRE(result.status == Status::kOk);
        // root's subtree holds s1's $2.
        CHECK(result.message.find("$2.0000  root") != std::string::npos);
    }
    SECTION("members that cannot be listed") {
        GroupDirectory groups = OneGroup();
        groups.members = [](const std::string&) -> std::optional<std::vector<std::string>> {
            return std::nullopt;
        };
        testing::CommandFixture fixture;
        fixture.registry.Register(std::make_unique<CostCommand>(
            harness.store, rates, harness.in_flight, SpendClock::System(), StoredProjects{},
            &harness.index, groups));
        const auto result = fixture.Run("cost", {"group"});
        CHECK(result.status == Status::kError);
        CHECK(result.message.find("cannot be listed") != std::string::npos);
    }
    SECTION("a session in no group, or a server without groups") {
        testing::CommandFixture fixture;
        fixture.registry.Register(std::make_unique<CostCommand>(
            harness.store, rates, harness.in_flight, SpendClock::System(), StoredProjects{},
            &harness.index, OneGroup({"s2"})));
        auto result = fixture.Run("cost", {"group"});
        CHECK(result.status == Status::kError);
        CHECK(result.message.find("in no run group") != std::string::npos);
        testing::CommandFixture blind;
        blind.registry.Register(std::make_unique<CostCommand>(harness.store, rates,
                                                              harness.in_flight));
        result = blind.Run("cost", {"group"});
        CHECK(result.status == Status::kError);
        CHECK(result.message.find("cannot tell") != std::string::npos);
    }
    SECTION("a group the host could not read is an error, not \"no group\"") {
        // Core's lookup folded a store error into "no group": /cost group
        // then said the session was in none, and the budget gate refused
        // as for an ungrouped run.
        struct UnreadableGroups final : agent::SessionSupportService {
            std::optional<agent::SessionLlm> LlmForSession(const std::string&) override {
                return std::nullopt;
            }
            std::optional<agent::SessionLlm> ResolveModelRef(const std::string&) override {
                return std::nullopt;
            }
            std::shared_ptr<const session::SessionReader> HistoryFor(
                const std::string&) override {
                return nullptr;
            }
            bool RenameSession(const std::string&, const std::string&) override { return false; }
            agent::SessionGroupLookup GroupOfSession(const std::string&) override {
                return {std::nullopt, /*failed=*/true};
            }
        } support;
        plugins::ServiceRegistry services;
        services.Provide(agent::kSessionSupportServiceName, &support);
        testing::CommandFixture fixture;
        fixture.registry.Register(std::make_unique<CostCommand>(
            harness.store, rates, harness.in_flight, SpendClock::System(), StoredProjects{},
            &harness.index, SessionSupportGroups(&services)));
        const auto result = fixture.Run("cost", {"group"});
        CHECK(result.status == Status::kError);
        CHECK(result.message.find("could not be read") != std::string::npos);
        CHECK(result.message.find("in no run group") == std::string::npos);
    }
    SECTION("a word after `group` is named as what was not understood") {
        testing::CommandFixture fixture;
        fixture.registry.Register(std::make_unique<CostCommand>(
            harness.store, rates, harness.in_flight, SpendClock::System(), StoredProjects{},
            &harness.index, OneGroup()));
        const auto result = fixture.Run("cost", {"group", "research"});
        CHECK(result.status == Status::kError);
        CHECK(result.message.find("unknown argument 'research'") != std::string::npos);
    }
}

// --- pre-1.3 review fixes ---------------------------------------------------

TEST_CASE("a turn whose record cannot be stored keeps its rounds in flight",
          "[cost_tracker][regression]") {
    // The rounds were cleared whether or not the append landed: on a storage
    // failure the spend existed nowhere, and a budget check failed open.
    Harness harness;
    CostSessionObserver observer(harness.store, harness.in_flight);
    agent::SessionInfo info;
    info.session_id = "s1";
    agent::RoundUsage round;
    round.model = "m1";
    round.usage = llm::Usage{1000, 10, 0, 0};
    round.turn = 1;
    observer.OnProviderRound(info, round);
    // A head the append cannot read refuses the append.
    harness.storage.Set(kStorageNamespace, std::string(kSessionKeyPrefix) + "s1", "{nope");
    agent::TurnSummary summary;
    summary.model = "m1";
    summary.turn = 1;
    summary.turn_usage = llm::Usage{1000, 10, 0, 0};
    observer.OnTurnCompleted(info, summary);
    const auto live = harness.in_flight.Records("s1");
    REQUIRE(live.size() == 1);
    CHECK(live[0].usage.input_tokens == 1000);
}

TEST_CASE("a stored read before the commit lock is redone when a write raced it",
          "[cost_tracker][regression]") {
    // /cost, the group roll-up and the totals decoded whole histories under
    // the commit lock every turn's commit waits on.
    Harness harness;
    int reads = 0;
    SECTION("the read runs outside the lock, and is current when nothing raced it") {
        bool lock_free_while_reading = false;
        const auto view = ReadThenLockCommits(harness.store, harness.in_flight, [&] {
            ++reads;
            // Another thread can take the commit lock meanwhile: it is not held.
            auto taken = std::async(std::launch::async,
                                    [&] { (void)harness.in_flight.LockCommits(); });
            lock_free_while_reading =
                taken.wait_for(std::chrono::seconds(5)) == std::future_status::ready;
        });
        CHECK(lock_free_while_reading);
        CHECK(view.stored_current);
        CHECK(view.lock.owns_lock());
        CHECK(reads == 1);
    }
    SECTION("a write during the read makes it read again") {
        const auto view = ReadThenLockCommits(harness.store, harness.in_flight, [&] {
            if (++reads == 1) harness.store.AppendTurn("s1", "", "", Turn("m1", 1, 0));
        });
        CHECK(view.stored_current);
        CHECK(reads == 2);
    }
    SECTION("writes racing every attempt leave the last read to redo under the lock") {
        const auto view = ReadThenLockCommits(harness.store, harness.in_flight, [&] {
            ++reads;
            harness.store.AppendTurn("s1", "", "", Turn("m1", 1, 0));
        });
        CHECK_FALSE(view.stored_current);
        CHECK(view.lock.owns_lock());
        CHECK(reads == kStoredReadAttempts);
    }
}

TEST_CASE("totals: an unreadable member makes the total a floor, never a whole figure",
          "[cost_tracker][rpc][regression]") {
    Harness harness;
    RateSources sources;
    sources.config_rates = nlohmann::json::parse(R"({"m1": {"input": 2.0, "output": 0.0}})");
    RateTable rates(sources, &harness.storage);
    harness.store.AppendTurn("root", "", "", Turn("m1", 1000000, 0));     // $2
    harness.store.AppendTurn("child", "root", "", Turn("m1", 500000, 0));  // $1, then lost
    CostRpcService service(harness.store, rates, CostSettings{}, harness.in_flight,
                           harness.index);
    (void)harness.index.Subtree("root");   // the edge known before the blob breaks
    harness.storage.Set(kStorageNamespace, std::string(kSessionKeyPrefix) + "child", "{nope");

    const auto reply = service.Handle("totals", R"({"session_id": "root"})");
    REQUIRE(reply.ok);
    const auto body = nlohmann::json::parse(reply.payload);
    CHECK(body.at("total_cost") == 2.0);
    CHECK(body.at("total_cost_known") == false);
    CHECK(body.at("skipped_sessions") == 1);

    // The unreadable session itself is not "nothing recorded": refused as
    // unreadable, and its body carries no turn count a reader takes for $0.
    const auto own = service.Handle("totals", R"({"session_id": "child"})");
    REQUIRE_FALSE(own.ok);
    CHECK(own.error.find("cannot be read") != std::string::npos);
    const auto bodies = service.SubtreeTotalsMany({"child"});
    REQUIRE(bodies.size() == 1);
    REQUIRE(bodies[0].has_value());
    CHECK_FALSE(bodies[0]->contains("turns"));
    CHECK(bodies[0]->at("skipped_sessions") == 1);
    CHECK(bodies[0]->at("parent_session_id") == "root");   // from the index
}

TEST_CASE("totals: a session's fold is read again only when its history or the rates move",
          "[cost_tracker][rpc][regression]") {
    // Every push re-read every subtree member's whole history, and any
    // session's write made every member's stale.
    Harness harness;
    RateSources sources;
    sources.config_rates = nlohmann::json::parse(R"({"m1": {"input": 2.0, "output": 0.0}})");
    RateTable rates(sources, &harness.storage);
    harness.store.AppendTurn("root", "", "", Turn("m1", 1000000, 0));     // $2
    harness.store.AppendTurn("child", "root", "", Turn("m1", 500000, 0));  // $1
    CostRpcService service(harness.store, rates, CostSettings{}, harness.in_flight,
                           harness.index);
    const auto total = [&] {
        return service.SubtreeTotalsMany({"root"}).front()->at("total_cost").get<double>();
    };
    CHECK(total() == 3.0);
    // Replaced behind the store's back (no write through it): a read of it
    // would fail, so a figure that holds shows it was not read.
    harness.storage.Set(kStorageNamespace, std::string(kSessionKeyPrefix) + "child", "{nope");
    CHECK(total() == 3.0);
    // Another session's write leaves the child's fold as it was...
    harness.store.AppendTurn("root", "", "", Turn("m1", 500000, 0));       // +$1
    CHECK(total() == 4.0);
    // ...a rates change folds every member again, and meets the broken blob.
    rates.SetConfigRates(nlohmann::json::parse(R"({"m1": {"input": 4.0, "output": 0.0}})"));
    const auto body = service.SubtreeTotalsMany({"root"}).front();
    CHECK(body->at("total_cost") == 6.0);
    CHECK(body->at("skipped_sessions") == 1);
}

TEST_CASE("totals: a session with only live rounds names the parent the index knows",
          "[cost_tracker][rpc]") {
    Harness harness;
    RateTable rates(RateSources{}, &harness.storage);
    harness.index.Note("child", "root");
    agent::RoundUsage round;
    round.model = "m1";
    round.usage = llm::Usage{1000, 0, 0, 0};
    harness.in_flight.RecordRound("child", round);
    CostRpcService service(harness.store, rates, CostSettings{}, harness.in_flight,
                           harness.index);
    const auto reply = service.Handle("totals", R"({"session_id": "child"})");
    REQUIRE(reply.ok);
    CHECK(nlohmann::json::parse(reply.payload).at("parent_session_id") == "root");
}

TEST_CASE("a deleted session's dropped rounds are pushed to its totals' subscribers",
          "[cost_tracker][rpc]") {
    Harness harness;
    RateTable rates(RateSources{}, &harness.storage);
    CostRpcService service(harness.store, rates, CostSettings{}, harness.in_flight,
                           harness.index);
    TotalsHub hub(harness.index,
                  [&service](const std::vector<std::string>& ids) {
                      return service.SubtreeTotalsMany(ids);
                  },
                  std::chrono::milliseconds(10), std::chrono::milliseconds(1));
    CostSessionObserver observer(harness.store, harness.in_flight, &harness.index, &hub);
    auto sink = std::make_shared<RecordingSink>();
    REQUIRE(hub.AddSink(sink));
    observer.OnSessionDeleted("s1");
    REQUIRE(WaitUntil([&] { return sink->Totals("s1").has_value(); }));
    CHECK(sink->Totals("s1")->at("turns") == 0);
    hub.Shutdown();
}

TEST_CASE("the totals stream is refused, with a reason, once the hub cannot keep it",
          "[cost_tracker][rpc]") {
    // Subscribe answered true for a sink the hub dropped: an open stream
    // nothing would ever push to.
    Harness harness;
    RateTable rates(RateSources{}, &harness.storage);
    CostRpcService service(harness.store, rates, CostSettings{}, harness.in_flight,
                           harness.index);
    TotalsHub hub(harness.index, [&service](const std::vector<std::string>& ids) {
        return service.SubtreeTotalsMany(ids);
    });
    CostEndpoint endpoint(service, hub);
    hub.Shutdown();
    CHECK_FALSE(hub.AddSink(std::make_shared<RecordingSink>()));
    CHECK_THROWS_AS(endpoint.Subscribe("totals", "{}", std::make_shared<RecordingSink>()),
                    plugins::PluginRefusal);
}

TEST_CASE("a negative token count never subtracts from a cost", "[cost_tracker][regression]") {
    Rate rate;
    rate.input_per_mtok = 1.0;
    rate.output_per_mtok = 1.0;
    const UsageRecord usage{1000000, -500000, 0, 0, true};
    CHECK(CostFor(rate, usage) == 1.0);
    TurnRecord turn = Turn("m1", 1000000, -500000);
    const auto totals = Aggregate("s", "", {turn}, [&rate](const PricedProvider&, const std::string&) {
        return std::optional<Rate>(rate);
    });
    CHECK(totals.total_cost == 1.0);
    REQUIRE(totals.models.size() == 1);
    CHECK(totals.models[0].output_tokens == 0);
}

TEST_CASE("a remote price that overflows once scaled prices nothing, never $inf",
          "[cost_tracker][regression]") {
    const auto litellm = IngestPrices(
        RateFormat::kLiteLlm,
        nlohmann::json::parse(R"({"big": {"input_cost_per_token": 1e303,
                                          "output_cost_per_token": 1e-6,
                                          "litellm_provider": "openai"},
                                  "ok": {"input_cost_per_token": 1e-6,
                                         "output_cost_per_token": 2e-6,
                                         "litellm_provider": "openai"}})"));
    CHECK(litellm.count("big") == 0);
    CHECK(litellm.count("ok") == 1);
    const auto openrouter = IngestPrices(
        RateFormat::kOpenRouter,
        nlohmann::json::parse(R"({"data": [{"id": "big", "pricing": {"prompt": "1e303",
                                                                     "completion": "1e-6"}}]})"));
    CHECK(openrouter.count("big") == 0);
}

TEST_CASE("a configured rate with neither an input nor an output price is refused",
          "[cost_tracker]") {
    CHECK_THROWS_AS(ParseCostSettings(nlohmann::json::parse(R"({"rates": {"m1": {"cache_read": 1.25}}})"),
                                      nullptr),
                    config::ConfigError);
    CHECK_THROWS_AS(ParseCostSettings(nlohmann::json::parse(R"({"rates": {"m1": {}}})"), nullptr),
                    config::ConfigError);
    CHECK_NOTHROW(ParseCostSettings(nlohmann::json::parse(R"({"rates": {"m1": {"output": 0}}})"),
                                    nullptr));
}

TEST_CASE("rates refresh: a start with nothing to fetch says so", "[cost_tracker][rates_refresh]") {
    Harness harness;
    RateTable rates(RateSources{}, &harness.storage);
    auto sink = std::make_shared<LineSink>();
    const auto previous = spdlog::default_logger();
    spdlog::set_default_logger(std::make_shared<spdlog::logger>("capture", sink));
    {
        CostSettings settings;
        settings.rate_sources.clear();
        RatesRefresher refresher(settings, harness.store, rates, &harness.storage, nullptr);
        refresher.MaybeStart();
        refresher.Shutdown();
        CostStore orphan(nullptr);
        RatesRefresher no_storage(settings, orphan, rates, nullptr, nullptr);
        no_storage.MaybeStart();
        no_storage.Shutdown();
    }
    spdlog::set_default_logger(previous);
    REQUIRE(sink->lines.size() == 2);
    CHECK(sink->lines[0] == "cost-tracker: no rate_sources configured; not refreshing at startup");
    CHECK(sink->lines[1].find("no plugin storage") != std::string::npos);
}

TEST_CASE("totals: an unreadable history is read and logged again only once it is written",
          "[cost_tracker][rpc][regression]") {
    Harness harness;
    RateTable rates(RateSources{}, &harness.storage);
    harness.storage.Set(kStorageNamespace, std::string(kSessionKeyPrefix) + "s1", "{nope");
    CostRpcService service(harness.store, rates, CostSettings{}, harness.in_flight,
                           harness.index);
    auto sink = std::make_shared<LineSink>();
    const auto previous = spdlog::default_logger();
    spdlog::set_default_logger(std::make_shared<spdlog::logger>("capture", sink));
    (void)service.SubtreeTotalsMany({"s1"});   // the index's build warns too
    const auto logged_once = sink->lines.size();
    (void)service.SubtreeTotalsMany({"s1"});
    const auto logged_twice = sink->lines.size();
    harness.storage.Set(kStorageNamespace, std::string(kSessionKeyPrefix) + "s1",
                        R"({"turns": []})");
    harness.store.AppendTurn("s1", "", "", Turn("m1", 1, 0));
    const auto after = service.SubtreeTotalsMany({"s1"});
    spdlog::set_default_logger(previous);
    CHECK(logged_once > 0);
    CHECK(logged_twice == logged_once);
    REQUIRE(after.front().has_value());
    CHECK(after.front()->at("turns") == 1);
}

TEST_CASE("a turn a fallback model took over is recorded and priced per model",
          "[cost_tracker][fallback]") {
    // TurnSummary::model names only the last model: priced at its rate, a
    // turn that fell back from a priced model to one with no price lost the
    // priced share too.
    Harness harness;
    CostSessionObserver observer(harness.store, harness.in_flight);
    agent::SessionInfo info;
    info.session_id = "s1";

    agent::TurnSummary turn;
    turn.first_seq = 3;
    turn.last_seq = 9;
    turn.model = "local-fallback";
    turn.turn_usage = llm::Usage{1'002'000, 300, 0, 0};  // the slices' sum
    agent::ModelUsage main;
    main.model = "claude";
    main.provider.name = "anthropic";
    main.usage = llm::Usage{1'000'000, 100, 0, 0};
    agent::ModelUsage fallback;
    fallback.model = "local-fallback";
    fallback.provider.name = "local";
    fallback.usage = llm::Usage{2000, 200, 0, 0};
    turn.usage_by_model = {main, fallback};
    observer.OnTurnCompleted(info, turn);

    const auto history = harness.store.Load("s1");
    REQUIRE(history.turns.size() == 2);
    CHECK(history.turns[0].model == "claude");
    CHECK(history.turns[0].provider.name == "anthropic");
    CHECK(history.turns[0].usage.input_tokens == 1'000'000);
    CHECK(history.turns[1].model == "local-fallback");
    CHECK(history.turns[1].usage.input_tokens == 2000);
    // One turn's records: the same seq range, so a rewind drops both.
    CHECK(history.turns[0].first_seq == 3);
    CHECK(history.turns[1].last_seq == 9);

    // The priced model's share is priced; only the fallback's is unknown.
    const auto totals = Aggregate("s1", "", history.turns,
                                  [](const PricedProvider&, const std::string& model) {
                                      return model == "claude" ? std::optional<Rate>{Rate{2.0, 8.0}}
                                                               : std::nullopt;
                                  });
    CHECK(totals.total_cost == Catch::Approx(2.0008));
    CHECK(totals.unpriced_turns == 1);

    observer.OnSessionRewound(info, 3);
    CHECK(harness.store.Load("s1").turns.empty());
}

TEST_CASE("a fallback turn's record agrees with its live rounds", "[cost_tracker][fallback]") {
    // A model that reported nothing beside one that did is left out, and
    // partial is the turn's -- InFlightUsage::Records' rule.
    Harness harness;
    agent::SessionInfo info;
    info.session_id = "s1";

    // The live view of the same turn, from its rounds.
    InFlightUsage live;
    agent::RoundUsage first;
    first.turn = 1;
    first.model = "m1";
    first.usage = llm::Usage{500, 5, 0, 0};
    agent::RoundUsage second;
    second.turn = 1;
    second.model = "m2";
    second.usage_estimated = true;
    live.RecordRound("s1", first);
    live.RecordRound("s1", second);
    const auto live_records = live.Records("s1");
    REQUIRE(live_records.size() == 1);

    CostSessionObserver observer(harness.store, harness.in_flight);

    agent::TurnSummary turn;
    turn.model = "m2";
    turn.turn_usage = llm::Usage{500, 5, 0, 0};
    turn.turn_usage_fully_reported = false;
    agent::ModelUsage reported;
    reported.model = "m1";
    reported.usage = llm::Usage{500, 5, 0, 0};
    agent::ModelUsage silent;
    silent.model = "m2";
    silent.fully_reported = false;
    turn.usage_by_model = {reported, silent};
    observer.OnTurnCompleted(info, turn);

    const auto history = harness.store.Load("s1");
    REQUIRE(history.turns.size() == 1);
    CHECK(history.turns[0].model == "m1");
    CHECK(history.turns[0].usage.usage_reported);
    CHECK(history.turns[0].usage.usage_partial);
    CHECK(history.turns[0].model == live_records[0].model);
    CHECK(history.turns[0].usage.input_tokens == live_records[0].usage.input_tokens);
    CHECK(history.turns[0].usage.usage_reported == live_records[0].usage.usage_reported);
    CHECK(history.turns[0].usage.usage_partial == live_records[0].usage.usage_partial);
}
