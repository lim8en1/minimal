// config/secrets.hpp: the reference syntax, the store document, host
// bindings. providers_config_test.cpp covers the same resolver as
// providers.json reaches it; this file covers it on its own.

#include <catch2/catch_test_macros.hpp>
#include <catch2/matchers/catch_matchers_string.hpp>

#include <cstdlib>
#include <fstream>
#include <memory>
#include <string>

#include <nlohmann/json.hpp>

#include "minimal/config/secrets.hpp"
#include "minimal/testing/temp_dir.hpp"

using namespace minimal::config;
namespace testing = minimal::testing;
using Catch::Matchers::ContainsSubstring;

namespace {

void WriteStore(const std::filesystem::path& path, const std::string& contents) {
    std::filesystem::create_directories(path.parent_path());
    std::ofstream(path) << contents;
}

}  // namespace

TEST_CASE("HostAllowed matches host, and port only when the binding names one", "[secrets]") {
    CHECK(HostAllowed({}, "http://anything:1234/v1"));
    CHECK(HostAllowed({}, ""));

    const std::vector<std::string> hosts = {"api.example.com", "127.0.0.1:8080", "[::1]:9000"};
    CHECK(HostAllowed(hosts, "https://api.example.com/v1"));
    CHECK(HostAllowed(hosts, "https://API.Example.com:8443/v1"));  // case-folded, any port
    CHECK(HostAllowed(hosts, "http://127.0.0.1:8080/v1"));
    CHECK_FALSE(HostAllowed(hosts, "http://127.0.0.1:8081/v1"));
    CHECK_FALSE(HostAllowed(hosts, "http://127.0.0.1/v1"));  // implied :80
    CHECK(HostAllowed(hosts, "http://[::1]:9000/"));
    CHECK_FALSE(HostAllowed(hosts, "http://api.example.com.evil.test/"));
    // userinfo is not the host: the classic "trusted@evil" spelling.
    CHECK_FALSE(HostAllowed(hosts, "http://api.example.com@evil.test/"));
    CHECK(HostAllowed({"api.example.com:443"}, "https://api.example.com/v1"));  // implied :443
    // A bound secret is never sent where the destination cannot be checked.
    CHECK_FALSE(HostAllowed(hosts, ""));
    // A malformed spec matches nothing -- it never widens to any port.
    for (const char* bad : {"api.example.com:", "[::1]junk", "[::1]:", "[::1", "api.example.com:x",
                            ":443", "[]", "a:b:host", "[evil.example]"}) {
        CAPTURE(bad);
        CHECK_FALSE(ValidHostSpec(bad));
        CHECK_FALSE(HostAllowed({bad}, "https://api.example.com:9999/v1"));
        CHECK_FALSE(HostAllowed({bad}, "http://[::1]:9999/"));
    }
    for (const char* good : {"api.example.com", "api.example.com:443", "[::1]", "[::1]:9000", "::1"}) {
        CAPTURE(good);
        CHECK(ValidHostSpec(good));
    }
    CHECK_FALSE(ValidHostSpec("https://api.example.com"));
    CHECK_FALSE(ValidHostSpec(""));
}

TEST_CASE("ParseSecretStore is strict: a malformed entry is named, never skipped",
          "[secrets]") {
    const auto entries = ParseSecretStore(R"({
      "// note": "comments are allowed",
      "good": {"value": "v1", "hosts": ["a.example"]}
    })");
    REQUIRE(entries.size() == 1);
    CHECK(entries[0].first == "good");
    CHECK(entries[0].second.value == "v1");
    CHECK(entries[0].second.hosts == std::vector<std::string>{"a.example"});

    // A skipped entry would read as "not set"; a skipped hosts binding would
    // let a host-bound key go anywhere. Both are errors.
    CHECK_THROWS_WITH(ParseSecretStore(R"({"a": "sk-bare"})"),
                      ContainsSubstring("secrets.json: a: must be an object"));
    CHECK_THROWS_WITH(ParseSecretStore(R"({"a": {"hosts": ["x"]}})"),
                      ContainsSubstring("secrets.json: a.value: is required"));
    CHECK_THROWS_WITH(ParseSecretStore(R"({"a": {"value": "v", "hosts": "api.example"}})"),
                      ContainsSubstring("secrets.json: a.hosts: must be a list of strings"));
    CHECK_THROWS_WITH(ParseSecretStore(R"({"a": {"value": "v", "hosts": ["x", 7]}})"),
                      ContainsSubstring("a.hosts: must contain only strings"));
    CHECK_THROWS_WITH(ParseSecretStore(R"({"a": {"value": "v", "host": ["x"]}})"),
                      ContainsSubstring("a.host: unknown field"));
    CHECK_THROWS_WITH(ParseSecretStore(R"({"a": {"value": "v", "hosts": ["x.example:"]}})"),
                      ContainsSubstring("a.hosts: 'x.example:' is not host, host:port, an IPv6 address"));

    CHECK(ParseSecretStore("").empty());
    CHECK_THROWS_WITH(ParseSecretStore("{"), ContainsSubstring("invalid JSON"));
    // Where it broke, never the text around it: that may be a secret.
    try {
        (void)ParseSecretStore(R"({"k": {"value": "sk-SECRET-123" oops}})");
        FAIL("expected a parse error");
    } catch (const std::exception& error) {
        const std::string message = error.what();
        CHECK(message.find("invalid JSON at byte") != std::string::npos);
        CHECK(message.find("SECRET") == std::string::npos);
    }
    // A host is quoted escaped and bounded.
    const std::string long_host = "\x1b[2J" + std::string(500, 'h') + ":";
    try {
        (void)ParseSecretStore(nlohmann::json{{"a", {{"value", "v"}, {"hosts", {long_host}}}}}.dump());
        FAIL("expected the host to be refused");
    } catch (const std::exception& error) {
        const std::string message = error.what();
        CHECK(message.find('\x1b') == std::string::npos);
        CHECK(message.find("\\x1b") != std::string::npos);
        CHECK(message.size() < 400);
    }
    CHECK_THROWS_AS(ParseSecretStore("[]"), std::runtime_error);
    // A shape error names the type it found, never the value: a numeric
    // key, a key pasted into hosts, the whole file as one string.
    for (const char* text : {R"("sk-SECRET-123")", R"({"a": {"value": 98765432}})",
                             R"({"a": {"value": "v", "hosts": [98765432]}})",
                             R"({"a": {"value": "v", "hosts": {"k": "sk-SECRET-123"}}})"}) {
        INFO(text);
        try {
            (void)ParseSecretStore(text);
            FAIL("expected a shape error");
        } catch (const std::exception& error) {
            const std::string message = error.what();
            CHECK(message.find("SECRET") == std::string::npos);
            CHECK(message.find("98765432") == std::string::npos);
        }
    }
    CHECK_THROWS_WITH(ParseSecretStore(R"({"a": {"value": 98765432}})"),
                      ContainsSubstring("a.value: must be a string, got number"));
}

TEST_CASE("Bind: empty, literal and env references", "[secrets]") {
    const SecretResolver resolver(std::filesystem::path("/nonexistent/secrets.json"));

    CHECK_FALSE(resolver.Bind("", "http://x").configured());

    const auto literal = resolver.Bind("sk-literal", "http://x");
    CHECK(literal.Get().value == "sk-literal");
    CHECK(literal.description() == "inline api_key");

    ::setenv("MINIMAL_TEST_SECRET_ENV", "from-env", 1);
    const auto env = resolver.Bind("env:MINIMAL_TEST_SECRET_ENV", "http://x");
    ::unsetenv("MINIMAL_TEST_SECRET_ENV");
    // Fixed at bind: the environment of a running process does not change.
    CHECK(env.Get().value == "from-env");
    CHECK(env.Get().source == "env MINIMAL_TEST_SECRET_ENV");

    // Unset binds (one provider's missing key never aborts startup); each use
    // fails naming the variable.
    const auto unset = resolver.Bind("env:MINIMAL_TEST_SECRET_ENV", "http://x");
    CHECK(unset.configured());
    CHECK_THROWS_WITH(unset.Get(), ContainsSubstring("unset"));
    CHECK_THROWS(resolver.Bind("env:", "http://x"));
    // A reference from a config file is escaped in its message, as hosts are.
    const auto controls = resolver.Bind("env:MINIMAL_TEST_\x1b[31m", "http://x");
    CHECK_THROWS_WITH(controls.Get(), ContainsSubstring("\\x1b[31m"));

    // A typo'd scheme is refused rather than sent as the key; the error names
    // the scheme, never the value.
    CHECK_THROWS_WITH(resolver.Bind("secrets:openai", "http://x"),
                      ContainsSubstring("unknown key reference scheme 'secrets:'"));
    CHECK_THROWS(resolver.Bind("Env:FOO", "http://x"));
    CHECK(resolver.Bind("sk-or-v1:abc", "http://x").Get().value == "sk-or-v1:abc");

    // Equality is the reference, never the value.
    CHECK(resolver.Bind("secret:a", "http://x") == resolver.Bind("secret:a", "http://y"));
    CHECK_FALSE(resolver.Bind("secret:a", "http://x") == resolver.Bind("secret:b", "http://x"));
    CHECK(minimal::common::SecretHandle{} == minimal::common::SecretHandle{});
    CHECK_FALSE(minimal::common::SecretHandle{} == resolver.Bind("secret:a", "http://x"));
    // An empty getter is no credential, not one whose Get() throws
    // std::bad_function_call.
    CHECK_FALSE(minimal::common::SecretHandle("id", "desc", {}).configured());
}

TEST_CASE("Bind: a stored secret is read per Get, and its binding is enforced", "[secrets]") {
    testing::TempDir dir;
    const auto store = dir.path() / "secrets.json";
    const SecretResolver resolver(store);

    const auto handle = resolver.Bind("secret:emb", "http://127.0.0.1:8080/v1/embeddings");
    CHECK_THROWS_WITH(handle.Get(), ContainsSubstring("/secret set emb"));
    // A name the message escapes gets no command naming a different key.
    const auto escaped = resolver.Bind("secret:cl\xC3\xA9", "http://127.0.0.1:8080/v1/x");
    CHECK_THROWS_WITH(escaped.Get(), ContainsSubstring("set it with /secret set"));

    WriteStore(store, R"({"emb": {"value": "v1", "hosts": ["127.0.0.1:8080"]}})");
    CHECK(handle.Get().value == "v1");
    CHECK(handle.Get().source == store.string());

    WriteStore(store, R"({"emb": {"value": "v2", "hosts": ["127.0.0.1:9999"]}})");
    CHECK_THROWS_WITH(handle.Get(), ContainsSubstring("may not be sent to 127.0.0.1:8080"));

    // An unparsable destination is quoted escaped: a crafted url cannot
    // forge a log line or drive a terminal.
    const auto crafted = resolver.Bind("secret:emb", "not a url\n\x1b[2Jforged");
    try {
        (void)crafted.Get();
        FAIL("expected the binding to refuse");
    } catch (const std::exception& error) {
        const std::string message = error.what();
        CHECK(message.find('\n') == std::string::npos);
        CHECK(message.find('\x1b') == std::string::npos);
        CHECK(message.find("\\x1b") != std::string::npos);
    }

    WriteStore(store, R"({"emb": {"value": ""}})");
    CHECK_THROWS_WITH(handle.Get(), ContainsSubstring("must not be empty"));

    WriteStore(store, "{not json");
    CHECK_THROWS_WITH(handle.Get(), ContainsSubstring("invalid JSON"));
}

TEST_CASE("Bind: secret:<plugin>:NAME is refused, naming secret:NAME", "[secrets]") {
    // The form once named a plugin's secret source. With none, a reference
    // in that shape could only ever fail at use; it fails at bind, saying
    // what to write instead. Nothing but the reference itself is quoted.
    const SecretResolver resolver(std::filesystem::path("/nonexistent/secrets.json"));
    CHECK_THROWS_WITH(resolver.Bind("secret:plug:k", "https://bound.example/x"),
                      ContainsSubstring("expected secret:NAME"));
    CHECK_THROWS_WITH(resolver.Bind("secret::k", "https://bound.example/x"),
                      ContainsSubstring("expected secret:NAME"));
    CHECK_THROWS_WITH(resolver.Bind("secret:", "https://bound.example/x"),
                      ContainsSubstring("names no secret"));
    // The bare namespace is the operator's store.
    CHECK_THROWS_WITH(resolver.Bind("secret:k", "https://bound.example/").Get(),
                      ContainsSubstring("/secret set k"));
}

TEST_CASE("SecretHandle: two unconfigured handles are equal, whatever their identity",
          "[secrets][regression]") {
    // An empty getter kept its identity, so it differed from a default
    // handle although both mean "no credential".
    using minimal::common::SecretHandle;
    CHECK(SecretHandle("env:X", "env X", {}) == SecretHandle{});
    CHECK_FALSE(SecretHandle::Literal("a") == SecretHandle{});
    CHECK_FALSE(SecretHandle::Literal("a") == SecretHandle::Literal("b"));
    CHECK(SecretHandle::Literal("a") == SecretHandle::Literal("a"));
}
