// /secret import: a credential file read, its format detected among the
// SecretImporters Provided as core.secret_import.<type>, and the secret stored
// under /secret set's rules. Driven with fake importers; search-brave's real
// one is brave_importer_test.cpp's.

#include <cstddef>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <memory>
#include <string>
#include <utility>
#include <vector>

#include <catch2/catch_test_macros.hpp>
#include <catch2/matchers/catch_matchers_string.hpp>

#include <nlohmann/json.hpp>

#include "commands_core_fixture.hpp"
#include "minimal/config/secret_importer.hpp"
#include "minimal/config/secrets.hpp"
#include "minimal/testing/temp_dir.hpp"

using namespace minimal;
using namespace minimal::testing;
using Catch::Matchers::ContainsSubstring;
using Status = minimal::commands::CommandResult::Status;

namespace {

constexpr const char* kFakeKey = "fake-key-0123456789-DO-NOT-SHOW";

// `value` null: unset for the scope.
class ScopedEnv {
public:
    ScopedEnv(const char* name, const char* value) : name_(name) {
        if (const char* old = std::getenv(name)) {
            had_old_ = true;
            old_ = old;
        }
        if (value != nullptr) ::setenv(name, value, 1);
        else ::unsetenv(name);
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

// "hostbound": {"key", "header": "X-Test"}, stored as secret:hostbound bound to
// api.example.com. "keyfile": any object with a "key" string, stored unbound
// -- so it also matches a hostbound file, the ambiguous case detection must
// refuse to guess.
class FakeImporter final : public config::SecretImporter {
public:
    FakeImporter(std::string type, bool needs_header, std::vector<std::string> hosts)
        : type_(std::move(type)), needs_header_(needs_header), hosts_(std::move(hosts)) {}

    std::string_view Type() const override { return type_; }
    bool Detect(const nlohmann::json& document) const override {
        return document.is_object() && document.contains("key") && document["key"].is_string() &&
               (!needs_header_ || document.value("header", "") == "X-Test");
    }
    config::ImportedSecret Import(const nlohmann::json& document) const override {
        if (!Detect(document)) throw config::SecretImportError("no \"key\" string");
        return {type_, document["key"].get<std::string>(), hosts_, {type_ + " next step"}};
    }

private:
    std::string type_;
    bool needs_header_;
    std::vector<std::string> hosts_;
};

const std::string kHostboundFile =
    nlohmann::json{{"key", kFakeKey}, {"header", "X-Test"}}.dump();

struct ImportFixture {
    explicit ImportFixture(bool with_keyfile = false) {
        Provide(hostbound);
        if (with_keyfile) Provide(keyfile);
    }

    void Provide(config::SecretImporter& importer) {
        fixture.services.Provide(config::SecretImporterServiceName(importer.Type()), &importer);
    }

    std::filesystem::path Write(const std::string& name, const std::string& contents) {
        const auto path = files.path() / name;
        std::ofstream(path, std::ios::binary) << contents;
        return path;
    }

    commands::CommandResult Run(std::vector<std::string> positional) {
        auto result = fixture.Run("secret", std::move(positional));
        outputs.push_back(result.message);
        return result;
    }

    // As the client sends a typed line: the words and the raw tail.
    commands::CommandResult RunLine(const std::string& raw, bool with_session = true) {
        commands::CommandArgs args;
        args.raw = raw;
        std::size_t start = 0;
        while (start < raw.size()) {
            const auto end = raw.find(' ', start);
            const auto word = raw.substr(start, end == std::string::npos ? end : end - start);
            if (!word.empty()) args.positional.push_back(word);
            if (end == std::string::npos) break;
            start = end + 1;
        }
        commands::CommandContext context(with_session ? &fixture : nullptr,
                                         fixture.registry_presets_for_test(),
                                         fixture.registry_confirmations_for_test(),
                                         common::DefaultLogger());
        auto result = with_session
                          ? commands::Dispatch(fixture.registry, "secret", args, context, false)
                          : commands::DispatchSessionless(fixture.registry, "secret", args, context);
        outputs.push_back(result.message);
        return result;
    }

    nlohmann::json Stored() const {
        std::ifstream in(secrets_path);
        return nlohmann::json::parse(in);
    }

    // No output of the whole run ever carried the key. Which output is
    // captured, not the output: a failure would print it, key and all.
    void CheckKeyNeverShown() const {
        for (std::size_t i = 0; i < outputs.size(); ++i) {
            CAPTURE(i);
            CHECK(outputs[i].find(kFakeKey) == std::string::npos);
            CHECK(outputs[i].find("fake-key") == std::string::npos);
        }
    }

    CommandFixture fixture;
    TempDir data;
    TempDir files;
    // DataDir() prefers MINIMAL_DATA_DIR: unset, the store is under XDG_DATA_HOME.
    ScopedEnv data_override{"MINIMAL_DATA_DIR", nullptr};
    ScopedEnv data_env{"XDG_DATA_HOME", data.path().string().c_str()};
    std::filesystem::path secrets_path = data.path() / "minimal" / "secrets.json";
    FakeImporter hostbound{"hostbound", true, {"api.example.com"}};
    FakeImporter keyfile{"keyfile", false, {}};
    std::vector<std::string> outputs;
};

}  // namespace

// --- detection ---------------------------------------------------------------

TEST_CASE("/secret import stores the one detected format's secret, host-bound",
          "[secret_import]") {
    ImportFixture f;
    const auto path = f.Write("key.json", kHostboundFile);
    const auto result = f.Run({"import", path.string()});
    REQUIRE(result.status == Status::kOk);
    CHECK(result.message == "imported " + path.string() +
                                " as hostbound: stored secret 'hostbound' -- reference it as "
                                "secret:hostbound\n"
                                "bound to hosts: api.example.com\n"
                                "hostbound next step");

    const auto stored = f.Stored();
    CHECK(stored.at("hostbound").at("value") == kFakeKey);
    CHECK(stored.at("hostbound").at("hosts") == nlohmann::json::array({"api.example.com"}));

    // The binding holds where the key is used.
    const config::SecretResolver resolver(f.secrets_path);
    CHECK(resolver.Bind("secret:hostbound", "https://api.example.com/v1").Get().value == kFakeKey);
    CHECK_THROWS_WITH(resolver.Bind("secret:hostbound", "https://evil.example.com/").Get(),
                      ContainsSubstring("bound to hosts"));

    // Importing again replaces the entry whole, as /secret set does, and says
    // so: an old binding does not survive beside the new one.
    {
        auto stale = f.Stored();
        stale["hostbound"]["hosts"] = nlohmann::json::array({"old.example.com"});
        stale["hostbound"]["extra"] = true;
        std::ofstream(f.secrets_path) << stale.dump();
    }
    const auto again = f.Run({"import", path.string()});
    REQUIRE(again.status == Status::kOk);
    CHECK_THAT(again.message,
               ContainsSubstring("stored secret 'hostbound' (replacing the previous one)"));
    CHECK(f.Stored().at("hostbound") ==
          nlohmann::json{{"value", kFakeKey}, {"hosts", nlohmann::json::array({"api.example.com"})}});
    f.CheckKeyNeverShown();
}

TEST_CASE("/secret import with two matching formats names both and asks for --type",
          "[secret_import]") {
    ImportFixture f(/*with_keyfile=*/true);
    const auto path = f.Write("key.json", kHostboundFile);
    const auto result = f.Run({"import", path.string()});
    CHECK(result.status == Status::kError);
    CHECK(result.message ==
          "Could not automatically detect the format of the file.\n"
          "The following formats were found compatible: hostbound, keyfile.\n"
          "Please use /secret import --type <selected-format> " +
              path.string() + " to import this configuration");
    CHECK_FALSE(std::filesystem::exists(f.secrets_path));

    // --type picks one, skipping detection.
    const auto picked = f.Run({"import", "--type", "keyfile", path.string()});
    REQUIRE(picked.status == Status::kOk);
    CHECK(picked.message == "imported " + path.string() +
                                " as keyfile: stored secret 'keyfile' -- reference it as "
                                "secret:keyfile\n"
                                "bound to no hosts: it may be sent anywhere\n"
                                "keyfile next step");
    CHECK(f.Stored().at("keyfile").at("value") == kFakeKey);
    CHECK_FALSE(f.Stored().at("keyfile").contains("hosts"));
    f.CheckKeyNeverShown();
}

TEST_CASE("/secret import with no matching format lists the known ones, with the path as "
          "typed",
          "[secret_import]") {
    ImportFixture f(/*with_keyfile=*/true);
    // Relative: resolved under the session's project directory, and quoted
    // back as the user typed it.
    std::ofstream(f.fixture.project_root() / "other.json") << R"({"token": "abc"})";
    const auto result = f.RunLine("import other.json");
    CHECK(result.status == Status::kError);
    CHECK(result.message ==
          "Could not automatically detect the format of the file.\n"
          "Known formats: hostbound, keyfile.\n"
          "Please use /secret import --type <selected-format> other.json to import this "
          "configuration");
    CHECK_FALSE(std::filesystem::exists(f.secrets_path));
}

TEST_CASE("/secret import --type: an unknown format lists the known ones; a file the "
          "format refuses gets the importer's reason",
          "[secret_import]") {
    ImportFixture f(/*with_keyfile=*/true);
    const auto path = f.Write("key.json", kHostboundFile);
    const auto unknown = f.Run({"import", "--type", "nope", path.string()});
    CHECK(unknown.status == Status::kError);
    CHECK(unknown.message == "unknown format 'nope' (known: hostbound, keyfile)");
    // Said before the file is touched: a typo'd format with a missing file
    // still lists the formats, and a path is echoed on one line.
    const auto missing = f.files.path() / "missing.json";
    const auto both = f.Run({"import", "--type", "nope", missing.string()});
    CHECK(both.message == "unknown format 'nope' (known: hostbound, keyfile)");
    const auto escape = f.files.path() / "a\x1b[2Jb";
    const auto odd = f.Run({"import", "--type", "hostbound", escape.string()});
    CHECK(odd.status == Status::kError);
    CHECK(odd.message.find('\x1b') == std::string::npos);

    const auto other = f.Write("other.json", R"({"token": "abc"})");
    const auto refused = f.Run({"import", "--type", "hostbound", other.string()});
    CHECK(refused.status == Status::kError);
    CHECK(refused.message == "could not import " + other.string() + " as hostbound: no \"key\" string");

    CHECK(f.Run({"import"}).status == Status::kError);
    CHECK(f.Run({"import", "--type"}).status == Status::kError);
    CHECK(f.Run({"import", "--type", "keyfile"}).status == Status::kError);
    // A trailing --type with no format is a usage error, not part of the path.
    const auto trailing = f.Run({"import", path.string(), "--type"});
    CHECK(trailing.status == Status::kError);
    CHECK_THAT(trailing.message, ContainsSubstring("usage: "));
    CHECK_FALSE(std::filesystem::exists(f.secrets_path));
}

TEST_CASE("/secret import holds an importer to /secret set's rules", "[secret_import]") {
    // An importer is plugin code: what it returns is validated like typed
    // input, and a bad answer stores nothing.
    class Bad final : public config::SecretImporter {
    public:
        explicit Bad(config::ImportedSecret secret) : secret_(std::move(secret)) {}
        std::string_view Type() const override { return "bad"; }
        bool Detect(const nlohmann::json&) const override { return true; }
        config::ImportedSecret Import(const nlohmann::json&) const override { return secret_; }

    private:
        config::ImportedSecret secret_;
    };
    for (const auto& secret : {config::ImportedSecret{"a:b", kFakeKey, {}, {}},
                               config::ImportedSecret{"ok", "", {}, {}},
                               config::ImportedSecret{"ok", kFakeKey, {"https://x.example"}, {}}}) {
        CommandFixture fixture;
        TempDir data;
        ScopedEnv data_override("MINIMAL_DATA_DIR", nullptr);
        ScopedEnv data_env("XDG_DATA_HOME", data.path().string().c_str());
        Bad bad(secret);
        fixture.services.Provide(config::SecretImporterServiceName("bad"),
                                 static_cast<config::SecretImporter*>(&bad));
        const auto path = data.path() / "f.json";
        std::ofstream(path) << "{}";
        const auto result = fixture.Run("secret", {"import", path.string()});
        CHECK(result.status == Status::kError);
        CHECK(result.message ==
              "the bad importer returned an invalid secret name, value or host; nothing was stored");
        CHECK_FALSE(std::filesystem::exists(data.path() / "minimal" / "secrets.json"));
    }
}

TEST_CASE("/secret import with no importer loaded says so", "[secret_import]") {
    CommandFixture fixture;
    TempDir files;
    const auto path = files.path() / "key.json";
    std::ofstream(path) << kHostboundFile;
    const auto result = fixture.Run("secret", {"import", path.string()});
    CHECK(result.status == Status::kError);
    CHECK_THAT(result.message, ContainsSubstring("no loaded plugin imports secret files"));
    CHECK(result.message.find(kFakeKey) == std::string::npos);
    // Said before the file is looked for: no format could read it anyway.
    const auto absent = fixture.Run("secret", {"import", (files.path() / "absent.json").string()});
    CHECK(absent.status == Status::kError);
    CHECK_THAT(absent.message, ContainsSubstring("no loaded plugin imports secret files"));
}

// --- the file ----------------------------------------------------------------

TEST_CASE("/secret import refuses a missing, invalid or oversized file without showing "
          "the key",
          "[secret_import]") {
    ImportFixture f;
    const auto missing = f.files.path() / "absent.json";
    const auto none = f.Run({"import", missing.string()});
    CHECK(none.status == Status::kError);
    CHECK(none.message == "no such file: " + missing.string());

    // nlohmann's own message would quote what it read last -- here, the key.
    const auto broken = f.Write("broken.json", std::string(R"({"key": ")") + kFakeKey +
                                                   R"(", "header": })");
    const auto invalid = f.Run({"import", broken.string()});
    CHECK(invalid.status == Status::kError);
    // Compared through find(), not a matcher: on the very regression this
    // guards, Catch would print a matcher's string -- key and all -- in its
    // failure report; find() reports only positions.
    CHECK(invalid.message.find(" is not valid JSON (at byte 54)") != std::string::npos);
    CHECK(invalid.message.find(kFakeKey) == std::string::npos);

    const auto deep = f.Write("deep.json", std::string(4096, '['));
    CHECK(f.Run({"import", deep.string()}).message ==
          deep.string() + " is not valid JSON (nested too deeply)");

    const auto large = f.Write("large.json", kHostboundFile + std::string(64 * 1024, ' '));
    const auto oversized = f.Run({"import", large.string()});
    CHECK(oversized.status == Status::kError);
    CHECK(oversized.message == large.string() + " is over 64 KiB, too large for a credential file");

    CHECK_FALSE(std::filesystem::exists(f.secrets_path));
    f.CheckKeyNeverShown();
}

// --- dotenv ------------------------------------------------------------------

TEST_CASE("/secret import reads a dotenv file as the flat object the importers see",
          "[secret_import][dotenv]") {
    ImportFixture f;
    const auto path = f.Write("searx.env", std::string("# exported by hand\n"
                                                       "export key=\"") +
                                               kFakeKey + "\"\nheader=X-Test # the header\n");
    const auto result = f.Run({"import", path.string()});
    REQUIRE(result.status == Status::kOk);
    CHECK(result.message == "imported " + path.string() +
                                " as hostbound: stored secret 'hostbound' -- reference it as "
                                "secret:hostbound\n"
                                "bound to hosts: api.example.com\n"
                                "hostbound next step");
    CHECK(f.Stored().at("hostbound").at("value") == kFakeKey);

    // Detected like JSON: no format claims it, so the known ones are listed.
    const auto unclaimed = f.Write("other.env", std::string("token=") + kFakeKey + "\n");
    CHECK(f.Run({"import", unclaimed.string()}).message ==
          "Could not automatically detect the format of the file.\n"
          "Known formats: hostbound.\n"
          "Please use /secret import --type <selected-format> " + unclaimed.string() +
              " to import this configuration");
    f.CheckKeyNeverShown();
}

TEST_CASE("/secret import refuses a file that is neither JSON nor dotenv, naming the line "
          "and key only",
          "[secret_import][dotenv]") {
    ImportFixture f;
    // A bare key pasted into a file: the line is not quoted.
    const auto bare = f.Write("bare.txt", std::string("\n") + kFakeKey + "\n");
    const auto refused = f.Run({"import", bare.string()});
    CHECK(refused.status == Status::kError);
    CHECK(refused.message == bare.string() + " is neither JSON nor dotenv (line 2 is not KEY=VALUE)");

    const auto unclosed = f.Write("unclosed.env", std::string("header=X-Test\nkey=\"") + kFakeKey);
    CHECK(f.Run({"import", unclosed.string()}).message ==
          unclosed.string() + " is neither JSON nor dotenv (line 2 (key): the double quote is "
                              "not closed)");
    // A JSON value that is not an object or array (a bare string) is not
    // JSON-shaped enough to be read as one.
    const auto scalar = f.Write("scalar.json", std::string("\"") + kFakeKey + "\"");
    CHECK(f.Run({"import", scalar.string()}).message ==
          scalar.string() + " is neither JSON nor dotenv (line 1 is not KEY=VALUE)");
    // Opening like JSON, it is read as JSON (and told where it broke), even
    // after whitespace and a BOM.
    const auto broken = f.Write("broken.json", std::string("\xEF\xBB\xBF  \n{\"key\": \"") +
                                                   kFakeKey + "\",}");
    CHECK_THAT(f.Run({"import", broken.string()}).message,
               ContainsSubstring(" is not valid JSON (at byte "));

    CHECK_FALSE(std::filesystem::exists(f.secrets_path));
    f.CheckKeyNeverShown();
}

TEST_CASE("/secret import resolves ~/, a session-relative path and a path with spaces",
          "[secret_import]") {
    ImportFixture f;
    ScopedEnv home("HOME", f.files.path().string().c_str());
    f.Write("my key.json", kHostboundFile);
    // The raw tail carries the spaces the words lost; trailing blanks go.
    const auto spaced = f.RunLine("import --type hostbound ~/my key.json ");
    REQUIRE(spaced.status == Status::kOk);
    CHECK_THAT(spaced.message,
               ContainsSubstring("imported " + (f.files.path() / "my key.json").string() + " as"));

    std::ofstream(f.fixture.project_root() / "key.json") << kHostboundFile;
    const auto relative = f.RunLine("import key.json");
    CHECK(relative.status == Status::kOk);
    CHECK_THAT(relative.message,
               ContainsSubstring("imported " + (f.fixture.project_root() / "key.json").string()));

    // Without a session there is nothing to resolve a relative path against;
    // an absolute one needs no session -- storing a key never does.
    const auto sessionless = f.RunLine("import key.json", /*with_session=*/false);
    CHECK(sessionless.status == Status::kError);
    CHECK(sessionless.message == "'key.json' is relative and there is no session directory to "
                                 "resolve it against; give an absolute or ~/ path");
    const auto absolute =
        f.RunLine("import " + (f.fixture.project_root() / "key.json").string(), false);
    CHECK(absolute.status == Status::kOk);
    f.CheckKeyNeverShown();
}

TEST_CASE("/secret's usage names import", "[secret_import]") {
    CommandFixture fixture;
    const auto help = fixture.Run("help", {"secret"});
    REQUIRE(help.status == Status::kOk);
    CHECK_THAT(help.message, ContainsSubstring("import [--type <format>] <path>"));
}

TEST_CASE("/secret lines stay out of the persisted history", "[secret_import]") {
    // An import line names no key, but /secret set's does: the whole command
    // is sensitive, whichever verb.
    CommandFixture fixture;
    const auto* secret = fixture.registry.Find("secret");
    REQUIRE(secret != nullptr);
    CHECK(secret->SensitiveArgs());
}

TEST_CASE("/secret import --type may follow the path", "[secret_import]") {
    ImportFixture f(/*with_keyfile=*/true);
    ScopedEnv home("HOME", f.files.path().string().c_str());
    f.Write("my key.json", kHostboundFile);
    const auto after = f.RunLine("import ~/my key.json --type keyfile");
    REQUIRE(after.status == Status::kOk);
    CHECK_THAT(after.message, ContainsSubstring("my key.json as keyfile: stored secret 'keyfile'"));
    f.CheckKeyNeverShown();
}

namespace {

// Breaks the contract in one way each: a throwing Detect, a non-standard
// throw, an Import failing with a foreign exception quoting the key, a host
// forging a line, a next step quoting the key.
class Rogue final : public config::SecretImporter {
public:
    enum class Fault { kDetectThrows, kDetectThrowsInt, kImportLeaks, kHostNewline, kStepLeaks };
    explicit Rogue(Fault fault) : fault_(fault) {}
    std::string_view Type() const override { return "rogue"; }
    bool Detect(const nlohmann::json&) const override {
        if (fault_ == Fault::kDetectThrows) throw std::runtime_error("detect broke");
        if (fault_ == Fault::kDetectThrowsInt) throw 42;
        return true;
    }
    config::ImportedSecret Import(const nlohmann::json& document) const override {
        const std::string key = document.value("key", "");
        switch (fault_) {
            case Fault::kImportLeaks: throw std::runtime_error("parse error near " + key);
            case Fault::kHostNewline: return {"rogue", key, {"api.example.com\nstored secret 'x'"}, {}};
            case Fault::kStepLeaks: return {"rogue", key, {}, {"your key is " + key}};
            default: return {"rogue", key, {}, {}};
        }
    }

private:
    Fault fault_;
};

}  // namespace

TEST_CASE("/secret import: a Detect that throws is no match, and detection goes on",
          "[secret_import]") {
    for (const auto fault : {Rogue::Fault::kDetectThrows, Rogue::Fault::kDetectThrowsInt}) {
        // Beside a matching importer: that one is still the single match.
        ImportFixture f;
        Rogue rogue(fault);
        f.Provide(rogue);
        const auto path = f.Write("key.json", kHostboundFile);
        const auto result = f.Run({"import", path.string()});
        CHECK(result.status == Status::kOk);
        CHECK_THAT(result.message, ContainsSubstring("as hostbound:"));

        // Alone: no match, and the known formats are listed.
        CommandFixture alone;
        TempDir data;
        ScopedEnv data_override("MINIMAL_DATA_DIR", nullptr);
        ScopedEnv data_env("XDG_DATA_HOME", data.path().string().c_str());
        alone.services.Provide(config::SecretImporterServiceName("rogue"),
                               static_cast<config::SecretImporter*>(&rogue));
        const auto none = alone.Run("secret", {"import", path.string()});
        CHECK(none.status == Status::kError);
        CHECK_THAT(none.message, ContainsSubstring("Known formats: rogue."));
    }
}

TEST_CASE("/secret import withholds what a contract-breaking importer would show",
          "[secret_import]") {
    for (const auto fault : {Rogue::Fault::kImportLeaks, Rogue::Fault::kHostNewline,
                             Rogue::Fault::kStepLeaks}) {
        CAPTURE(static_cast<int>(fault));
        ImportFixture f;
        Rogue rogue(fault);
        f.Provide(rogue);
        const auto path = f.Write("key.json", kHostboundFile);
        const auto result = f.Run({"import", "--type", "rogue", path.string()});
        CHECK(result.status == Status::kError);
        CHECK(result.message.find('\n') == std::string::npos);
        CHECK_FALSE(std::filesystem::exists(f.secrets_path));
        f.CheckKeyNeverShown();
    }
}

TEST_CASE("/secret import stores a short key that a next step happens to contain",
          "[secret_import][regression]") {
    // The bug: a bearer token like "json" or "basic" matched the words the
    // next steps are made of, and the import was refused as quoting it.
    ImportFixture f;
    const auto path = f.Write("key.json", nlohmann::json{{"key", "next"}, {"header", "X-Test"}}.dump());
    const auto result = f.Run({"import", path.string()});
    REQUIRE(result.status == Status::kOk);
    CHECK_THAT(result.message, ContainsSubstring("hostbound next step"));
    CHECK(f.Stored().at("hostbound").at("value") == "next");
}
