// commands-core's dotenv reading for /secret import: every rule, the lines
// that fail a file, and that no error quotes a value. /secret import's own
// use of it is secret_import_test.cpp's.

#include <optional>
#include <string>

#include <catch2/catch_test_macros.hpp>

#include <nlohmann/json.hpp>

#include "../plugins/server/commands-core/dotenv.hpp"

using minimal::commands_core::ParseDotenv;

namespace {

constexpr const char* kSecretValue = "s3cret-DO-NOT-SHOW";

nlohmann::json Parsed(const std::string& text) {
    std::string error;
    const auto parsed = ParseDotenv(text, error);
    INFO(error);
    REQUIRE(parsed.has_value());
    CHECK(error.empty());
    return *parsed;
}

// The error for a file that must fail; checked never to quote the secret.
std::string ErrorOf(const std::string& text) {
    std::string error;
    const auto parsed = ParseDotenv(text, error);
    CHECK_FALSE(parsed.has_value());
    // Not CHECK(error == ...) on failure of this one: Catch would print it.
    CHECK(error.find(kSecretValue) == std::string::npos);
    CHECK(error.find("DO-NOT-SHOW") == std::string::npos);
    return error;
}

}  // namespace

TEST_CASE("dotenv: KEY=VALUE lines into a flat object of strings", "[dotenv]") {
    CHECK(Parsed("A=1\nB_2=two\n_c=\n") ==
          nlohmann::json{{"A", "1"}, {"B_2", "two"}, {"_c", ""}});
    // No final newline, CRLF, a BOM.
    CHECK(Parsed("A=1") == nlohmann::json{{"A", "1"}});
    CHECK(Parsed("A=1\r\nB=2\r\n") == nlohmann::json{{"A", "1"}, {"B", "2"}});
    CHECK(Parsed("\xEF\xBB\xBF" "A=1\n") == nlohmann::json{{"A", "1"}});
    // Blank lines, comments (indented too), indentation.
    CHECK(Parsed("\n# a comment\n  \t\n   # indented\n  A=1\n\n") == nlohmann::json{{"A", "1"}});
    // An empty file is an empty object: no importer will claim it.
    CHECK(Parsed("") == nlohmann::json::object());
    CHECK(Parsed("# only comments\n") == nlohmann::json::object());
}

TEST_CASE("dotenv: export, quotes, escapes and inline comments", "[dotenv]") {
    // export, with one or more blanks; `export` alone is an ordinary key.
    CHECK(Parsed("export A=1\nexport \t B=2\nexport=3\n") ==
          nlohmann::json{{"A", "1"}, {"B", "2"}, {"export", "3"}});
    // Single quotes: literal, escapes and # included.
    CHECK(Parsed(R"(A='x \" \\ \n # y')") == nlohmann::json{{"A", R"(x \" \\ \n # y)"}});
    // Double quotes: \" \\ \n unescaped, any other backslash kept.
    CHECK(Parsed(R"(A="say \"hi\" \\ a\nb \t c # not a comment")") ==
          nlohmann::json{{"A", "say \"hi\" \\ a\nb \\t c # not a comment"}});
    CHECK(Parsed("A=\"\"\nB=''\n") == nlohmann::json{{"A", ""}, {"B", ""}});
    // Whitespace or a comment after the closing quote; blanks before the
    // opening one.
    CHECK(Parsed("A=\"v\"   \nB='w' # note\nC=\"x\"#note\nD=  'y'\n") ==
          nlohmann::json{{"A", "v"}, {"B", "w"}, {"C", "x"}, {"D", "y"}});
    // Unquoted: trailing whitespace trimmed, ` #` starts a comment, `#`
    // inside a value does not.
    CHECK(Parsed("A=v  \t\nB=v # note\nC=a#b\nD= #only a comment\nE=#x\nF=a b\tc\n") ==
          nlohmann::json{{"A", "v"}, {"B", "v"}, {"C", "a#b"}, {"D", ""}, {"E", "#x"},
                         {"F", "a b\tc"}});
    // A quote inside an unquoted value is a character.
    CHECK(Parsed("A=it's\n") == nlohmann::json{{"A", "it's"}});
    // A repeated key: the last one wins.
    CHECK(Parsed("A=1\nA=2\nexport A='3'\n") == nlohmann::json{{"A", "3"}});
    // Values are opaque: '=' and ':' inside are kept.
    CHECK(Parsed("A=user:p=w\n") == nlohmann::json{{"A", "user:p=w"}});
    // UTF-8 beyond ASCII is a value like any other.
    CHECK(Parsed("A=p\xC3\xA4ss\xE2\x82\xAC\n") == nlohmann::json{{"A", "p\xC3\xA4ss\xE2\x82\xAC"}});
}

TEST_CASE("dotenv: a line that is none of these fails the file, naming only the line "
          "and the key",
          "[dotenv]") {
    const std::string secret = kSecretValue;
    // Not KEY=VALUE: the line is not quoted -- it may be a bare key.
    CHECK(ErrorOf(secret) == "line 1 is not KEY=VALUE");
    CHECK(ErrorOf("A=1\n\n" + secret + "\n") == "line 3 is not KEY=VALUE");
    CHECK(ErrorOf("A=1\nB\n") == "line 2 is not KEY=VALUE");
    CHECK(ErrorOf("1A=" + secret) == "line 1 is not KEY=VALUE");
    CHECK(ErrorOf("A-B=" + secret) == "line 1 is not KEY=VALUE");
    CHECK(ErrorOf("A =" + secret) == "line 1 is not KEY=VALUE");
    CHECK(ErrorOf("=" + secret) == "line 1 is not KEY=VALUE");
    CHECK(ErrorOf("export\n") == "line 1 is not KEY=VALUE");
    CHECK(ErrorOf("export " + secret) == "line 1 is not KEY=VALUE");
    CHECK(ErrorOf("{\"key\": \"" + secret + "\"}") == "line 1 is not KEY=VALUE");
    CHECK(ErrorOf("SEARXNG_USER=u\n" + secret + "=\xFF") == "line 2 is not KEY=VALUE");
    // Quoting gone wrong: the key, never the value.
    CHECK(ErrorOf("A=1\nPASS=\"" + secret + "\n") == "line 2 (PASS): the double quote is not closed");
    CHECK(ErrorOf("PASS='" + secret) == "line 1 (PASS): the single quote is not closed");
    CHECK(ErrorOf("PASS=\"" + secret + "\\\"") == "line 1 (PASS): the double quote is not closed");
    CHECK(ErrorOf("PASS=\"a\"" + secret) == "line 1 (PASS): text follows the closing quote");
    CHECK(ErrorOf("PASS='a' " + secret) == "line 1 (PASS): text follows the closing quote");
    // Not UTF-8: it could not be stored as a JSON string.
    CHECK(ErrorOf("PASS=" + secret + "\xFF\n") == "line 1 (PASS): the value is not UTF-8");
    // A repeated key whose last value is bad fails, though an earlier one was fine.
    CHECK(ErrorOf("PASS=ok\nPASS=\"" + secret + "\n") ==
          "line 2 (PASS): the double quote is not closed");
    // A key is ASCII: a high byte does not start or continue one, whatever
    // the locale.
    CHECK(ErrorOf("\xC3\xA4=" + secret) == "line 1 is not KEY=VALUE");
    CHECK(ErrorOf("A\xC3\xA4=" + secret) == "line 1 is not KEY=VALUE");
    // A BOM is tolerated only where a file starts.
    CHECK(ErrorOf("A=1\n\xEF\xBB\xBF" "PASS=" + secret) == "line 2 is not KEY=VALUE");
    // CR-only line endings would fold the lines after into one value.
    CHECK(ErrorOf("A=1\rPASS=" + secret + "\r") ==
          "line 1 holds a carriage return that is not a CRLF line ending");
    CHECK(ErrorOf("A=1\r\nPASS='" + secret + "\rB'\r\n") ==
          "line 2 holds a carriage return that is not a CRLF line ending");
    // A lone CR ending the file is no CRLF either.
    CHECK(ErrorOf("A=1\nB=2\r") == "line 2 holds a carriage return that is not a CRLF line ending");
}
