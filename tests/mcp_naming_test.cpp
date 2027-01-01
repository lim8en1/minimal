#include <catch2/catch_test_macros.hpp>

#include <map>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

#include "minimal/mcp/env_interpolation.hpp"
#include "minimal/mcp/naming.hpp"
#include "../plugins/server/mcp/policy.hpp"

using minimal::mcp::InterpolateEnv;
using minimal::mcp::IsValidMcpServerName;
using minimal::mcp::IsProviderSafeServerName;
using minimal::mcp::IsProviderSafeToolName;
using minimal::mcp::IsValidMcpToolName;
using minimal::mcp::kMaxToolNameBytes;
using minimal::mcp::McpGroup;
using minimal::mcp::McpServerNameProblem;
using minimal::mcp::McpToolName;

namespace {

minimal::mcp::EnvLookup MapLookup(const std::map<std::string, std::string>& vars) {
    return [&vars](std::string_view name) -> std::optional<std::string> {
        const auto it = vars.find(std::string(name));
        return it == vars.end() ? std::nullopt : std::optional<std::string>(it->second);
    };
}

}  // namespace

TEST_CASE("McpToolName namespaces server and tool", "[mcp_naming]") {
    CHECK(McpToolName("ida", "list_instances") == "mcp__ida__list_instances");
    CHECK(McpToolName("a-b", "c.d") == "mcp__a-b__c.d");
}

TEST_CASE("IsValidMcpServerName rejects names that would corrupt the namespace", "[mcp_naming]") {
    CHECK(IsValidMcpServerName("ida"));
    CHECK(IsValidMcpServerName("ida-pro"));
    CHECK(IsValidMcpServerName("a_b"));
    CHECK(IsValidMcpServerName("my_server"));
    CHECK_FALSE(IsValidMcpServerName(""));            // empty: mcp____tool
    CHECK_FALSE(IsValidMcpServerName("a__b"));        // separator inside: ambiguous parse
    CHECK_FALSE(IsValidMcpServerName("a_"));          // trailing '_': "a_"+"x" parses as "a"+"_"x
    CHECK_FALSE(IsValidMcpServerName("my server"));   // space
    CHECK_FALSE(IsValidMcpServerName("a\tb"));        // control
    CHECK_FALSE(IsValidMcpServerName("a\nb"));
}

TEST_CASE("IsValidMcpToolName: the server rule less the trailing '_'", "[mcp_naming]") {
    CHECK(IsValidMcpToolName("list_instances"));
    CHECK_FALSE(IsValidMcpToolName("a__b"));
    CHECK_FALSE(IsValidMcpToolName(""));
    CHECK_FALSE(IsValidMcpToolName("a b"));
    // A trailing '_' is only ambiguous before the separator, in a server name.
    CHECK(IsValidMcpToolName("list_"));
}

TEST_CASE("provider-safe names: ASCII letters, digits, '_' and '-', at most 64", "[mcp_naming]") {
    // The tool-name rule Anthropic (1-128) and OpenAI (1-64) share; a name
    // outside it fails the provider request for every tool, not just itself.
    CHECK(IsProviderSafeToolName("mcp__ida-pro__list_instances"));
    CHECK_FALSE(IsProviderSafeToolName("mcp__a__c.d"));
    CHECK_FALSE(IsProviderSafeToolName("mcp__a__get/file"));
    CHECK_FALSE(IsProviderSafeToolName("mcp__a__f(x)"));
    CHECK_FALSE(IsProviderSafeToolName("mcp__a__caf\xc3\xa9"));  // non-ASCII
    CHECK(IsProviderSafeToolName(std::string(kMaxToolNameBytes, 'a')));
    CHECK_FALSE(IsProviderSafeToolName(std::string(kMaxToolNameBytes + 1, 'a')));
    CHECK_FALSE(IsProviderSafeToolName(""));

    CHECK(IsProviderSafeServerName("github"));
    CHECK_FALSE(IsProviderSafeServerName("my.server"));
    CHECK_FALSE(IsProviderSafeServerName(""));
    // mcp__ + server + __ must leave room for a one-character tool.
    const std::size_t longest_server = kMaxToolNameBytes - McpGroup("").size() - 1;
    CHECK(IsProviderSafeServerName(std::string(longest_server, 's')));
    CHECK_FALSE(IsProviderSafeServerName(std::string(longest_server + 1, 's')));
    // naming.hpp states both bounds as numbers: a changed constant must
    // change that text too.
    CHECK(kMaxToolNameBytes == 64);
    CHECK(longest_server == 56);
    // Characters and length only: the structural rule is separate, and a
    // caller checks both (McpServerNameProblem).
    CHECK(IsProviderSafeServerName("a__b"));
    CHECK_FALSE(IsValidMcpServerName("a__b"));
}

TEST_CASE("McpServerNameProblem names the rule a server name breaks", "[mcp_naming]") {
    CHECK(McpServerNameProblem("github").empty());
    CHECK(McpServerNameProblem("a__b").starts_with("cannot be namespaced"));
    CHECK(McpServerNameProblem("a_").starts_with("cannot be namespaced"));
    CHECK(McpServerNameProblem("my.server").starts_with("cannot prefix tool names"));
    CHECK(McpServerNameProblem(std::string(57, 's')).find("at most 56 characters") !=
          std::string::npos);
}

TEST_CASE("InterpolateEnv resolves markers and passes everything else through", "[mcp_naming]") {
    const std::map<std::string, std::string> vars = {{"TOKEN", "s3cret"}, {"EMPTY", ""}};
    const auto lookup = MapLookup(vars);

    CHECK(InterpolateEnv("Bearer ${TOKEN}", lookup) == std::optional<std::string>("Bearer s3cret"));
    CHECK(InterpolateEnv("${TOKEN}:${EMPTY}", lookup) == std::optional<std::string>("s3cret:"));
    // Repeated markers, text before/after, and a marker alone.
    CHECK(InterpolateEnv("${TOKEN}-${TOKEN}", lookup) == std::optional<std::string>("s3cret-s3cret"));
    CHECK(InterpolateEnv("plain", lookup) == std::optional<std::string>("plain"));
    // $ without { is literal.
    CHECK(InterpolateEnv("$HOME", lookup) == std::optional<std::string>("$HOME"));
}

TEST_CASE("InterpolateEnv fails closed on unresolvable markers", "[mcp_naming]") {
    const std::map<std::string, std::string> vars = {{"TOKEN", "s3cret"}};
    const auto lookup = MapLookup(vars);

    // Unset variable, empty name, unterminated marker: each must be an error,
    // never a silent empty string or a raw marker sent to a remote server.
    CHECK(InterpolateEnv("${MISSING}", lookup) == std::nullopt);
    CHECK(InterpolateEnv("Bearer ${MISSING}", lookup) == std::nullopt);
    CHECK(InterpolateEnv("${}", lookup) == std::nullopt);
    CHECK(InterpolateEnv("Bearer ${TOKEN", lookup) == std::nullopt);
}

TEST_CASE("InterpolateEnv's failure names the variable, never config text", "[mcp_naming]") {
    // The failure lands in a connect error, logged and shown. A malformed
    // marker's text is the user's own config -- an inline secret, for
    // `${:-sk-live}` or an unclosed `${sk-live` -- so it is described, never
    // echoed.
    const std::map<std::string, std::string> none;
    const auto lookup = MapLookup(none);
    const auto failure = [&](std::string_view raw) {
        std::string what;
        CHECK(InterpolateEnv(raw, lookup, &what) == std::nullopt);
        return what;
    };
    CHECK(failure("Bearer ${MISSING}") == "references an unset variable 'MISSING'");
    CHECK(failure("Bearer ${sk-live-123") == "has a '${' that never closes");
    CHECK(failure("${:-sk-live-123}") == "has a '${...}' marker with no variable name");
    // A well-formed marker whose "name" is not spelled like a variable is
    // likely the value pasted in: described, not echoed.
    CHECK(failure("Bearer ${sk-live-123}") ==
          "has a '${...}' marker whose name is not an environment variable name");
}

TEST_CASE("InterpolateEnv supports ${NAME:-default}", "[mcp_naming]") {
    const std::map<std::string, std::string> vars = {{"SET", "value"}};
    const auto lookup = MapLookup(vars);

    // Unset -> the fallback text, not a failure naming the whole "NAME:-default"
    // string as a bogus variable.
    CHECK(InterpolateEnv("${MISSING:-fallback}", lookup) == std::optional<std::string>("fallback"));
    // Set -> the real value; the fallback is never consulted.
    CHECK(InterpolateEnv("${SET:-fallback}", lookup) == std::optional<std::string>("value"));
    // An empty default is a valid default, not a typo.
    CHECK(InterpolateEnv("${MISSING:-}", lookup) == std::optional<std::string>(""));
    // A ":-" inside the default itself is not re-split.
    CHECK(InterpolateEnv("${MISSING:-a:-b}", lookup) == std::optional<std::string>("a:-b"));
    // Markers do not nest: cut at the first '}', these left a stray brace or
    // a raw marker in the value.
    CHECK(InterpolateEnv("${SET:-{x}}", lookup) == std::nullopt);
    CHECK(InterpolateEnv("${SET:-${MISSING}}", lookup) == std::nullopt);
    CHECK(InterpolateEnv("${MISSING:-${SET}}", lookup) == std::nullopt);
}

TEST_CASE("InterpolateEnv warns on a bare $VAR without changing its passthrough value",
          "[mcp_naming]") {
    const std::map<std::string, std::string> vars = {{"TOKEN", "s3cret"}};
    const auto lookup = MapLookup(vars);

    std::vector<std::string> warnings;
    auto on_bare_var = [&warnings](std::string_view name) { warnings.emplace_back(name); };

    // The passthrough value is unchanged by the warning -- only a diagnostic
    // is added, never a behavior change.
    CHECK(InterpolateEnv("$HOME", lookup, nullptr, on_bare_var) ==
          std::optional<std::string>("$HOME"));
    REQUIRE(warnings.size() == 1);
    CHECK(warnings[0] == "HOME");

    // A braced marker is not a "bare" reference and must not also warn.
    warnings.clear();
    CHECK(InterpolateEnv("${TOKEN}", lookup, nullptr, on_bare_var) ==
          std::optional<std::string>("s3cret"));
    CHECK(warnings.empty());

    // An incidental '$' not shaped like an identifier (e.g. a price) never warns.
    warnings.clear();
    CHECK(InterpolateEnv("$5.00", lookup, nullptr, on_bare_var) == std::optional<std::string>("$5.00"));
    CHECK(warnings.empty());

    // A lowercase run may be an inline secret, not a variable: the warning
    // would log it.
    warnings.clear();
    CHECK(InterpolateEnv("Bearer $sk_live_abc123", lookup, nullptr, on_bare_var) ==
          std::optional<std::string>("Bearer $sk_live_abc123"));
    CHECK(warnings.empty());
}
