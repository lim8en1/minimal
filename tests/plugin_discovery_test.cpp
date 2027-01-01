// plugins.json and the per-plugin config files beside it (plugins.d/):
// parsing, degradation, the serialize round-trip the startup rewrite relies
// on, and discovery carrying each plugin's file onto its candidate.
#include <catch2/catch_test_macros.hpp>

#include <unistd.h>

#include <filesystem>
#include <fstream>
#include <string>
#include <vector>

#include "minimal/common/plugin_config.hpp"
#include "minimal/plugins/plugin_discovery.hpp"
#include "minimal/testing/temp_dir.hpp"

using namespace minimal;
using minimal::testing::TempDir;
using plugins::ParsePluginConfig;
using plugins::PluginConfig;
using plugins::Provenance;
using plugins::SerializePluginConfig;

namespace {

// A bundled dir holding `modules`, and an empty plugins.d beside it.
struct Layout {
    TempDir root;
    std::filesystem::path bundled = root.path() / "bundled";
    std::filesystem::path config_dir = root.path() / "plugins.d";

    explicit Layout(std::initializer_list<const char*> modules) {
        std::filesystem::create_directories(bundled);
        std::filesystem::create_directories(config_dir);
        for (const char* module : modules) std::ofstream(bundled / module) << "x";
    }
    void Write(const std::string& name, const std::string& text) const {
        std::ofstream(config_dir / name) << text;
    }
};

}  // namespace

TEST_CASE("an inline config object is refused, naming the file it moved to",
          "[plugin_config]") {
    // Per-plugin config lives in plugins.d/<stem>.json. A leftover "config"
    // is a named problem rather than a silently ignored key: the plugin
    // would otherwise load with every default while the user believed their
    // settings applied.
    const auto config = ParsePluginConfig(R"({
      "plugins": [
        {"file": "tools-bash.so", "provenance": "bundled", "enabled": true,
         "config": {"timeout_s": 30}}
      ]
    })");
    CHECK(config.plugins.empty());
    REQUIRE(config.problems.size() == 1);
    CHECK(config.problems[0].find("plugins.json: plugins[0].config") != std::string::npos);
    CHECK(config.problems[0].find("plugins.d/tools-bash.json") != std::string::npos);
}

TEST_CASE("a wrong-typed entry is named and dropped; later entries still parse",
          "[plugin_config][regression]") {
    const std::string text = R"({
      "plugins": [
        {"file": "a.so", "enabled": "true"},
        {"file": "b.so", "provenance": 1, "enabled": true},
        {"file": 42, "enabled": true},
        {"file": "d.so", "enabled": true}
      ]
    })";

    const auto config = ParsePluginConfig(text);
    REQUIRE(config.plugins.size() == 1);
    CHECK(config.plugins[0].file == "d.so");
    CHECK(config.plugins[0].enabled == true);
    REQUIRE(config.problems.size() == 3);
    CHECK(config.problems[2].find("plugins[2].file: must be a string") != std::string::npos);
}

TEST_CASE("a second entry for the same (provenance, file) is a problem; the first stands",
          "[plugin_config][regression]") {
    // Discovery honoured the first entry while the server's toggle and its
    // "enabled in file" read walked every row (last wins): boot and /config
    // disagreed, and the file kept the contradiction.
    const auto config = ParsePluginConfig(R"({
      "plugins": [
        {"file": "a.so", "provenance": "bundled", "enabled": false},
        {"file": "a.so", "provenance": "user", "enabled": true},
        {"file": "a.so", "provenance": "bundled", "enabled": true}
      ]
    })");
    REQUIRE(config.plugins.size() == 2);
    CHECK(config.plugins[0].enabled == false);
    CHECK(config.plugins[1].provenance == Provenance::User);
    REQUIRE(config.problems.size() == 1);
    CHECK(config.problems[0].find("plugins[2]: a second entry for 'a.so'") != std::string::npos);

    // Two entries that both name no provenance are the same claim too.
    const auto loose = ParsePluginConfig(
        R"({"plugins": [{"file": "b.so"}, {"file": "b.so", "enabled": true}]})");
    CHECK(loose.plugins.size() == 1);
    CHECK(loose.problems.size() == 1);
}

TEST_CASE("an entry without provenance or enabled resolves at discovery",
          "[plugin_discovery]") {
    // A hand-written {"file": ...} used to be read as a USER plugin that is
    // DISABLED. Now the file name claims the plugin and the default applies.
    const Layout layout({"alpha.so"});
    auto config = ParsePluginConfig(R"({"plugins": [{"file": "alpha.so"}]})");
    const auto candidates = plugins::DiscoverPlugins(layout.bundled, {}, config);
    REQUIRE(candidates.size() == 1);
    CHECK(candidates[0].enabled);
    REQUIRE(config.plugins.size() == 1);
    CHECK(config.plugins[0].provenance == Provenance::Bundled);
    CHECK(config.plugins[0].enabled == true);
    CHECK(config.problems.empty());
}

TEST_CASE("an entry without provenance is ambiguous when both sides ship the name",
          "[plugin_discovery]") {
    const Layout layout({"alpha.so"});
    const auto user = layout.root.path() / "user";
    std::filesystem::create_directories(user);
    { std::ofstream(user / "alpha.so") << "x"; }

    auto config = ParsePluginConfig(R"({"plugins": [{"file": "alpha.so", "enabled": true}]})");
    (void)plugins::DiscoverPlugins(layout.bundled, user, config);
    REQUIRE(config.problems.size() == 1);
    CHECK(config.problems[0].find("names no provenance") != std::string::npos);
}

TEST_CASE("a broken entry governs only the plugin of its own provenance",
          "[plugin_discovery][regression]") {
    // A typo'd USER entry saying enabled:true once enabled the bundled plugin
    // of that name, which its build shipped disabled-by-default.
    const Layout layout({"alpha.so"});
    { std::ofstream(layout.bundled / "alpha.disabled-by-default") << ""; }
    auto config = ParsePluginConfig(
        R"({"plugins": [{"file": "alpha.so", "provenance": "user", "enabled": true,
                         "typo": 1}]})");
    REQUIRE(config.problems.size() == 1);
    auto candidates = plugins::DiscoverPlugins(layout.bundled, {}, config);
    REQUIRE(candidates.size() == 1);
    CHECK(candidates[0].provenance == Provenance::Bundled);
    CHECK_FALSE(candidates[0].enabled);

    // Its own provenance: what it said, even against the default.
    config = ParsePluginConfig(
        R"({"plugins": [{"file": "alpha.so", "provenance": "bundled", "enabled": true,
                         "typo": 1}]})");
    candidates = plugins::DiscoverPlugins(layout.bundled, {}, config);
    REQUIRE(candidates.size() == 1);
    CHECK(candidates[0].enabled);
}

TEST_CASE("a broken entry naming no provenance enables neither side of a shared name",
          "[plugin_discovery][regression]") {
    const Layout layout({"alpha.so"});
    const auto user = layout.root.path() / "user";
    std::filesystem::create_directories(user);
    { std::ofstream(user / "alpha.so") << "x"; }

    auto config =
        ParsePluginConfig(R"({"plugins": [{"file": "alpha.so", "enabled": true, "typo": 1}]})");
    const auto candidates = plugins::DiscoverPlugins(layout.bundled, user, config);
    REQUIRE(candidates.size() == 2);
    CHECK_FALSE(candidates[0].enabled);
    CHECK_FALSE(candidates[1].enabled);
}

TEST_CASE("a bundled entry this build no longer ships is retired; user entries stay",
          "[plugin_discovery]") {
    // An upgrade that removes a bundled plugin (opencode-compat.so) left its
    // entry in plugins.json for good. Discovery drops it and names it, so the
    // host says so once, on the write that removes it.
    const Layout layout({"alpha.so"});
    auto config = ParsePluginConfig(R"({"plugins": [
      {"file": "alpha.so", "provenance": "bundled", "enabled": true},
      {"file": "gone.so", "provenance": "bundled", "enabled": false},
      {"file": "mine.so", "provenance": "user", "enabled": true},
      {"file": "loose.so", "enabled": true}
    ]})");
    REQUIRE(config.problems.empty());
    const auto candidates = plugins::DiscoverPlugins(layout.bundled, {}, config);
    REQUIRE(candidates.size() == 1);
    CHECK(config.retired == std::vector<std::string>{"gone.so"});
    std::vector<std::string> kept;
    for (const auto& entry : config.plugins) kept.push_back(entry.file);
    // The user's own entries -- and one naming no provenance -- are theirs to
    // remove, file or no file.
    CHECK(kept == std::vector<std::string>{"alpha.so", "mine.so", "loose.so"});
    CHECK(SerializePluginConfig(config).find("gone.so") == std::string::npos);
}

TEST_CASE("retire_missing_bundled: false keeps a missing bundled plugin's entry",
          "[plugin_discovery]") {
    // Several builds sharing one config dir (an installed server and a
    // build-tree one) ship different plugin sets: each would retire the
    // other's entries, and a plugin the user disabled would come back on.
    const Layout layout({"alpha.so"});
    auto config = ParsePluginConfig(R"({"retire_missing_bundled": false, "plugins": [
      {"file": "alpha.so", "provenance": "bundled", "enabled": true},
      {"file": "elsewhere.so", "provenance": "bundled", "enabled": false}
    ]})");
    REQUIRE(config.problems.empty());
    CHECK_FALSE(config.retire_missing_bundled);
    (void)plugins::DiscoverPlugins(layout.bundled, {}, config);
    CHECK(config.retired.empty());
    REQUIRE(config.plugins.size() == 2);
    CHECK(config.plugins[1].file == "elsewhere.so");
    CHECK(config.plugins[1].enabled == false);

    // Written back as the file said it.
    const auto saved = nlohmann::json::parse(SerializePluginConfig(config));
    CHECK(saved.at("retire_missing_bundled") == false);
}

TEST_CASE("retire_missing_bundled is written back explicitly, true unless set false",
          "[plugin_config]") {
    // A file without the key (every file written before it existed) gets it,
    // so the switch is visible where its effect is.
    const auto without = ParsePluginConfig(R"({"plugins": []})");
    REQUIRE(without.problems.empty());
    CHECK(without.retire_missing_bundled);
    CHECK(nlohmann::json::parse(SerializePluginConfig(without)).at("retire_missing_bundled") ==
          true);
    // A fresh config (no file yet) likewise.
    CHECK(nlohmann::json::parse(SerializePluginConfig(PluginConfig{}))
              .at("retire_missing_bundled") == true);
    // It is modelled, not an unknown key carried through.
    CHECK_FALSE(ParsePluginConfig(R"({"retire_missing_bundled": true})")
                    .preserved.contains("retire_missing_bundled"));
}

TEST_CASE("a non-boolean retire_missing_bundled is a problem naming the key, and retires "
          "nothing",
          "[plugin_config]") {
    const Layout layout({"alpha.so"});
    auto config = ParsePluginConfig(R"({"retire_missing_bundled": "no", "plugins": [
      {"file": "gone.so", "provenance": "bundled", "enabled": false}]})");
    REQUIRE(config.problems.size() == 1);
    CHECK(config.problems[0].find("plugins.json: retire_missing_bundled: must be true or false") !=
          std::string::npos);
    (void)plugins::DiscoverPlugins(layout.bundled, {}, config);
    CHECK(config.retired.empty());
}

TEST_CASE("no bundled entry is retired when the bundled dir is missing or empty",
          "[plugin_discovery][invariant]") {
    // "Nothing found" there is not "nothing ships": dropping every entry
    // would re-enable, once the dir is back, each plugin the user turned off.
    const auto text = R"({"plugins": [
      {"file": "alpha.so", "provenance": "bundled", "enabled": false}]})";
    TempDir root;
    auto missing = ParsePluginConfig(text);
    (void)plugins::DiscoverPlugins(root.path() / "no-such-dir", {}, missing);
    CHECK(missing.retired.empty());
    CHECK(missing.plugins.size() == 1);

    const Layout empty(std::initializer_list<const char*>{});
    auto none = ParsePluginConfig(text);
    (void)plugins::DiscoverPlugins(empty.bundled, {}, none);
    CHECK(none.retired.empty());
    CHECK(none.plugins.size() == 1);
}

TEST_CASE("serialization round-trips entries, aliases and unmodelled keys", "[plugin_config]") {
    // main.cpp rewrites plugins.json on every startup.
    PluginConfig config;
    PluginConfig::Entry bash;
    bash.file = "tools-bash.so";
    bash.provenance = Provenance::Bundled;
    bash.enabled = true;
    config.plugins.push_back(bash);
    PluginConfig::Entry custom;
    custom.file = "custom.so";
    custom.provenance = Provenance::User;
    custom.enabled = false;
    config.plugins.push_back(custom);
    config.aliases["custom.tool"] = "tool";
    config.preserved["future_key"] = true;

    const std::string saved = SerializePluginConfig(config);
    CHECK(saved.find("\"config\"") == std::string::npos);  // no inline config, ever
    const auto reparsed = ParsePluginConfig(saved);
    CHECK(reparsed.problems.empty());
    REQUIRE(reparsed.plugins.size() == 2);
    CHECK(reparsed.plugins[1].enabled == false);
    CHECK(reparsed.aliases.at("custom.tool") == "tool");
    CHECK(reparsed.preserved.contains("future_key"));
    CHECK(SerializePluginConfig(reparsed) == saved);  // idempotent
}

TEST_CASE("comment keys inside aliases survive the rewrite", "[plugin_config][regression]") {
    // The reader skips "//" keys in the aliases map and the serializer
    // rebuilt it from the map alone: the startup rewrite deleted them.
    const auto config = ParsePluginConfig(
        R"({"plugins": [], "aliases": {"//": "why x is renamed", "p.x": "y"}})");
    REQUIRE(config.problems.empty());
    CHECK(config.aliases.size() == 1);
    const auto reparsed = ParsePluginConfig(SerializePluginConfig(config));
    CHECK(reparsed.alias_comments == nlohmann::json{{"//", "why x is renamed"}});
    CHECK(reparsed.aliases.at("p.x") == "y");

    // Comments alone are still the user's aliases object.
    const auto only_comment = ParsePluginConfig(R"({"aliases": {"//": "none yet"}})");
    CHECK(SerializePluginConfig(only_comment).find("none yet") != std::string::npos);
}

TEST_CASE("comment keys inside a plugins entry survive the rewrite",
          "[plugin_config][regression]") {
    // The reader accepted "//" keys in an entry, and the serializer rebuilt
    // each entry from its modelled fields: the startup rewrite deleted them.
    const auto config = ParsePluginConfig(
        R"({"plugins": [{"//": "off until the key arrives", "file": "a.so", "enabled": false}]})");
    REQUIRE(config.problems.empty());
    const auto reparsed = ParsePluginConfig(SerializePluginConfig(config));
    REQUIRE(reparsed.plugins.size() == 1);
    CHECK(reparsed.plugins[0].comments == nlohmann::json{{"//", "off until the key arrives"}});
    CHECK(reparsed.plugins[0].file == "a.so");
}

TEST_CASE("discovery carries each plugin's plugins.d file onto its candidate",
          "[plugin_discovery]") {
    // The candidate is what the loader sees: this is the wire a plugin's
    // config rides from its file to the registration context.
    const Layout layout({"alpha.so", "beta.so"});
    layout.Write("alpha.json", R"({"echo_value": "from plugins.d"})");

    PluginConfig config;
    const auto candidates =
        plugins::DiscoverPlugins(layout.bundled, {}, config, layout.config_dir);
    REQUIRE(candidates.size() == 2);
    CHECK(candidates[0].config == nlohmann::json{{"echo_value", "from plugins.d"}});
    CHECK_FALSE(candidates[0].config_error.has_value());
    CHECK(candidates[1].config == nlohmann::json::object());  // no file: {}
    CHECK_FALSE(candidates[1].config_error.has_value());
}

TEST_CASE("an unreadable plugins.d file is the candidate's error, never a silent {}",
          "[plugin_discovery]") {
    const Layout layout({"alpha.so", "beta.so", "gamma.so"});
    layout.Write("alpha.json", "{ not json");
    layout.Write("beta.json", "[1, 2, 3]");
    layout.Write("gamma.json", "");  // empty reads as absent

    PluginConfig config;
    const auto candidates =
        plugins::DiscoverPlugins(layout.bundled, {}, config, layout.config_dir);
    REQUIRE(candidates.size() == 3);
    REQUIRE(candidates[0].config_error.has_value());
    CHECK(candidates[0].config_error->find("plugins.d/alpha.json: invalid JSON") !=
          std::string::npos);
    REQUIRE(candidates[1].config_error.has_value());
    CHECK(candidates[1].config_error->find("plugins.d/beta.json: must be a JSON object") !=
          std::string::npos);
    CHECK_FALSE(candidates[2].config_error.has_value());
    CHECK(candidates[2].config == nlohmann::json::object());
}

TEST_CASE("a disabled plugin's plugins.d file is not read", "[plugin_discovery]") {
    // A broken file must not fail a plugin the user switched off.
    const Layout layout({"alpha.so"});
    layout.Write("alpha.json", "{ not json");
    auto config = ParsePluginConfig(
        R"({"plugins": [{"file": "alpha.so", "provenance": "bundled", "enabled": false}]})");
    const auto candidates =
        plugins::DiscoverPlugins(layout.bundled, {}, config, layout.config_dir);
    REQUIRE(candidates.size() == 1);
    CHECK_FALSE(candidates[0].enabled);
    CHECK_FALSE(candidates[0].config_error.has_value());
}

TEST_CASE("serializing keeps preserved keys only when they are an object", "[plugin_discovery]") {
    // A caller holding a malformed file keeps its raw text in `preserved`;
    // serializing over it threw a JSON type error instead of writing a file.
    common::PluginConfigFile config;
    config.preserved = "not { json";
    const auto text = common::SerializePluginConfigFile(config);
    CHECK(nlohmann::json::parse(text).contains("plugins"));

    config.preserved = nlohmann::json{{"note", "kept"}};
    CHECK(nlohmann::json::parse(common::SerializePluginConfigFile(config)).value("note", "") ==
          "kept");
}
