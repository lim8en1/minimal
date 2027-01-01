// Describe mode (config::SchemaRecording): a plugin's schema recorded from
// its own parser, and dry-run validation through the same function.
#include <catch2/catch_test_macros.hpp>
#include <catch2/matchers/catch_matchers_string.hpp>

#include <cstdlib>
#include <filesystem>
#include <string>

#include "bash_settings.hpp"
#include "minimal/common/config_reader.hpp"
#include "minimal/common/plugin_config_schema.hpp"
#include "minimal/plugins/plugin_loader.hpp"

using namespace minimal;
using nlohmann::json;

namespace {

// RAII env var override so tests don't leak state into each other.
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
        if (had_old_) {
            ::setenv(name_.c_str(), old_.c_str(), 1);
        } else {
            ::unsetenv(name_.c_str());
        }
    }

private:
    std::string name_;
    std::string old_;
    bool had_old_ = false;
};

// Every recorded default, placed at its dotted path: the config a user who
// wrote nothing effectively has.
json DefaultsOf(const json& schema) {
    json out = json::object();
    for (const auto& field : schema.at("fields")) {
        if (!field.contains("default")) continue;
        json* node = &out;
        const std::string path = field.at("path");
        std::size_t start = 0;
        for (std::size_t dot; (dot = path.find('.', start)) != std::string::npos; start = dot + 1) {
            node = &(*node)[path.substr(start, dot - start)];
        }
        (*node)[path.substr(start)] = field.at("default");
    }
    return out;
}

const json* FieldAt(const json& schema, const std::string& path) {
    for (const auto& field : schema.at("fields")) {
        if (field.at("path") == path) return &field;
    }
    return nullptr;
}

// A parser with one read of each kind, nested, plus a second file it also
// reads (a bundled defaults file) that must not leak into the schema.
void ParseSample(const json& config) {
    static const json kBundled = {{"other", 1}};
    config::Reader bundled(kBundled, "bundled.json");
    (void)bundled.Int("other", 0);
    bundled.Finish();

    config::Reader root(config, "plugins.d/sample.json");
    root.Describe("limit", {"How many.", config::ApplyPolicy::kLive});
    (void)root.Int("limit", 5, 1, 100);
    (void)root.Bool("flag", true);
    (void)root.Enum("mode", "fast", {"fast", "slow"});
    root.Describe("api_key", {"Key reference.", config::ApplyPolicy::kRestart, true});
    (void)root.String("api_key", "");
    root.RelevantWhen("api_key", "mode", {"slow"});
    (void)root.MaybeDouble("ratio", 0.0, 1.0);
    root.Default("ratio", 0.5);
    config::Reader nested = root.Object("nested");
    (void)nested.StringList("names");
    (void)nested.Raw("blob");
    nested.Finish();
    root.Finish();
}

}  // namespace

TEST_CASE("describe mode records each field the parser reads", "[config_schema]") {
    const json schema = config::DescribeConfig("plugins.d/sample.json", ParseSample);
    CHECK(schema.at("file") == "plugins.d/sample.json");
    CHECK(schema.at("fields").size() == 7);  // bundled.json's "other" is not one

    const json* limit = FieldAt(schema, "limit");
    REQUIRE(limit != nullptr);
    CHECK(limit->at("type") == "integer");
    CHECK(limit->at("default") == 5);
    CHECK(limit->at("minimum") == 1);
    CHECK(limit->at("maximum") == 100);
    CHECK(limit->at("doc") == "How many.");
    CHECK(limit->at("apply") == "live");

    const json* mode = FieldAt(schema, "mode");
    REQUIRE(mode != nullptr);
    CHECK(mode->at("type") == "enum");
    CHECK(mode->at("choices") == json::array({"fast", "slow"}));
    CHECK(mode->at("default") == "fast");
    CHECK(mode->at("apply") == "restart");  // undeclared: the safe default

    CHECK(FieldAt(schema, "flag")->at("default") == true);
    CHECK(FieldAt(schema, "api_key")->at("secret") == true);
    CHECK(FieldAt(schema, "api_key")->at("when") ==
          json{{"field", "mode"}, {"in", json::array({"slow"})}});
    CHECK(FieldAt(schema, "ratio")->at("default") == 0.5);  // Maybe* + Default()
    CHECK(FieldAt(schema, "ratio")->at("maximum") == 1.0);
    CHECK(FieldAt(schema, "nested.names")->at("type") == "string_list");
    CHECK(FieldAt(schema, "nested.blob")->at("type") == "json");
    CHECK(FieldAt(schema, "other") == nullptr);
}

TEST_CASE("an absent optional section is in the schema, as a JSON value",
          "[config_schema][regression]") {
    // MaybeObject returned before its children were read, so describe mode
    // (over {}) recorded nothing under it and the schema refused its keys.
    const json schema = config::DescribeConfig("plugins.d/sample.json", [](const json& config) {
        config::Reader root(config, "plugins.d/sample.json");
        if (auto trigger = root.MaybeObject("trigger")) {
            if (!trigger->MaybeInt("percent", 1, 100)) trigger->Fail("percent", "is required");
            trigger->Finish();
        }
        // A section whose fields are recorded by path is those fields.
        root.Default("retry.max", 3);
        if (auto retry = root.MaybeObject("retry")) retry->Finish();
        root.Finish();
    });
    const json* trigger = FieldAt(schema, "trigger");
    REQUIRE(trigger != nullptr);
    CHECK(trigger->at("type") == "json");
    CHECK_FALSE(trigger->contains("default"));  // absent: nothing to default to
    CHECK(FieldAt(schema, "retry") == nullptr);
    CHECK(FieldAt(schema, "retry.max") != nullptr);
}

TEST_CASE("outside describe mode a reader records nothing and Describe is inert",
          "[config_schema]") {
    REQUIRE_NOTHROW(ParseSample(json::object()));
    // A recording for a different file sees none of this one's reads.
    config::SchemaRecording other("plugins.d/other.json");
    ParseSample(json::object());
    CHECK(other.Schema().at("fields").empty());
}

TEST_CASE("ValidateConfig answers with the parser's own message", "[config_schema]") {
    CHECK(config::ValidateConfig(ParseSample, json{{"limit", 7}}).empty());
    CHECK(config::ValidateConfig(ParseSample, json{{"limit", 0}}) ==
          "plugins.d/sample.json: limit: must be at least 1, got 0");
    CHECK(config::ValidateConfig(ParseSample, json{{"limt", 7}})
              .find("limt: unknown field") != std::string::npos);
}

TEST_CASE("a real plugin's schema: tools-bash", "[config_schema]") {
    const json schema = config::DescribeConfig(
        "plugins.d/tools-bash.json",
        [](const json& config) { (void)tools_bash::ParseBashSettings(config); });
    const json* tasks = FieldAt(schema, "max_background_tasks");
    REQUIRE(tasks != nullptr);
    CHECK(tasks->at("default") == 32);
    CHECK(tasks->contains("doc"));
    CHECK(FieldAt(schema, "inherit_env")->at("choices") == json::array({"allowlist", "all"}));
    for (const auto& field : schema.at("fields")) {
        INFO(field.dump());
        CHECK(field.contains("default"));  // every tools-bash field has one
        CHECK(field.contains("doc"));
    }
}

TEST_CASE("every bundled plugin's schema agrees with its own parser", "[config_schema][bundled]") {
    // decision-advisor's parse reads its bundled defaults file from the config
    // dir; the source tree's bundled/ is that file's origin.
    ScopedEnv config_dir("MINIMAL_CONFIG_DIR", MINIMAL_BUNDLED_DIR);

    int described = 0;
    for (const auto& entry :
         std::filesystem::recursive_directory_iterator(MINIMAL_BUNDLED_SERVER_PLUGIN_DIR)) {
        if (entry.path().extension() != ".so" && entry.path().extension() != ".dylib") continue;
        const auto inspected = plugins::InspectPluginConfig(entry.path());
        INFO(entry.path().string() << ": " << inspected.error);
        REQUIRE(inspected.error.empty());
        if (inspected.config.schema == nullptr) continue;
        REQUIRE(inspected.config.validate != nullptr);  // the macro defines both
        ++described;

        json schema;
        inspected.config.schema(schema);
        INFO(schema.dump(2));
        CHECK(schema.at("file") == "plugins.d/" + inspected.name + ".json");
        REQUIRE_FALSE(schema.at("fields").empty());

        bool any_live = false;
        for (const auto& field : schema.at("fields")) {
            CHECK(field.contains("type"));
            CHECK(field.contains("default"));
            if (inspected.name != "decision-advisor") CHECK(field.contains("doc"));
            any_live = any_live || field.at("apply") == "live";
            // A condition names a real field of the same plugin.
            if (field.contains("when")) {
                CHECK(FieldAt(schema, field.at("when").at("field").get<std::string>()) != nullptr);
            }
        }
        // A plugin that declares a live field must be able to take one.
        if (any_live) CHECK(inspected.config.reconfigure != nullptr);

        // What the schema says the defaults are, the parser accepts; and the
        // parser still refuses what the schema does not list.
        std::string error;
        inspected.config.validate(DefaultsOf(schema), error);
        CHECK(error.empty());
        inspected.config.validate(json{{"no_such_field", 1}}, error);
        CHECK(error.find("no_such_field: unknown field") != std::string::npos);
    }
    // tools-fs, tools-search, tools-bash, tools-python, tools-web, memory,
    // mcp, cost-tracker, auto-naming, project-context, decision-advisor,
    // repetition-guard, sdk-tools, metadata-modelsdev, metadata-huggingface,
    // subagents, tokens-estimate.
    CHECK(described == 17);
}

TEST_CASE("a condition inside a list item names its sibling item-relative",
          "[config_schema][regression]") {
    // The item's "when" kept its describe-time path ("sources[].mode") while
    // the item's own paths were rewritten, so it named no field.
    const json schema = config::DescribeConfig("plugins.d/lists.json", [](const json& config) {
        config::Reader reader(config, "plugins.d/lists.json");
        reader.ObjectList("sources", {{"mode", "a"}}, [](config::Reader& item) {
            (void)item.Enum("mode", "a", {"a", "b"});
            item.RelevantWhen("key", "mode", {"b"});
            (void)item.String("key", "");
            item.Finish();
        });
        reader.Finish();
    });
    const json* list = FieldAt(schema, "sources");
    REQUIRE(list != nullptr);
    const json* key = nullptr;
    for (const auto& item : list->at("items")) {
        if (item.at("path") == "key") key = &item;
    }
    REQUIRE(key != nullptr);
    CHECK(key->at("when").at("field") == "mode");
}

TEST_CASE("an object list records its item fields and a template; items read and fail by index",
          "[config_schema]") {
    const auto parse = [](const json& config, std::vector<std::string>* names) {
        config::Reader reader(config, "plugins.d/lists.json");
        reader.ObjectList("sources", {{"url", "https://example"}}, [&](config::Reader& item) {
            item.Describe("key", {.doc = "the key", .secret = true});
            const std::string url = item.RequireString("url");
            item.String("key", {});
            item.Finish();
            if (names != nullptr) names->push_back(url);
        });
        reader.Finish();
    };
    json schema;
    {
        config::SchemaRecording recording("plugins.d/lists.json");
        parse(json::object(), nullptr);
        schema = recording.Schema();
    }
    REQUIRE(schema.at("fields").size() == 1);   // the items are not top-level fields
    const json& list = schema.at("fields").at(0);
    CHECK(list.at("path") == "sources");
    CHECK(list.at("type") == "object_list");
    CHECK(list.at("item_template") == json{{"url", "https://example"}});
    REQUIRE(list.at("items").size() == 2);
    CHECK(list.at("items").at(0).at("path") == "key");
    CHECK(list.at("items").at(0).at("secret") == true);
    CHECK(list.at("items").at(1).at("path") == "url");
    CHECK(list.at("items").at(1).at("required") == true);

    // Described over a file that HAS items: the real items' reads record
    // nothing of their own (no phantom `sources[0].url` field).
    {
        config::SchemaRecording recording("plugins.d/lists.json");
        parse({{"sources", {{{"url", "a"}}, {{"url", "b"}}}}}, nullptr);
        const json filled = recording.Schema();
        REQUIRE(filled.at("fields").size() == 1);
        CHECK(filled.at("fields").at(0).at("items").size() == 2);
    }

    std::vector<std::string> urls;
    parse({{"sources", {{{"url", "a"}}, {{"url", "b"}}}}}, &urls);
    CHECK(urls == std::vector<std::string>{"a", "b"});
    CHECK_THROWS_WITH(parse({{"sources", {{{"url", "a"}}, json::object()}}}, nullptr),
                      Catch::Matchers::ContainsSubstring("sources[1].url: is required"));
    CHECK_THROWS_WITH(parse({{"sources", {1}}}, nullptr),
                      Catch::Matchers::ContainsSubstring("sources[0]: must be an object"));
    CHECK_THROWS_WITH(parse({{"sources", "x"}}, nullptr),
                      Catch::Matchers::ContainsSubstring("must be a list of objects"));
}

TEST_CASE("an object map records its item fields, its key, and fails on an entry by name",
          "[config_schema]") {
    const auto parse = [](const json& config, std::vector<std::string>* names) {
        config::Reader reader(config, "plugins.d/maps.json");
        reader.ObjectMap("prices", {{"input", 0}},
                         {.doc = "the model id", .format = config::FieldFormat::kModelId},
                         [&](const std::string& name, config::Reader& entry) {
                             (void)entry.MaybeDouble("input", 0.0);
                             entry.Finish();
                             if (names != nullptr) names->push_back(name);
                         });
        reader.Finish();
    };
    json schema;
    {
        config::SchemaRecording recording("plugins.d/maps.json");
        parse(json::object(), nullptr);
        schema = recording.Schema();
    }
    REQUIRE(schema.at("fields").size() == 1);
    const json& map = schema.at("fields").at(0);
    CHECK(map.at("type") == "object_map");
    CHECK(map.at("key") == json({{"doc", "the model id"}, {"format", "model_id"}}));
    CHECK(map.at("item_template") == json({{"input", 0}}));
    REQUIRE(map.at("items").size() == 1);
    CHECK(map.at("items").at(0).at("path") == "input");
    CHECK(map.at("items").at(0).at("type") == "number");

    {
        config::SchemaRecording recording("plugins.d/maps.json");
        parse({{"prices", {{"a", {{"input", 1}}}}}}, nullptr);
        REQUIRE(recording.Schema().at("fields").size() == 1);
    }

    std::vector<std::string> names;
    parse({{"prices", {{"a", {{"input", 1}}}, {"//", "a comment"}, {"b", json::object()}}}}, &names);
    CHECK(names == std::vector<std::string>{"a", "b"});
    CHECK_THROWS_WITH(parse({{"prices", {{"gpt", {{"input", -1}}}}}}, nullptr),
                      Catch::Matchers::ContainsSubstring("prices.gpt.input"));
    CHECK_THROWS_WITH(parse({{"prices", {{"gpt", 3}}}}, nullptr),
                      Catch::Matchers::ContainsSubstring("prices.gpt: must be an object"));
}
