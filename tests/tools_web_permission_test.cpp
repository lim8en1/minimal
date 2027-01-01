// tools-web's per-host permission model, through the real executor and the
// real web_fetch/web_search tools (nothing here touches the network: only
// the gate runs).

#include <catch2/catch_test_macros.hpp>
#include <catch2/matchers/catch_matchers_string.hpp>

#include <memory>
#include <optional>
#include <string>

#include "fakes.hpp"
#include "fetch_tool.hpp"
#include "host_permission_model.hpp"
#include "tools-web/permission.hpp"
#include "minimal/tools/permission_model.hpp"
#include "minimal/tools/tool_executor.hpp"
#include "minimal/tools/tool_registry.hpp"
#include "permissions_brief.hpp"
#include "search_tool.hpp"
#include "url_policy.hpp"

using namespace minimal;
using minimal::tools::PermissionMode;
using minimal::tools::PermissionRunMode;

namespace {

struct Web {
    tools::ToolRegistry registry;
    tools::PermissionModelRegistry models;
    testing::UnreachablePermissionChecker checker;

    explicit Web(tools_web::WebSettings settings = {}) {
        registry.SetAttribution("tools-web");
        registry.Register(tools_web::MakeWebFetchTool(settings, net::HttpClient{}));
        registry.Register(tools_web::MakeWebSearchTool(settings, net::HttpClient{}));
        registry.ClearAttribution();
        models.SetAttribution("tools-web");
        models.Register(tools_web::MakeHostPermissionModel(settings));
        models.ClearAttribution();
    }

    tools::ToolExecutor::Verdict Explain(const nlohmann::json& global,
                                         const nlohmann::json& preset, const std::string& tool,
                                         const nlohmann::json& input, bool trusted = true) {
        // No spec rules at all: the host model owns the whole verdict for
        // its tools, so core's policy has nothing to say about them.
        tools::ToolExecutor executor(
            registry, checker, tools::PermissionPolicy{},
            models.Bind({{"tools-web", global}}, {{"tools-web", preset}}, trusted),
            PermissionRunMode::Normal);
        tools::ToolContext ctx{common::DefaultLogger()};
        return executor.Explain(*registry.Find(tool), input, ctx);
    }
};

nlohmann::json Url(const std::string& url) { return {{"url", url}}; }

}  // namespace

TEST_CASE("HostOf: the host, lowercased, userinfo and brackets stripped", "[tools_web][hosts]") {
    CHECK(tools_web::HostOf("https://Docs.Example.COM/x?y") == "docs.example.com");
    CHECK(tools_web::HostOf("http://user:pw@example.com:8080/") == "example.com");
    CHECK(tools_web::HostOf("http://[::1]:80/") == "::1");
    CHECK_FALSE(tools_web::HostOf("not a url").has_value());
}

TEST_CASE("host model: no slice falls back to the plugin's default host mode",
          "[tools_web][hosts]") {
    Web web;
    const auto verdict = web.Explain(nullptr, nullptr, "web_fetch", Url("https://a.example/"));
    CHECK(tools_web::kDefaultHostMode == PermissionMode::Ask);
    CHECK(verdict.mode == tools_web::kDefaultHostMode);
    CHECK(verdict.reason == "tools-web default=ask");
    // The model is told the host and the rule, not the config key.
    CHECK(verdict.model_reason == "a rule asks the user about host `a.example`");
}

TEST_CASE("host model: the most specific host glob wins", "[tools_web][hosts]") {
    Web web;
    const nlohmann::json global = {
        {"hosts", {{"*.example.com", "ask"}, {"api.example.com", "allow"}, {"*.internal", "deny"}}}};

    const auto api = web.Explain(global, nullptr, "web_fetch", Url("https://API.example.com/v1"));
    CHECK(api.mode == PermissionMode::AlwaysAllow);  // carved out of the broad ask
    CHECK(web.Explain(global, nullptr, "web_fetch", Url("https://www.example.com/")).mode ==
          PermissionMode::Ask);
    const auto internal = web.Explain(global, nullptr, "web_fetch", Url("http://db.internal/"));
    CHECK(internal.mode == PermissionMode::AlwaysDeny);
    CHECK(internal.reason == "host db.internal matches `*.internal`=deny");
    CHECK(internal.model_reason == "a rule denies host `db.internal`");
    // The brief's line: host globs, the config's `default` said as `*`.
    const auto model = tools_web::MakeHostPermissionModel(tools_web::WebSettings{});
    const auto line = [&](const nlohmann::json& op, const nlohmann::json& pr, bool trusted) {
        return permissions_brief::RenderModelRules(
            model->DescribeForModel(model->BuildLayer(op, pr, trusted).get()));
    };
    CHECK(line(global, nullptr, true) ==
          "web_fetch and web_search, by host: `*`=ask, `*.example.com`=ask, "
          "`*.internal`=deny, `api.example.com`=allow");
    // An untrusted preset only narrows, in the brief as at the gate.
    const nlohmann::json op = {{"default", "deny"}, {"hosts", {{"x.org", "deny"}}}};
    const nlohmann::json widening = {{"default", "allow"}, {"hosts", {{"x.org", "ask"}}}};
    CHECK(line(op, widening, false) ==
          "web_fetch and web_search, by host: `*`=deny, `x.org`=deny");
    CHECK(line(op, widening, true) ==
          "web_fetch and web_search, by host: `*`=allow, `x.org`=ask");
    // Unmatched: the slice's default, else the plugin's.
    CHECK(web.Explain({{"default", "deny"}}, nullptr, "web_fetch", Url("https://x.org/")).mode ==
          PermissionMode::AlwaysDeny);
}

TEST_CASE("host model: a preset's rule replaces the operator's for the same glob",
          "[tools_web][hosts]") {
    Web web;
    const nlohmann::json global = {{"hosts", {{"docs.example.com", "ask"}}}};
    const nlohmann::json preset = {{"hosts", {{"docs.example.com", "allow"}}}};
    CHECK(web.Explain(global, preset, "web_fetch", Url("https://docs.example.com/")).mode ==
          PermissionMode::AlwaysAllow);
}

TEST_CASE("host model: an untrusted preset only narrows", "[tools_web][hosts]") {
    Web web;
    const nlohmann::json preset = {{"hosts", {{"*", "allow"}}}};
    CHECK(web.Explain(nullptr, preset, "web_fetch", Url("https://x.org/"), /*trusted=*/false)
              .mode == PermissionMode::Ask);
    const nlohmann::json narrowing = {{"hosts", {{"x.org", "deny"}}}};
    CHECK(web.Explain({{"default", "allow"}}, narrowing, "web_fetch", Url("https://x.org/"),
                      /*trusted=*/false)
              .mode == PermissionMode::AlwaysDeny);
}

TEST_CASE("host model: a preset's default replaces the operator's, its host rules stand",
          "[tools_web][hosts]") {
    // Key replacement, the same as a standard slice: a preset that sets
    // `default` replaces the operator's default for unmatched hosts, but
    // does not erase host rules it did not restate -- a preset that wants a
    // host denied names it.
    Web web;
    const nlohmann::json global = {{"default", "allow"},
                                   {"hosts", {{"docs.example.com", "allow"}}}};
    const nlohmann::json preset = {{"default", "deny"}};
    const auto unmatched = web.Explain(global, preset, "web_fetch", Url("https://x.org/"));
    CHECK(unmatched.mode == PermissionMode::AlwaysDeny);
    CHECK(unmatched.reason == "preset: tools-web default=deny");
    CHECK(web.Explain(global, preset, "web_fetch", Url("https://docs.example.com/")).mode ==
          PermissionMode::AlwaysAllow);

    const nlohmann::json denying = {{"default", "deny"}, {"hosts", {{"docs.example.com", "deny"}}}};
    const auto named = web.Explain(global, denying, "web_fetch", Url("https://docs.example.com/"));
    CHECK(named.mode == PermissionMode::AlwaysDeny);
    CHECK(named.reason == "preset: host docs.example.com matches `docs.example.com`=deny");
}

TEST_CASE("host model: web_search is judged by its backend's host", "[tools_web][hosts]") {
    tools_web::WebSettings settings;
    settings.search_api_url = "https://search.local.example/api";
    Web web(settings);
    const nlohmann::json global = {{"hosts", {{"search.local.example", "allow"}}}};
    CHECK(web.Explain(global, nullptr, "web_search", {{"query", "anything"}}).mode ==
          PermissionMode::AlwaysAllow);
}

TEST_CASE("host model: claims only its own tools; a bad slice names itself",
          "[tools_web][hosts]") {
    Web web;
    CHECK(web.models.ValidateClaims(web.registry).empty());
    try {
        web.models.Bind({{"tools-web", {{"hosts", {{"x", "maybe"}}}}}}, nullptr, true);
        FAIL("expected a throw");
    } catch (const std::exception& e) {
        CHECK(std::string(e.what()) ==
              "permissions for 'tools-web': plugins.d/tools-web.json: "
              "permissions.hosts[\"x\"] must be \"allow\", \"ask\" or \"deny\"");
    }
    CHECK_THROWS(web.models.Bind({{"tools-web", {{"hostz", {}}}}}, nullptr, true));
}

TEST_CASE("host model: the brief folds an untrusted preset glob against the operator's best match",
          "[tools_web][hosts]") {
    // Regression: the fold looked up only the operator's SAME glob, so a
    // preset `api.example.com`=allow under an operator `*.example.com`=deny
    // was described as allowed while Resolve denies it.
    Web web;
    const nlohmann::json op = {{"default", "allow"}, {"hosts", {{"*.example.com", "deny"}}}};
    const nlohmann::json preset = {{"hosts", {{"api.example.com", "allow"}}}};
    CHECK(web.Explain(op, preset, "web_fetch", Url("https://api.example.com/"), /*trusted=*/false)
              .mode == PermissionMode::AlwaysDeny);
    const auto model = tools_web::MakeHostPermissionModel(tools_web::WebSettings{});
    CHECK(permissions_brief::RenderModelRules(
              model->DescribeForModel(model->BuildLayer(op, preset, false).get())) ==
          "web_fetch and web_search, by host: `*`=allow, `*.example.com`=deny, "
          "`api.example.com`=deny");
}

TEST_CASE("host model: `//` keys are comments; other unknown keys are refused",
          "[tools_web][hosts]") {
    Web web;
    const nlohmann::json commented = {{"// why", "docs only"},
                                      {"default", "deny"},
                                      {"hosts", {{"// note", "x"}, {"x.org", "allow"}}}};
    CHECK(web.Explain(commented, nullptr, "web_fetch", Url("https://x.org/")).mode ==
          PermissionMode::AlwaysAllow);
    CHECK(web.Explain(commented, nullptr, "web_fetch", Url("https://y.org/")).mode ==
          PermissionMode::AlwaysDeny);
    // `_`/`$` keys used to be skipped silently: a typo'd rule read as absent.
    CHECK_THROWS(web.models.Bind({{"tools-web", {{"_default", "deny"}}}}, nullptr, true));
    CHECK_THROWS(web.models.Bind({{"tools-web", {{"$hosts", {}}}}}, nullptr, true));
}

TEST_CASE("host model: a rule for a non-ASCII host must use its xn-- form",
          "[tools_web][hosts]") {
    // Fetches of a Unicode host are refused in favour of its `xn--` form, so
    // a rule spelled in Unicode could never match anything that runs.
    Web web;
    CHECK_THROWS_WITH(
        web.models.Bind({{"tools-web", {{"hosts", {{"b\xc3\xbc" "cher.de", "allow"}}}}}}, nullptr,
                        true),
        Catch::Matchers::ContainsSubstring("xn--"));
    CHECK_NOTHROW(
        web.models.Bind({{"tools-web", {{"hosts", {{"xn--bcher-kva.de", "allow"}}}}}}, nullptr, true));
}

TEST_CASE("host model: a rule names the host alone, never a port or IPv6 brackets",
          "[tools_web][hosts]") {
    // Regression: `example.com:8080` and `[::1]` loaded but never matched,
    // since a rule is matched against the URL's host only.
    Web web;
    for (const char* glob : {"example.com:8080", "[::1]", "*:443"}) {
        CAPTURE(glob);
        CHECK_THROWS_WITH(web.models.Bind({{"tools-web", {{"hosts", {{glob, "allow"}}}}}}, nullptr,
                                          true),
                          Catch::Matchers::ContainsSubstring("name the host alone"));
    }
    CHECK_NOTHROW(web.models.Bind({{"tools-web", {{"hosts", {{"::1", "allow"}}}}}}, nullptr, true));
}

TEST_CASE("host model: a rule ending in the FQDN dot is refused", "[tools_web][hosts]") {
    // Regression: `example.com.` loaded but never matched, since a URL's
    // host is judged with its trailing dot dropped.
    Web web;
    for (const char* glob : {"example.com.", "*.internal."}) {
        CAPTURE(glob);
        CHECK_THROWS_WITH(web.models.Bind({{"tools-web", {{"hosts", {{glob, "deny"}}}}}}, nullptr,
                                          true),
                          Catch::Matchers::ContainsSubstring("trailing dot"));
    }
}
