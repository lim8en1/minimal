// The SDK's template module (minimal/common/template.hpp): compile once,
// render against JSON, and what a template cannot do -- read a file, grow
// without bound, or re-evaluate a value.

#include <catch2/catch_test_macros.hpp>
#include <catch2/matchers/catch_matchers_string.hpp>
#include <nlohmann/json.hpp>

#include <fstream>
#include <string>
#include <thread>
#include <vector>

#include "minimal/common/template.hpp"
#include "minimal/testing/temp_dir.hpp"

using minimal::common::Template;
using minimal::common::TemplateError;

namespace {

// The error `fn` throws; fails the test when it throws none.
template <typename Fn>
TemplateError ErrorOf(Fn&& fn) {
    try {
        fn();
    } catch (const TemplateError& error) {
        return error;
    }
    FAIL("no TemplateError thrown");
    return TemplateError("", 0, 0);
}

nlohmann::json Strings(std::vector<std::string> items) { return nlohmann::json(std::move(items)); }

}  // namespace

TEST_CASE("template: renders values, conditions and loops against JSON", "[template]") {
    const Template tmpl = Template::Compile(
        "# {{ title }}\n"
        "{% if note != \"\" %}note: {{ note }}\n{% endif %}"
        "{% for item in items %}- {{ item }}{% if not loop.is_last %}\n{% endif %}{% endfor %}\n"
        "{{ length(items) }} items, {{ join(items, \", \") }}; n={{ n }} o={{ o }}");
    nlohmann::json data = nlohmann::json::object();
    data["title"] = "Report";
    data["note"] = "";
    data["items"] = Strings({"a", "b"});
    data["n"] = 3;
    data["o"] = nlohmann::json{{"k", "v"}, {"x", 1}};
    CHECK(tmpl.Render(data) == "# Report\n- a\n- b\n2 items, a, b; n=3 o={\"k\":\"v\",\"x\":1}");
    // Compiled once, rendered any number of times.
    data["note"] = "hi";
    data["items"] = nlohmann::json::array();
    CHECK(tmpl.Render(data) == "# Report\nnote: hi\n\n0 items, ; n=3 o={\"k\":\"v\",\"x\":1}");
    CHECK(tmpl.source().starts_with("# {{ title }}"));
}

TEST_CASE("template: a line starting ## is text, not a statement", "[template]") {
    // inja's default line statements would make a Markdown heading one.
    CHECK(Template::Compile("## Heading\n{{ x }}\n").Render({{"x", "body"}}) ==
          "## Heading\nbody\n");
}

TEST_CASE("template: whitespace control strips beside a tag", "[template]") {
    const Template tmpl = Template::Compile("{% if a -%}\nA\n{% endif -%}\nB");
    CHECK(tmpl.Render({{"a", true}}) == "A\nB");
    CHECK(tmpl.Render({{"a", false}}) == "B");
}

TEST_CASE("template: a syntax error names its line and column", "[template]") {
    const TemplateError error =
        ErrorOf([] { (void)Template::Compile("line one\nline {{ two three }}\n"); });
    CHECK(error.line() == 2);
    CHECK(error.column() > 0);
    CHECK_THAT(error.what(), Catch::Matchers::StartsWith("2:"));

    const TemplateError unclosed =
        ErrorOf([] { (void)Template::Compile("{% if x %}never closed"); });
    CHECK(unclosed.line() == 1);
    CHECK_THAT(unclosed.what(), Catch::Matchers::StartsWith("1:"));
}

TEST_CASE("template: an undefined variable is an error, not an empty string", "[template]") {
    const Template tmpl = Template::Compile("a\n{{ known }} {{ unknown }}");
    const TemplateError error = ErrorOf([&] { (void)tmpl.Render({{"known", "k"}}); });
    CHECK(error.line() == 2);
    CHECK_THAT(error.what(), Catch::Matchers::ContainsSubstring("unknown"));
    // exists() and default() are how a template reads an optional one.
    CHECK(Template::Compile("{% if exists(\"unknown\") %}y{% else %}n{% endif %}/"
                            "{{ default(unknown, \"d\") }}")
              .Render(nlohmann::json::object()) == "n/d");
}

TEST_CASE("template: include and extends are refused: a template reads no file",
          "[template]") {
    // A file that exists, beside the process's working directory and by an
    // absolute path: neither is read.
    minimal::testing::TempDir dir;
    const auto secret = dir.path() / "secret.txt";
    std::ofstream(secret) << "SECRET";
    for (const std::string& source :
         {std::string("{% include \"x\" %}"), "{% include \"" + secret.string() + "\" %}",
          "{% extends \"" + secret.string() + "\" %}"}) {
        CAPTURE(source);
        const TemplateError error = ErrorOf([&] { (void)Template::Compile(source); });
        CHECK_THAT(error.what(), Catch::Matchers::ContainsSubstring("include and extends are "
                                                                   "not supported"));
    }
}

TEST_CASE("template: output past the cap stops the render", "[template]") {
    const Template tmpl = Template::Compile("{% for x in xs %}{{ x }}{% endfor %}");
    const nlohmann::json data{{"xs", Strings(std::vector<std::string>(100, "0123456789"))}};
    CHECK(tmpl.Render(data, 1000).size() == 1000);
    const TemplateError error = ErrorOf([&] { (void)tmpl.Render(data, 999); });
    CHECK_THAT(error.what(), Catch::Matchers::ContainsSubstring("exceeds 999 bytes"));
    // Literal text counts as well as values.
    CHECK_THROWS_AS(Template::Compile(std::string(64, 'x')).Render({}, 10), TemplateError);
    // The default cap is a named policy limit.
    CHECK(minimal::common::kMaxTemplateOutputBytes > 0);
}

TEST_CASE("template: an inserted value is never evaluated again", "[template]") {
    const Template tmpl = Template::Compile("[{{ a }}] [{{ b }}] [{{ c }}]");
    const nlohmann::json data{{"a", "{{ secret }}"},
                              {"b", "{% for x in y %}loop{% endfor %}"},
                              {"c", "{# note #}"},
                              {"secret", "LEAKED"}};
    CHECK(tmpl.Render(data) == "[{{ secret }}] [{% for x in y %}loop{% endfor %}] [{# note #}]");
}

TEST_CASE("template: values are not HTML-escaped, and the empty template renders nothing",
          "[template]") {
    CHECK(Template::Compile("{{ x }}").Render({{"x", "<a & b>"}}) == "<a & b>");
    CHECK(Template().Render({{"x", 1}}).empty());
    CHECK(Template().source().empty());
}

TEST_CASE("template: one compiled template renders from several threads at once",
          "[template]") {
    // Render is const and shares the compiled state; results are checked
    // here, not on the workers.
    const Template tmpl = Template::Compile(
        "{% for x in xs %}{{ loop.index }}={{ upper(x) }}{% if not loop.is_last %},{% endif %}"
        "{% endfor %} #{{ n }}");
    constexpr int kThreads = 8;
    constexpr int kRounds = 200;
    std::vector<std::vector<std::string>> results(kThreads);
    std::vector<std::thread> workers;
    for (int t = 0; t < kThreads; ++t) {
        workers.emplace_back([&tmpl, &results, t] {
            const nlohmann::json data{{"xs", Strings({"a", "b", "c"})}, {"n", t}};
            for (int round = 0; round < kRounds; ++round) results[t].push_back(tmpl.Render(data));
        });
    }
    for (auto& worker : workers) worker.join();
    for (int t = 0; t < kThreads; ++t) {
        const std::string want = "0=A,1=B,2=C #" + std::to_string(t);
        REQUIRE(results[t].size() == kRounds);
        for (const auto& got : results[t]) CHECK(got == want);
    }
}
