// search-searxng's SecretImporter: the env-style file a SearXNG's proxy
// credentials are kept in (tests/data/secret_import/searxng.env, fake
// values) -- basic and bearer, the refusals, the http-only-when-private rule
// -- alone, through /secret import's dotenv reading, and as the built plugin
// Provides it.

#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <string>
#include <vector>

#include <catch2/catch_test_macros.hpp>
#include <catch2/matchers/catch_matchers_string.hpp>

#include <nlohmann/json.hpp>

#include "commands_core_fixture.hpp"
#include "minimal/common/read_file.hpp"
#include "minimal/config/secret_importer.hpp"
#include "minimal/config/secrets.hpp"
#include "minimal/llm/provider_factory_registry.hpp"
#include "minimal/plugins/plugin_loader.hpp"
#include "minimal/testing/temp_dir.hpp"
#include "minimal/tools/tool_registry.hpp"
#include "searxng_importer.hpp"

using namespace minimal;
using namespace minimal::testing;
using Catch::Matchers::ContainsSubstring;
using Status = minimal::commands::CommandResult::Status;

namespace {

// The fixture's, as /secret's dotenv reading gives them.
constexpr const char* kFakeUser = "fakeuser";
constexpr const char* kFakePassword = "fake pass#word=DO-NOT-SHOW";
constexpr const char* kFakeToken = "fake-token-DO-NOT-SHOW";

class ScopedEnv {
public:
    ScopedEnv(const char* name, const char* value) : name_(name) {
        if (const char* old = std::getenv(name)) {
            had_old_ = true;
            old_ = old;
        }
        ::setenv(name, value, 1);
    }
    ~ScopedEnv() {
        if (had_old_) ::setenv(name_.c_str(), old_.c_str(), 1);
        else ::unsetenv(name_.c_str());
    }

private:
    std::string name_;
    bool had_old_ = false;
    std::string old_;
};

std::string FixtureText() {
    const auto file = common::ReadFile(std::filesystem::path(MINIMAL_TESTS_DATA_DIR) /
                                       "secret_import" / "searxng.env");
    REQUIRE(file.ok());
    return file.contents;
}

nlohmann::json Basic(const char* url = "https://searx.example.com") {
    return {{"SEARXNG_URL", url}, {"SEARXNG_USER", kFakeUser}, {"SEARXNG_PASSWORD", kFakePassword}};
}

nlohmann::json Bearer(const char* url = "https://searx.example.com") {
    return {{"SEARXNG_URL", url}, {"SEARXNG_TOKEN", kFakeToken}};
}

nlohmann::json With(nlohmann::json document, const char* key, nlohmann::json value) {
    document[key] = std::move(value);
    return document;
}

nlohmann::json Without(nlohmann::json document, const char* key) {
    document.erase(key);
    return document;
}

const config::SecretImporter& Importer() {
    static const auto importer = search_searxng::MakeSearxngImporter();
    return *importer;
}

// The importer's refusal, or "" when it imports. Checked never to quote a
// credential.
std::string ErrorOf(const nlohmann::json& document) {
    std::string message;
    try {
        (void)Importer().Import(document);
    } catch (const config::SecretImportError& error) {
        message = error.what();
    }
    CHECK(message.find("DO-NOT-SHOW") == std::string::npos);
    CHECK(message.find(kFakeUser) == std::string::npos);
    return message;
}

std::vector<std::string> Steps(const std::string& api_url, const char* auth) {
    return {"To search with it, select the searxng backend in tools-web:",
            "  minimal plugin set tools-web search.backend searxng",
            "  minimal plugin set tools-web search.api_url '" + api_url + "'",
            std::string("  minimal plugin set tools-web search.options '{\"auth\":\"") + auth +
                "\"}'",
            "  minimal plugin set tools-web search.api_key secret:searxng",
            "SearXNG answers JSON only when its settings.yml lists it: search: formats: [html, "
            "json] (without it every search is a 403).",
            "Then delete the credentials file, or keep it private (chmod 600): the credentials "
            "are stored now, and the file holds them in plain text."};
}

}  // namespace

TEST_CASE("the SearXNG importer detects a URL with basic or bearer credentials",
          "[searxng_importer]") {
    CHECK(Importer().Type() == "searxng");
    CHECK(Importer().Detect(Basic()));
    CHECK(Importer().Detect(Bearer()));
    // Both: detected, so Import can say why it refuses.
    CHECK(Importer().Detect(With(Basic(), "SEARXNG_TOKEN", kFakeToken)));

    CHECK_FALSE(Importer().Detect(Without(Basic(), "SEARXNG_URL")));
    CHECK_FALSE(Importer().Detect(With(Basic(), "SEARXNG_URL", "")));
    CHECK_FALSE(Importer().Detect(Without(Basic(), "SEARXNG_PASSWORD")));
    CHECK_FALSE(Importer().Detect(With(Basic(), "SEARXNG_USER", "")));
    CHECK_FALSE(Importer().Detect(With(Bearer(), "SEARXNG_TOKEN", "")));
    CHECK_FALSE(Importer().Detect(With(Bearer(), "SEARXNG_TOKEN", 42)));
    CHECK_FALSE(Importer().Detect({{"SEARXNG_URL", "https://searx.example.com"}}));
    CHECK_FALSE(Importer().Detect(nlohmann::json::array()));
    CHECK_FALSE(Importer().Detect(nlohmann::json::object()));
    // Brave's export is not SearXNG's.
    CHECK_FALSE(Importer().Detect({{"key", "k"}, {"base_url", "https://api.search.brave.com/"}}));
}

TEST_CASE("the SearXNG importer stores user:password or the token, bound to the URL's host",
          "[searxng_importer]") {
    const auto basic = Importer().Import(Basic());
    CHECK(basic.name == "searxng");
    CHECK(basic.value == std::string(kFakeUser) + ":" + kFakePassword);
    CHECK(basic.hosts == std::vector<std::string>{"searx.example.com"});
    CHECK(basic.next_steps == Steps("https://searx.example.com/search?format=json", "basic"));

    const auto bearer = Importer().Import(Bearer("https://Searx.Example.com:8443/searx/"));
    CHECK(bearer.name == "searxng");
    CHECK(bearer.value == kFakeToken);
    CHECK(bearer.hosts == std::vector<std::string>{"searx.example.com:8443"});
    CHECK(bearer.next_steps ==
          Steps("https://Searx.Example.com:8443/searx/search?format=json", "bearer"));

    // A URL already at /search is not given another; trailing slashes go.
    CHECK(Importer().Import(Basic("https://searx.example.com/search//")).next_steps[2] ==
          "  minimal plugin set tools-web search.api_url "
          "'https://searx.example.com/search?format=json'");
    // Regression: the test looked at the whole URL, so a host named
    // `search` ("...//search") lost the path.
    CHECK(Importer().Import(Basic("https://search")).next_steps[2] ==
          "  minimal plugin set tools-web search.api_url 'https://search/search?format=json'");
    // A password may hold ':' -- basic auth splits at the first one.
    CHECK(Importer().Import(With(Basic(), "SEARXNG_PASSWORD", "a:b:c")).value ==
          std::string(kFakeUser) + ":a:b:c");
}

TEST_CASE("the SearXNG importer refuses ambiguous, missing and unsendable credentials",
          "[searxng_importer]") {
    CHECK(ErrorOf(With(Basic(), "SEARXNG_TOKEN", kFakeToken)) ==
          "both SEARXNG_USER/SEARXNG_PASSWORD and SEARXNG_TOKEN are set: ambiguous; remove the "
          "one the instance does not use");
    // Only half the pair beside a token: named as it is, not as "both".
    CHECK(ErrorOf(Without(With(Basic(), "SEARXNG_TOKEN", kFakeToken), "SEARXNG_PASSWORD")) ==
          "both SEARXNG_USER and SEARXNG_TOKEN are set: ambiguous; remove the one the instance "
          "does not use");
    CHECK(ErrorOf(Without(With(Basic(), "SEARXNG_TOKEN", kFakeToken), "SEARXNG_USER")) ==
          "both SEARXNG_PASSWORD and SEARXNG_TOKEN are set: ambiguous; remove the one the "
          "instance does not use");
    CHECK(ErrorOf(Without(Basic(), "SEARXNG_URL")) ==
          "no SEARXNG_URL: the instance's address is needed to bind the credentials to it");
    CHECK(ErrorOf(With(Bearer(), "SEARXNG_URL", "")) ==
          "no SEARXNG_URL: the instance's address is needed to bind the credentials to it");
    CHECK_THAT(ErrorOf({{"SEARXNG_URL", "https://searx.example.com"}}),
               ContainsSubstring("no credentials: set SEARXNG_USER and SEARXNG_PASSWORD"));
    for (const char* half : {"SEARXNG_USER", "SEARXNG_PASSWORD"}) {
        CAPTURE(half);
        CHECK(ErrorOf(Without(Basic(), half)) ==
              "basic auth needs both SEARXNG_USER and SEARXNG_PASSWORD, non-empty");
        CHECK(ErrorOf(With(Basic(), half, "")) ==
              "basic auth needs both SEARXNG_USER and SEARXNG_PASSWORD, non-empty");
    }
    CHECK(ErrorOf(With(Basic(), "SEARXNG_USER", "fakeuser:DO-NOT-SHOW")) ==
          "SEARXNG_USER contains ':', which HTTP basic auth cannot carry");
    CHECK(ErrorOf(With(Basic(), "SEARXNG_PASSWORD", "DO-NOT-SHOW\r\nX-Evil: 1")) ==
          "SEARXNG_USER or SEARXNG_PASSWORD contains a control character");
    CHECK(ErrorOf(With(Bearer(), "SEARXNG_TOKEN", "DO-NOT-SHOW\n")) ==
          "SEARXNG_TOKEN contains a control character");
    // A bearer token is sent bare, so the backend refuses a space in it.
    CHECK(ErrorOf(With(Bearer(), "SEARXNG_TOKEN", "DO-NOT SHOW")) ==
          "SEARXNG_TOKEN contains whitespace");
    CHECK_THAT(ErrorOf(nlohmann::json::array()),
               ContainsSubstring("not a SearXNG credentials file"));
}

TEST_CASE("the SearXNG importer takes a plain http(s) URL, http only on a private host",
          "[searxng_importer]") {
    const std::string syntax =
        "\"SEARXNG_URL\" must be a plain http:// or https:// URL with a host, such as "
        "https://searx.example.com";
    for (const char* bad : {"searx.example.com", "ftp://searx.example.com", "HTTPS://searx.example.com",
                            "https://", "https:///", "https://:8443/", "https://.example.com",
                            "https://a..b/"}) {
        CAPTURE(bad);
        CHECK(ErrorOf(Basic(bad)) == syntax);
    }
    // Characters a copied shell command would read: refused, never quoted.
    for (const char* unplain : {"https://searx.example.com/search?format=json",
                                "https://searx.example.com/#x", "https://searx.example.com/$(id)",
                                "https://searx.example.com/a b", "https://searx.example.com/'"}) {
        CAPTURE(unplain);
        CHECK(ErrorOf(Basic(unplain)) == syntax + ", without a query, '@' or quoting");
    }
    // '@' past the host is no userinfo, and a bracketed host is IPv6: each
    // refused for its own reason.
    CHECK(ErrorOf(Basic("https://searx.example.com/a@b")) ==
          syntax + ", without a query, '@' or quoting");
    for (const char* v6 : {"http://[::1]:8888", "https://[2001:db8::1]/"}) {
        CAPTURE(v6);
        CHECK(ErrorOf(Basic(v6)) ==
              "\"SEARXNG_URL\" has an IPv6 address, which the importer does not take; use a name "
              "or an IPv4 address");
    }
    // Userinfo: the password belongs in SEARXNG_PASSWORD, and is not echoed.
    CHECK(ErrorOf(Basic("https://fakeuser:DO-NOT-SHOW@searx.example.com/")) ==
          "\"SEARXNG_URL\" carries user:password@; give them as SEARXNG_USER and "
          "SEARXNG_PASSWORD instead");
    for (const char* port : {"https://searx.example.com:0/", "https://searx.example.com:65536/",
                             "https://searx.example.com:/", "https://searx.example.com:84a3/",
                             "https://searx.example.com:1:2/"}) {
        CAPTURE(port);
        CHECK(ErrorOf(Basic(port)) == "\"SEARXNG_URL\" has an invalid port");
    }

    // http: cleartext credentials only where the network is the operator's.
    const std::string cleartext =
        "\"SEARXNG_URL\" is http:// on a public host: the credentials would be sent in "
        "cleartext; use https:// (http:// is taken for loopback and private hosts only)";
    for (const char* open : {"http://searx.example.com", "http://8.8.8.8:8888", "http://172.32.0.1",
                             "http://100.128.0.1", "http://192.169.0.1", "http://searx.local.example.com",
                             "http://1.2.3"}) {
        CAPTURE(open);
        CHECK(ErrorOf(Basic(open)) == cleartext);
    }
    for (const char* own : {"http://localhost:8888", "http://LOCALHOST", "http://127.0.0.1:8888/",
                            "http://10.1.2.3", "http://172.16.0.1", "http://172.31.255.255",
                            "http://192.168.1.10:8080/searx", "http://169.254.1.1",
                            "http://100.64.0.1", "http://100.127.255.255", "http://0.0.0.0:8888",
                            "http://searxng:8080", "http://searx.localhost", "http://searx.local",
                            "http://searx.home.arpa", "http://home.arpa:8888",
                            "http://searx.corp.internal"}) {
        CAPTURE(own);
        CHECK(ErrorOf(Basic(own)).empty());
    }

    // A host ending in a number is an address, read as a resolver reads it
    // (inet_aton: decimal, 0x hex, leading-zero octal, short forms) and
    // judged by its range -- never a single-label name, which is private.
    for (const char* numeric_public : {"http://134744072", "http://0x08080808", "http://8.8.2056",
                                       "http://010.1.2.3", "http://0x8.0x8.0x8.0x8",
                                       "http://011.1.2.3", "http://1.2.3"}) {
        CAPTURE(numeric_public);
        CHECK(ErrorOf(Basic(numeric_public)) == cleartext);
    }
    for (const char* numeric_private : {"http://2130706433", "http://0x7f000001", "http://127.1",
                                        "http://0177.0.0.1", "http://0x7f.1:8888", "http://012.1.2.3",
                                        "http://192.168.0x1.010", "http://0", "http://00"}) {
        CAPTURE(numeric_private);
        CHECK(ErrorOf(Basic(numeric_private)).empty());
    }
    // Numeric but no address: refused whatever the scheme.
    for (const char* not_an_address :
         {"https://256.1.1.1", "https://1.2.3.4.5", "https://08.1.1.1", "https://0x",
          "https://4294967296", "https://1.16777216", "https://1.2.65536", "https://1.2.3.256",
          "https://searx.0x1", "https://99999999999999999999"}) {
        CAPTURE(not_an_address);
        CHECK(ErrorOf(Basic(not_an_address)) ==
              "\"SEARXNG_URL\"'s host is numeric but not an IPv4 address");
    }
    // A name with a numeric label, not last, is a name.
    CHECK(ErrorOf(Basic("https://1.2.3.example.com")).empty());
    CHECK(ErrorOf(Basic("http://1.2.3.example.com")) == cleartext);

    CHECK(Importer().Import(Basic("http://192.168.1.10:8080/searx")).hosts ==
          std::vector<std::string>{"192.168.1.10:8080"});
    CHECK(Importer().Import(Basic("http://searxng:8080")).next_steps[2] ==
          "  minimal plugin set tools-web search.api_url 'http://searxng:8080/search?format=json'");
}

TEST_CASE("/secret import reads a SearXNG env file end to end", "[searxng_importer][secret_import]") {
    CommandFixture fixture;
    TempDir data;
    ScopedEnv data_env("XDG_DATA_HOME", data.path().string().c_str());
    const auto importer = search_searxng::MakeSearxngImporter();
    fixture.services.Provide(config::SecretImporterServiceName(importer->Type()), importer.get());

    const auto path = data.path() / "searxng.env";
    std::ofstream(path) << FixtureText();
    const auto result = fixture.Run("secret", {"import", path.string()});
    REQUIRE(result.status == Status::kOk);
    CHECK(result.message ==
          "imported " + path.string() +
              " as searxng: stored secret 'searxng' -- reference it as secret:searxng\n"
              "bound to hosts: searx.example.com\n"
              "To search with it, select the searxng backend in tools-web:\n"
              "  minimal plugin set tools-web search.backend searxng\n"
              "  minimal plugin set tools-web search.api_url "
              "'https://searx.example.com/search?format=json'\n"
              "  minimal plugin set tools-web search.options '{\"auth\":\"basic\"}'\n"
              "  minimal plugin set tools-web search.api_key secret:searxng\n"
              "SearXNG answers JSON only when its settings.yml lists it: search: formats: [html, "
              "json] (without it every search is a 403).\n"
              "Then delete the credentials file, or keep it private (chmod 600): the credentials "
              "are stored now, and the file holds them in plain text.");
    const config::SecretResolver resolver(data.path() / "minimal" / "secrets.json");
    CHECK(resolver.Bind("secret:searxng", "https://searx.example.com/search?format=json")
              .Get()
              .value == std::string(kFakeUser) + ":" + kFakePassword);

    // --type, after the path, on a bearer file; and an ambiguous one refused
    // with nothing changed.
    const auto token_path = data.path() / "token.env";
    std::ofstream(token_path) << "export SEARXNG_URL=https://searx.example.com\n"
                              << "SEARXNG_TOKEN='" << kFakeToken << "'\n";
    const auto typed = fixture.Run("secret", {"import", token_path.string(), "--type", "searxng"});
    REQUIRE(typed.status == Status::kOk);
    CHECK_THAT(typed.message, ContainsSubstring("(replacing the previous one)"));
    CHECK_THAT(typed.message, ContainsSubstring("search.options '{\"auth\":\"bearer\"}'"));
    CHECK(resolver.Bind("secret:searxng", "https://searx.example.com/").Get().value == kFakeToken);

    const auto both_path = data.path() / "both.env";
    std::ofstream(both_path) << FixtureText() << "SEARXNG_TOKEN=" << kFakeToken << "\n";
    const auto refused = fixture.Run("secret", {"import", both_path.string()});
    CHECK(refused.status == Status::kError);
    CHECK(refused.message == "could not import " + both_path.string() +
                                 " as searxng: both SEARXNG_USER/SEARXNG_PASSWORD and "
                                 "SEARXNG_TOKEN are set: ambiguous; remove the one the instance "
                                 "does not use");
    CHECK(resolver.Bind("secret:searxng", "https://searx.example.com/").Get().value == kFakeToken);

    for (const auto& output : {result.message, typed.message, refused.message}) {
        CHECK(output.find("DO-NOT-SHOW") == std::string::npos);
        CHECK(output.find(kFakeUser) == std::string::npos);
    }
}

TEST_CASE("the built search-searxng plugin Provides its importer as core.secret_import.searxng",
          "[searxng_importer]") {
    tools::ToolRegistry tools;
    llm::ProviderFactoryRegistry providers;
    plugins::ServiceRegistry services;
    plugins::PluginLoader loader{
        plugins::HostRegistries{.tools = &tools, .providers = &providers, .services = &services}};
    common::PluginFileCandidate candidate;
    candidate.file = std::filesystem::path(MINIMAL_BUNDLED_SERVER_PLUGIN_DIR) / "search-searxng" /
                     "search-searxng.so";
    candidate.provenance = common::PluginProvenance::Bundled;
    candidate.enabled = true;
    candidate.config = nlohmann::json::object();
    const auto records = loader.LoadAll({candidate});
    REQUIRE(records.size() == 1);
    INFO(records[0].error);
    REQUIRE(records[0].error.empty());
    CHECK(services.NamesWithPrefix(config::kSecretImporterServicePrefix) ==
          std::vector<std::string>{"core.secret_import.searxng"});
    const auto* importer =
        static_cast<const config::SecretImporter*>(services.Find("core.secret_import.searxng"));
    REQUIRE(importer != nullptr);
    CHECK(importer->Type() == "searxng");
    CHECK(importer->Detect(Basic()));
}
