// The config-check probes (minimal/plugins/config_check.hpp): each answers
// "fine" or a sentence a user can act on.
#include <catch2/catch_test_macros.hpp>
#include <catch2/matchers/catch_matchers_string.hpp>

#include <chrono>
#include <fstream>
#include <memory>
#include <optional>
#include <string>
#include <vector>

#include "fakes.hpp"
#include "loopback_http_server.hpp"
#include "minimal/agent/provider_resolver.hpp"
#include "minimal/common/logger.hpp"
#include "minimal/config/provider_config_extensions.hpp"
#include "minimal/config/providers_config.hpp"
#include "minimal/ext/tools-web/search_backend.hpp"
#include "minimal/llm/provider_factory_registry.hpp"
#include "minimal/plugins/config_check.hpp"
#include "minimal/plugins/service_registry.hpp"
#include "minimal/testing/env_guard.hpp"
#include "minimal/testing/temp_dir.hpp"

using namespace minimal;
using Catch::Matchers::ContainsSubstring;
using namespace std::chrono_literals;

namespace {

std::string Response(int status, const std::string& body, const std::string& type = "application/json") {
    return "HTTP/1.1 " + std::to_string(status) + " X\r\nContent-Type: " + type +
           "\r\nContent-Length: " + std::to_string(body.size()) + "\r\nConnection: close\r\n\r\n" + body;
}

const auto kNever = [] { return false; };

}  // namespace

TEST_CASE("an HTTP probe says what went wrong in words", "[config_check]") {
    {
        test::LoopbackHttpServer server({Response(200, R"({"data": []})")});
        const auto probe = plugins::ProbeHttp(server.url("/v1/x"), "Bearer k", 2s, kNever);
        CHECK(probe.ok);
        CHECK(probe.body.contains("data"));
        CHECK_THAT(server.requests().at(0), ContainsSubstring("Authorization: Bearer k"));
    }
    {
        test::LoopbackHttpServer server({Response(401, R"({"error": {"message": "bad key"}})")});
        const auto probe = plugins::ProbeHttp(server.url("/"), "", 2s, kNever);
        CHECK_FALSE(probe.ok);
        CHECK_THAT(probe.problem, ContainsSubstring("the key was refused"));
        CHECK_THAT(probe.problem, ContainsSubstring("bad key"));
    }
    {
        // The peer's words are quoted, not its whole page.
        const std::string page(64 * 1024, 'x');
        test::LoopbackHttpServer server({Response(500, nlohmann::json{{"error", page}}.dump())});
        const auto problem = plugins::ProbeHttp(server.url("/"), "", 2s, kNever).problem;
        CHECK_THAT(problem, ContainsSubstring("xxx..."));
        CHECK(problem.size() < 1024);
    }
    {
        test::LoopbackHttpServer server({Response(404, "no")});
        CHECK_THAT(plugins::ProbeHttp(server.url("/typo"), "", 2s, kNever).problem,
                   ContainsSubstring("a typo in the path"));
    }
    {
        test::LoopbackHttpServer server({Response(200, "<html>", "text/html")});
        CHECK_THAT(plugins::ProbeHttp(server.url("/"), "", 2s, kNever).problem,
                   ContainsSubstring("not as an API"));
    }
    {
        // A JSON `null` is JSON: it read as "not JSON" once parsed to null.
        test::LoopbackHttpServer server({Response(200, "null")});
        CHECK(plugins::ProbeHttp(server.url("/"), "", 2s, kNever).ok);
    }
    CHECK_THAT(plugins::ProbeHttp("http://127.0.0.1:1/", "", 2s, kNever).problem,
               ContainsSubstring("cannot connect to 127.0.0.1:1"));
    // A URL's userinfo is a credential: the problem names the host alone.
    {
        const auto problem =
            plugins::ProbeHttp("http://user:s3cret@127.0.0.1:1/v1", "", 2s, kNever).problem;
        CHECK_THAT(problem, ContainsSubstring("cannot connect to 127.0.0.1:1"));
        CHECK(problem.find("s3cret") == std::string::npos);
    }
    CHECK_THAT(plugins::ProbeHttp("ftp://x", "", 2s, kNever).problem,
               ContainsSubstring("not an http(s) URL"));
    // A spent budget's 0 ms share: HttpClient reads 0 as uncapped, so the
    // probe must not run at all.
    {
        test::LoopbackHttpServer server({Response(200, R"({"data": []})")});
        const auto probe = plugins::ProbeHttp(server.url("/"), "", 0ms, kNever);
        CHECK_FALSE(probe.ok);
        CHECK_THAT(probe.problem, ContainsSubstring("no time left"));
        // "Or less": a negative share is no time either.
        CHECK_THAT(plugins::ProbeHttp(server.url("/"), "", -5ms, kNever).problem,
                   ContainsSubstring("no time left"));
        CHECK(server.requests().empty());   // nothing was sent
    }
}

TEST_CASE("a discover entry's unlisted model is not checked, a static miss is unset",
          "[config_check][discover]") {
    // A plugin's model setting (subagents' default_model, auto-naming's model)
    // under a discover entry: no listing yet (none at startup), so only the
    // first use can tell. Saying it resolves to nothing would read as unset.
    const testing::TempDir dir;
    std::ofstream(dir.path() / "providers.json") << R"({"providers": {
        "disc": {"backend": "openai", "url": "http://localhost:1/v1", "discover": true},
        "main": {"backend": "openai", "url": "http://localhost:2/v1", "models": {"a": {}}}}})";
    const auto catalog = config::LoadProvidersConfig(dir.path() / "providers.json");
    llm::ProviderFactoryRegistry factories;
    REQUIRE(factories.Register("openai", [](const llm::ProviderConfig&) {
        return std::make_unique<testing::FakeLlmProvider>();
    }));
    const agent::ProviderResolver resolver(catalog, factories, common::DefaultLogger());

    const std::string unlisted = resolver.ModelRefProblem("disc/served");
    CHECK(unlisted.rfind("not checked", 0) == 0);
    CHECK_THAT(unlisted, ContainsSubstring("disc/served"));
    CHECK_THAT(resolver.ModelRefProblem("main/absent"),
               ContainsSubstring("resolves to nothing in providers.json"));
}

TEST_CASE("a discover entry whose backend no plugin registers is a problem, not unchecked",
          "[config_check][discover][regression]") {
    // No listing could make its model run: the missing backend is certain,
    // and "not checked" would hide it.
    const testing::TempDir dir;
    std::ofstream(dir.path() / "providers.json") << R"({"providers": {
        "disc": {"backend": "openai", "url": "http://localhost:1/v1", "discover": true}}})";
    const auto catalog = config::LoadProvidersConfig(dir.path() / "providers.json");
    llm::ProviderFactoryRegistry factories;
    const agent::ProviderResolver resolver(catalog, factories, common::DefaultLogger());

    const std::string problem = resolver.ModelRefProblem("disc/served");
    CHECK(problem.rfind("not checked", 0) != 0);
    CHECK_THAT(problem, ContainsSubstring("openai"));
}

TEST_CASE("a model under an entry skipped for its backend names the backend",
          "[config_check][regression]") {
    // The parse leaves an entry whose backend no loaded plugin registers out
    // of provider_entries (unavailable_entries): "resolves to nothing" would
    // send the operator looking for a typo instead of the missing plugin.
    const testing::TempDir dir;
    std::ofstream(dir.path() / "providers.json") << R"({"providers": {
        "gone": {"backend": "unloaded", "url": "http://localhost:1/v1", "models": {"m": {}}}}})";
    config::ProviderConfigExtensions extensions;
    extensions.SetLoadedBackends({"openai"});
    const auto catalog = config::LoadProvidersConfig(dir.path() / "providers.json", {}, &extensions);
    REQUIRE(catalog.unavailable_entries().count("gone") == 1);
    llm::ProviderFactoryRegistry factories;
    const agent::ProviderResolver resolver(catalog, factories, common::DefaultLogger());

    const std::string problem = resolver.ModelRefProblem("gone/m");
    CHECK_THAT(problem, ContainsSubstring("needs backend 'unloaded'"));
    agent::ProviderResolver building(catalog, factories, common::DefaultLogger());
    std::string error;
    CHECK_FALSE(building.ResolveLlm("gone/m", error).has_value());
    CHECK_THAT(error, ContainsSubstring("needs backend 'unloaded'"));
}

TEST_CASE("a provider factory's non-standard throw is ResolveLlm's error, not an exception",
          "[config_check][provider][regression]") {
    const testing::TempDir dir;
    std::ofstream(dir.path() / "providers.json") << R"({"providers": {
        "main": {"backend": "odd", "url": "http://localhost:2/v1", "models": {"a": {}}}}})";
    const auto catalog = config::LoadProvidersConfig(dir.path() / "providers.json");
    llm::ProviderFactoryRegistry factories;
    REQUIRE(factories.Register("odd", [](const llm::ProviderConfig&)
                                          -> std::unique_ptr<llm::LlmProvider> { throw 7; }));
    agent::ProviderResolver resolver(catalog, factories, common::DefaultLogger());

    std::string error;
    std::optional<agent::ResolvedLlm> resolved;
    REQUIRE_NOTHROW(resolved = resolver.ResolveLlm("main/a", error));
    CHECK_FALSE(resolved.has_value());
    CHECK_THAT(error, ContainsSubstring("failed to construct"));
}

TEST_CASE("ResolveLlm names a backend no plugin registers, not a failed construction",
          "[config_check][provider]") {
    const testing::TempDir dir;
    std::ofstream(dir.path() / "providers.json") << R"({"providers": {
        "main": {"backend": "absent", "url": "http://localhost:2/v1", "models": {"a": {}}}}})";
    const auto catalog = config::LoadProvidersConfig(dir.path() / "providers.json");
    llm::ProviderFactoryRegistry factories;
    agent::ProviderResolver resolver(catalog, factories, common::DefaultLogger());

    std::string error;
    CHECK_FALSE(resolver.ResolveLlm("main/a", error).has_value());
    CHECK_THAT(error, ContainsSubstring("needs backend 'absent'"));
    CHECK_THAT(error, !ContainsSubstring("failed to construct"));
}

TEST_CASE("model refs need the running host; programs are found or not", "[config_check]") {
    CHECK(plugins::ModelRefProblem(nullptr, "local/x") == "not checked: the plugin is not running");
    CHECK_FALSE(plugins::ExecutableProblem("sh").has_value());
    CHECK_FALSE(plugins::ExecutableProblem("/bin/sh").has_value());
    CHECK(plugins::ExecutableProblem("no-such-program-xyz") == "no-such-program-xyz is not on PATH");
    CHECK(plugins::ExecutableProblem("/no/such/python") == "no such file: /no/such/python");
    std::string key;
    CHECK_FALSE(plugins::ResolveKey(nullptr, "", "https://x", key).has_value());
    CHECK(key.empty());
    CHECK(plugins::ResolveKey(nullptr, "env:MINIMAL_SURELY_UNSET_VAR_42", "https://x", key)
              .has_value());
}

// --- the bundled plugins' checks, as the endpoint calls them ---------------------

#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <memory>
#include <optional>

#include "minimal/plugins/plugin_loader.hpp"
#include "minimal/testing/temp_dir.hpp"

#ifndef MINIMAL_BUNDLED_SERVER_PLUGIN_DIR
#error "MINIMAL_BUNDLED_SERVER_PLUGIN_DIR must name the built server plugins"
#endif

namespace {

// The built bundled plugin's check symbol.
decltype(plugins::PluginConfigSymbols::check) CheckOf(const std::string& stem) {
    for (const auto& file :
         std::filesystem::recursive_directory_iterator(MINIMAL_BUNDLED_SERVER_PLUGIN_DIR)) {
        if (file.path().filename() != stem + ".so") continue;
        const auto inspected = plugins::InspectPluginConfig(file.path());
        REQUIRE(inspected.error.empty());
        return inspected.config.check;
    }
    FAIL("no built plugin " + stem);
    return nullptr;
}

nlohmann::json Run(const std::string& stem, const nlohmann::json& config,
                   std::chrono::milliseconds budget = 5s, bool on_demand = false) {
    const auto check = CheckOf(stem);
    REQUIRE(check != nullptr);
    plugins::ConfigCheckContext context;
    context.budget = budget;
    context.on_demand = on_demand;
    nlohmann::json out;
    check(config, context, out);
    return out;
}

// The finding for `path`, or null.
nlohmann::json At(const nlohmann::json& results, const std::string& path) {
    for (const auto& row : results) {
        if (row.value("path", "") == path) return row;
    }
    return nullptr;
}

}  // namespace

TEST_CASE("bundled checks: the shell and the interpreter run, or say why not", "[config_check]") {
    CHECK(At(Run("tools-bash", nlohmann::json::object()), "shell").at("level") == "ok");
    const auto bad = At(Run("tools-bash", {{"shell", "/no/such/sh"}}), "shell");
    CHECK(bad.at("level") == "error");
    CHECK(bad.at("message") == "no such file: /no/such/sh");
    CHECK(At(Run("tools-python", {{"python", "no-such-python-xyz"}}), "python").at("message") ==
          "no-such-python-xyz is not on PATH");
}

TEST_CASE("bundled checks: each rate source fetched, its finding on its own entry",
          "[config_check]") {
    const std::string litellm =
        R"({"m": {"input_cost_per_token": 0.000001, "output_cost_per_token": 0.000002}})";
    test::LoopbackHttpServer server(
        {Response(200, litellm), Response(404, "no"), Response(200, R"({"data": []})")});
    const auto results = Run("cost-tracker",
                             {{"rate_sources",
                               {{{"format", "litellm"}, {"url", server.url("/prices")}},
                                {{"format", "litellm"}, {"name", "b"}, {"url", server.url("/typo")}},
                                {{"format", "litellm"}, {"name", "c"}, {"url", server.url("/other")}}}}});
    CHECK(At(results, "rate_sources[0].url").at("message") == "1 models priced");
    CHECK_THAT(At(results, "rate_sources[1].url").at("message").get<std::string>(),
               ContainsSubstring("a typo in the path"));
    CHECK_THAT(At(results, "rate_sources[2].url").at("message").get<std::string>(),
               ContainsSubstring("holds no prices in the litellm shape"));
}

TEST_CASE("bundled checks: a model ref is not checked without the running host",
          "[config_check]") {
    const auto row = At(Run("auto-naming", {{"model", "local/x"}}), "model");
    CHECK(row.at("level") == "warning");
    CHECK(row.at("message") == "not checked: the plugin is not running");
    CHECK(At(Run("auto-naming", nlohmann::json::object()), "model").at("level") == "ok");
}

TEST_CASE("bundled checks: the advisor puts a refused key on api_key", "[config_check]") {
    minimal::testing::TempDir config_dir;
    std::filesystem::copy_file(std::filesystem::path(MINIMAL_BUNDLED_DIR) /
                                   "decision-advisor.json",
                               config_dir.path() / "decision-advisor.json");
    const testing::ScopedEnv config_env("MINIMAL_CONFIG_DIR", config_dir.path().c_str());
    test::LoopbackHttpServer server({Response(401, R"({"error": "invalid key"})")});
    const auto results = Run("decision-advisor",
                             {{"backend", "llama"}, {"endpoint", server.url("/v1/systemone")}}, 5s,
                             /*on_demand=*/true);
    // On a save (not asked for), the paid call is not made at all.
    const auto on_save = Run("decision-advisor", {{"backend", "llama"},
                                                  {"endpoint", "http://127.0.0.1:1/v1/systemone"}});
    INFO(results.dump());
    REQUIRE(At(results, "api_key").is_object());
    CHECK(At(results, "api_key").at("message") == "the backend refused the key (HTTP 401 (invalid key))");
    INFO(on_save.dump());
    REQUIRE(At(on_save, "endpoint").is_object());
    CHECK(At(on_save, "endpoint").at("level") == "ok");
    CHECK(At(on_save, "endpoint").at("message").get<std::string>().find("press c") !=
          std::string::npos);
}

namespace {

// A search backend as a search-<name> plugin would Provide it: GET <url>?q=,
// {"results": [...]} or the status as an error.
class StubSearchBackend final : public tools_web::SearchBackend {
public:
    void ValidateOptions(config::Reader& options) const override { options.Finish(); }
    tools_web::SearchRequest BuildRequest(const tools_web::SearchQuery& query,
                                          const tools_web::SearchEndpoint& endpoint) const override {
        return {tools_web::SearchMethod::kGet, endpoint.url + "?q=" + query.query, {}, {}};
    }
    tools_web::SearchOutcome ParseResponse(int status, const std::vector<net::HttpHeader>&,
                                           std::string_view) const override {
        if (status == 401) return tools_web::SearchError{tools_web::SearchErrorKind::kAuth, "HTTP 401"};
        return tools_web::SearchResults{};
    }
};

nlohmann::json RunWeb(const nlohmann::json& config, bool on_demand,
                      const plugins::ServiceRegistry* services, bool cancelled = false) {
    const auto check = CheckOf("tools-web");
    REQUIRE(check != nullptr);
    plugins::ConfigCheckContext context;
    context.services = services;
    context.budget = 5s;
    context.on_demand = on_demand;
    if (cancelled) context.cancelled = [] { return true; };
    nlohmann::json out;
    check(config, context, out);
    return out;
}

}  // namespace

TEST_CASE("bundled checks: tools-web names a missing backend, a bad option, a refused key",
          "[config_check][tools_web]") {
    StubSearchBackend stub;
    plugins::ServiceRegistry services;
    services.Provide("tools-web.search.stub", &stub);
    services.Seal();
    test::LoopbackHttpServer server({Response(200, R"({"results": []})"),
                                     Response(401, R"({"error": "no"})")});
    const auto config = [&](const char* backend, nlohmann::json options = nlohmann::json::object()) {
        return nlohmann::json{{"search", {{"api_url", server.url("/search")},
                                          {"backend", backend}, {"options", options}}}};
    };

    CHECK(At(RunWeb(nlohmann::json::object(), false, &services), "search.api_url").at("level") ==
          "ok");
    const auto missing = At(RunWeb(config("brave"), false, &services), "search.backend");
    CHECK(missing.at("level") == "error");
    CHECK(missing.at("message") == "search backend 'brave' is not provided by any loaded plugin "
                                   "(available: stub; a backend is the search-<name> plugin)");
    // Not running: which backends loaded is not known.
    CHECK(At(RunWeb(config("brave"), false, nullptr), "search.backend").at("level") == "warning");
    const auto option = At(RunWeb(config("stub", {{"x", 1}}), false, &services), "search.options");
    CHECK(option.at("level") == "error");
    CHECK_THAT(option.at("message").get<std::string>(),
               ContainsSubstring("search.options.x: unknown field"));

    // On a save nothing is sent; on `c` the query goes through the backend.
    const auto on_save = At(RunWeb(config("stub"), false, &services), "search.api_url");
    CHECK_THAT(on_save.at("message").get<std::string>(), ContainsSubstring("press c"));
    CHECK(server.requests().empty());
    CHECK(At(RunWeb(config("stub"), true, &services), "search.api_url").at("message") ==
          "answers a query");
    const auto refused = At(RunWeb(config("stub"), true, &services), "search.api_key");
    CHECK(refused.at("level") == "error");
    CHECK(refused.at("message") == "the search API refused the key -- tell the user (stub: HTTP 401)");
    CHECK(server.requests().size() == 2);
}

TEST_CASE("bundled checks: a tools-web probe the check cut short is not an api_url error",
          "[config_check][tools_web]") {
    // Regression: the cancelled probe's failure (no field) was reported as
    // an error of search.api_url's.
    StubSearchBackend stub;
    plugins::ServiceRegistry services;
    services.Provide("tools-web.search.stub", &stub);
    services.Seal();
    // Slow enough that the transfer is still waiting when it polls the abort.
    test::LoopbackHttpServer server({Response(200, R"({"results": []})")}, 500ms);
    const nlohmann::json config{
        {"search", {{"api_url", server.url("/search")}, {"backend", "stub"}}}};
    const auto row = At(RunWeb(config, true, &services, /*cancelled=*/true), "search.api_url");
    CHECK(row.at("level") == "warning");
    CHECK_THAT(row.at("message").get<std::string>(), ContainsSubstring("not queried"));
}

// --- the startup report: every loaded plugin's check, no probes ------------------

#include "minimal/agent/session_support_service.hpp"

namespace {

// Model resolution as the host answers it: only `known/m` resolves.
class FakeModelResolution final : public agent::SessionSupportService {
public:
    std::optional<agent::SessionLlm> LlmForSession(const std::string&) override {
        return std::nullopt;
    }
    std::optional<agent::SessionLlm> ResolveModelRef(const std::string&) override {
        return std::nullopt;
    }
    std::string ModelRefProblem(const std::string& ref) override {
        return ref == "known/m" ? "" : "'" + ref + "' resolves to nothing in providers.json";
    }
    std::shared_ptr<const session::SessionReader> HistoryFor(const std::string&) override {
        return nullptr;
    }
    bool RenameSession(const std::string&, const std::string&) override { return false; }
};

}  // namespace

TEST_CASE("startup: a loaded plugin's config findings reach the report, without probes",
          "[config_check][startup]") {
    // The subagents plugin's limit and default_model were core's own startup
    // checks; the plugin owns that config now, and its check says the same.
    const auto candidate = [](const std::string& stem, nlohmann::json config) {
        common::PluginFileCandidate out;
        out.file = std::filesystem::path(MINIMAL_BUNDLED_SERVER_PLUGIN_DIR) / stem / (stem + ".so");
        out.provenance = common::PluginProvenance::Bundled;
        out.enabled = true;
        out.config = std::move(config);
        return out;
    };
    const std::vector<common::PluginFileCandidate> candidates = {
        candidate("subagents", {{"max_concurrent", 9},
                                {"default_model", "nope/x"},
                                {"permissions", {{"default", "ask"}}}}),
    };
    plugins::PluginLoader loader{plugins::HostRegistries{}};
    const auto records = loader.LoadAll(candidates);
    for (const auto& record : records) REQUIRE(record.ok());

    plugins::ServiceRegistry services;
    FakeModelResolution models;
    services.Provide(std::string(agent::kSessionSupportServiceName), &models);
    const auto findings = plugins::StartupConfigChecks(records, candidates, &services);
    std::vector<std::string> messages;
    for (const auto& finding : findings) {
        CHECK(finding.severity == config::CheckSeverity::Warning);
        CHECK(finding.check_name == "plugin_config");
        messages.push_back(finding.message);
    }
    REQUIRE(messages.size() == 2);
    CHECK_THAT(messages[0], ContainsSubstring("subagents.json default_model: 'nope/x' resolves to "
                                              "nothing"));
    CHECK_THAT(messages[1], ContainsSubstring("subagents.json max_concurrent: 9 children at once"));

    // A resolvable model and a limit in range: nothing to say.
    const std::vector<common::PluginFileCandidate> fine = {
        candidate("subagents", {{"default_model", "known/m"}})};
    plugins::PluginLoader quiet_loader{plugins::HostRegistries{}};
    const auto fine_records = quiet_loader.LoadAll(fine);
    CHECK(plugins::StartupConfigChecks(fine_records, fine, &services).empty());
}

TEST_CASE("startup: a check probes nothing over the network", "[config_check][startup]") {
    // A rate source the loopback server would answer: at startup it is not
    // asked, and the skipped probe is no finding.
    test::LoopbackHttpServer server({Response(404, "no")});
    const auto check = CheckOf("cost-tracker");
    REQUIRE(check != nullptr);
    plugins::ConfigCheckContext context;
    context.budget = 5s;
    context.startup = true;
    nlohmann::json out;
    check({{"rate_sources", {{{"format", "litellm"}, {"url", server.url("/typo")}}}}}, context, out);
    CHECK(At(out, "rate_sources[0].url").is_null());
}
