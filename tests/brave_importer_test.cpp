// search-brave's SecretImporter: the Brave Search API dashboard's key file
// (tests/data/secret_import/brave_key.json, shaped like a real export with a
// fake key) detected, imported host-bound, and an expired key refused --
// alone, through /secret import, and as the built plugin Provides it.

#include <chrono>
#include <cstdlib>
#include <ctime>
#include <filesystem>
#include <fstream>
#include <string>
#include <vector>

#include <catch2/catch_test_macros.hpp>
#include <catch2/matchers/catch_matchers_string.hpp>

#include <nlohmann/json.hpp>

#include "brave_importer.hpp"
#include "commands_core_fixture.hpp"
#include "minimal/common/read_file.hpp"
#include "minimal/config/secret_importer.hpp"
#include "minimal/config/secrets.hpp"
#include "minimal/llm/provider_factory_registry.hpp"
#include "minimal/plugins/plugin_loader.hpp"
#include "minimal/testing/temp_dir.hpp"
#include "minimal/tools/tool_registry.hpp"

using namespace minimal;
using namespace minimal::testing;
using Catch::Matchers::ContainsSubstring;
using Status = minimal::commands::CommandResult::Status;

namespace {

constexpr const char* kFakeKey = "BSAfakeTestKey0123456789abcdefXYZ";  // the fixture's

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

std::string ExportText() {
    const auto file = common::ReadFile(std::filesystem::path(MINIMAL_TESTS_DATA_DIR) /
                                       "secret_import" / "brave_key.json");
    REQUIRE(file.ok());
    return file.contents;
}

nlohmann::json BraveExport() { return nlohmann::json::parse(ExportText()); }

nlohmann::json With(const char* key, nlohmann::json value) {
    auto document = BraveExport();
    document[key] = std::move(value);
    return document;
}

const config::SecretImporter& Importer() {
    static const auto importer = search_brave::MakeBraveImporter();
    return *importer;
}

// `when` as "YYYY-MM-DDTHH:MM:SSZ", to the second (rounded down).
std::string IsoUtc(std::chrono::system_clock::time_point when) {
    const std::time_t seconds = std::chrono::system_clock::to_time_t(when);
    std::tm utc{};
    ::gmtime_r(&seconds, &utc);
    char text[sizeof "YYYY-MM-DDTHH:MM:SSZ"] = {};
    std::strftime(text, sizeof text, "%Y-%m-%dT%H:%M:%SZ", &utc);
    return text;
}

// The importer's refusal, or "" when it imports.
std::string ErrorOf(const nlohmann::json& document) {
    try {
        (void)Importer().Import(document);
    } catch (const config::SecretImportError& error) {
        return error.what();
    }
    return "";
}

}  // namespace

TEST_CASE("the Brave importer detects the dashboard's key file and nothing near it",
          "[brave_importer]") {
    CHECK(Importer().Type() == "brave");
    CHECK(Importer().Detect(BraveExport()));

    CHECK_FALSE(Importer().Detect(With("key", "")));
    CHECK_FALSE(Importer().Detect(With("key", 42)));
    CHECK_FALSE(Importer().Detect(With("header", "Authorization")));
    CHECK_FALSE(Importer().Detect(With("base_url", "https://api.example.com/res/v1")));
    CHECK_FALSE(Importer().Detect(With("base_url", "https://api.search.brave.com.evil.example/")));
    CHECK_FALSE(Importer().Detect(With("base_url", nullptr)));
    CHECK(Importer().Detect(With("base_url", "https://API.search.brave.com:443/res/v1/")));
    CHECK_FALSE(Importer().Detect(nlohmann::json::array()));
    CHECK_FALSE(Importer().Detect(nlohmann::json::object()));
    // Another format's file (SearXNG's env, read into an object) is not Brave's.
    CHECK_FALSE(Importer().Detect({{"SEARXNG_URL", "https://api.search.brave.com/"},
                                   {"SEARXNG_TOKEN", "t"}}));
}

TEST_CASE("the Brave importer stores the key bound to base_url's host and says how to "
          "select the backend",
          "[brave_importer]") {
    const auto secret = Importer().Import(BraveExport());
    CHECK(secret.name == "brave");
    CHECK(secret.value == kFakeKey);
    CHECK(secret.hosts == std::vector<std::string>{"api.search.brave.com"});
    CHECK(secret.next_steps ==
          std::vector<std::string>{
              "To search with it, select the brave backend in tools-web:",
              "  minimal plugin set tools-web search.backend brave",
              "  minimal plugin set tools-web search.api_url "
              "https://api.search.brave.com/res/v1/web/search",
              "  minimal plugin set tools-web search.api_key secret:brave",
              "Then delete the downloaded key file: the key is stored now, and the file holds it "
              "in plain text."});

    // base_url: a trailing slash is dropped; https's own port, spelled out,
    // is the same host; a URL that would need quoting in the printed shell
    // commands is refused.
    CHECK(Importer().Import(With("base_url", "https://api.search.brave.com/res/v1/"))
              .next_steps[2]
              .ends_with(" https://api.search.brave.com/res/v1/web/search"));
    CHECK(Importer().Import(With("base_url", "https://API.search.brave.com:443/res/v1")).hosts ==
          std::vector<std::string>{"api.search.brave.com"});
    for (const char* bad : {"http://api.search.brave.com/res/v1",
                            "https://api.search.brave.com/res/v1;rm -rf ~",
                            "https://api.search.brave.com/$(id)", "https://"}) {
        CAPTURE(bad);
        CHECK_THAT(ErrorOf(With("base_url", bad)), ContainsSubstring("\"base_url\""));
    }
    // Under --type too, only Brave's own host: the key is bound to the host
    // the file names, and the next steps point web_search at it.
    for (const char* elsewhere : {"https://evil.example/res/v1", "https://:443/res/v1",
                                  "https://api.search.brave.com.evil.example/res/v1",
                                  "https://x.api.search.brave.com/res/v1",
                                  "https://api.search.brave.com:8443/res/v1"}) {
        CAPTURE(elsewhere);
        CHECK(ErrorOf(With("base_url", elsewhere)) ==
              "\"base_url\" is not on api.search.brave.com: not a Brave Search API key file");
    }
    CHECK(ErrorOf(With("key", "")) == "no key: \"key\" must be a non-empty string");
    CHECK(ErrorOf(With("key", 42)) == "no key: \"key\" must be a non-empty string");
    // A key no header can carry is refused before it replaces a working
    // one -- by the backend's own rule, and never quoted.
    for (const char* unsendable : {"BSAfake\r\nX-Evil: 1", "BSA fake", "BSAfake\n", "\tBSAfake",
                                   "BSA\x7f" "fake"}) {
        CAPTURE(std::string(unsendable).size());
        const std::string error = ErrorOf(With("key", unsendable));
        CHECK(error == "\"key\" holds whitespace or a control character: not a key the API takes");
        CHECK(error.find("BSA") == std::string::npos);
    }
    CHECK(ErrorOf(With("header", "Authorization")) ==
          "\"header\" is not X-Subscription-Token: not a Brave Search API key");
    // Present but not a string is not the header either.
    for (const auto& odd : {nlohmann::json(42), nlohmann::json(nullptr)}) {
        CHECK(ErrorOf(With("header", odd)) ==
              "\"header\" is not X-Subscription-Token: not a Brave Search API key");
    }
    CHECK(ErrorOf(nlohmann::json::array()) == "not a Brave key file: expected a JSON object");
    // Under --type, a file without "header" is still a key with a base_url.
    auto headerless = BraveExport();
    headerless.erase("header");
    CHECK(ErrorOf(headerless).empty());
}

TEST_CASE("the Brave importer refuses an expired key, and only an expired one",
          "[brave_importer]") {
    for (const char* past : {"2001-01-01T00:00:00Z", "2020-06-30", "2025-01-01T08:00:00.123+02:00",
                             "2025-01-01 08:00:00", "2025-01-01T08:00-0130"}) {
        CAPTURE(past);
        CHECK(ErrorOf(With("expires_at", past)) ==
              std::string("this key expired at ") + past +
                  "; create a new one in the Brave Search API dashboard");
    }
    for (const nlohmann::json& fine : {nlohmann::json("2999-01-01T00:00:00-05:00"),
                                       nlohmann::json("2999-01-01T00:00:00.000000+0530"),
                                       nlohmann::json(nullptr)}) {
        CAPTURE(fine);
        CHECK(Importer().Import(With("expires_at", fine)).next_steps.size() == 5);
    }
    auto without = BraveExport();
    without.erase("expires_at");
    CHECK(Importer().Import(without).next_steps.size() == 5);

    // The boundary, in whole seconds: expiring this second is expired (the
    // clock only moves on), an hour from now is not.
    const auto now = std::chrono::system_clock::now();
    CHECK_THAT(ErrorOf(With("expires_at", IsoUtc(now))), ContainsSubstring("this key expired at "));
    CHECK(ErrorOf(With("expires_at", IsoUtc(now + std::chrono::hours(1)))).empty());

    // Unreadable: imported, with a note rather than a guess either way.
    for (const nlohmann::json& unreadable :
         {nlohmann::json("next tuesday"), nlohmann::json("2025-13-01"), nlohmann::json(1700000000),
          nlohmann::json("2025-01-01T25:00:00Z"), nlohmann::json("2025-02-30"),
          nlohmann::json("2025-01-01T08:00:00.Z"),
          // An out-of-range offset is no offset: read as one, -9999 moved
          // an expired key's instant by over a year.
          nlohmann::json("2026-06-01T00:00:00-9999"), nlohmann::json("2026-06-01T00:00:00+24:00"),
          nlohmann::json("2026-06-01T00:00:00+05:60")}) {
        CAPTURE(unreadable);
        const auto secret = Importer().Import(With("expires_at", unreadable));
        REQUIRE(secret.next_steps.size() == 6);
        CHECK(secret.next_steps[0] ==
              "(\"expires_at\" could not be read; the dashboard shows when the key expires)");
    }
}

TEST_CASE("/secret import reads a Brave export end to end", "[brave_importer][secret_import]") {
    CommandFixture fixture;
    TempDir data;
    ScopedEnv data_env("XDG_DATA_HOME", data.path().string().c_str());
    const auto importer = search_brave::MakeBraveImporter();
    fixture.services.Provide(config::SecretImporterServiceName(importer->Type()), importer.get());

    const auto path = data.path() / "brave-api-key-test.json";
    std::ofstream(path) << ExportText();
    const auto result = fixture.Run("secret", {"import", path.string()});
    REQUIRE(result.status == Status::kOk);
    CHECK(result.message ==
          "imported " + path.string() +
              " as brave: stored secret 'brave' -- reference it as secret:brave\n"
              "bound to hosts: api.search.brave.com\n"
              "To search with it, select the brave backend in tools-web:\n"
              "  minimal plugin set tools-web search.backend brave\n"
              "  minimal plugin set tools-web search.api_url "
              "https://api.search.brave.com/res/v1/web/search\n"
              "  minimal plugin set tools-web search.api_key secret:brave\n"
              "Then delete the downloaded key file: the key is stored now, and the file holds "
              "it in plain text.");
    const config::SecretResolver resolver(data.path() / "minimal" / "secrets.json");
    CHECK(resolver.Bind("secret:brave", "https://api.search.brave.com/res/v1/web/search")
              .Get()
              .value == kFakeKey);

    // Expired: refused through the command too, and nothing changes.
    auto expired = BraveExport();
    expired["key"] = "BSAanotherFakeKey";
    expired["expires_at"] = "2001-01-01T00:00:00Z";
    const auto expired_path = data.path() / "expired.json";
    std::ofstream(expired_path) << expired.dump();
    const auto refused = fixture.Run("secret", {"import", expired_path.string()});
    CHECK(refused.status == Status::kError);
    CHECK(refused.message == "could not import " + expired_path.string() +
                                 " as brave: this key expired at 2001-01-01T00:00:00Z; create a "
                                 "new one in the Brave Search API dashboard");
    CHECK(resolver.Bind("secret:brave", "https://api.search.brave.com/").Get().value == kFakeKey);
    for (const auto& output : {result.message, refused.message}) {
        CHECK(output.find("BSA") == std::string::npos);
    }
}

TEST_CASE("the built search-brave plugin Provides its importer as core.secret_import.brave",
          "[brave_importer]") {
    tools::ToolRegistry tools;
    llm::ProviderFactoryRegistry providers;
    plugins::ServiceRegistry services;
    plugins::PluginLoader loader{
        plugins::HostRegistries{.tools = &tools, .providers = &providers, .services = &services}};
    common::PluginFileCandidate candidate;
    candidate.file = std::filesystem::path(MINIMAL_BUNDLED_SERVER_PLUGIN_DIR) / "search-brave" /
                     "search-brave.so";
    candidate.provenance = common::PluginProvenance::Bundled;
    candidate.enabled = true;
    candidate.config = nlohmann::json::object();
    const auto records = loader.LoadAll({candidate});
    REQUIRE(records.size() == 1);
    INFO(records[0].error);
    REQUIRE(records[0].error.empty());
    CHECK(services.NamesWithPrefix(config::kSecretImporterServicePrefix) ==
          std::vector<std::string>{"core.secret_import.brave"});
    const auto* importer =
        static_cast<const config::SecretImporter*>(services.Find("core.secret_import.brave"));
    REQUIRE(importer != nullptr);
    CHECK(importer->Type() == "brave");
    CHECK(importer->Detect(BraveExport()));
}
