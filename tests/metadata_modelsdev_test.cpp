// metadata-modelsdev: models.dev's catalog as core's metadata catalog -- the
// translation into the neutral answer, the lookup's table choice and
// matching, and the lazy download, stored copy and background refresh. No
// test touches the network: the download is a canned fixture
// (tests/data/metadata_modelsdev/api.json, a few models in models.dev's
// shape), and the live check below is opt-in.

#include <catch2/catch_test_macros.hpp>
#include <catch2/matchers/catch_matchers_string.hpp>

#include <atomic>
#include <chrono>
#include <cstdint>
#include <cstdlib>
#include <fstream>
#include <functional>
#include <limits>
#include <memory>
#include <optional>
#include <sstream>
#include <stdexcept>
#include <string>
#include <string_view>
#include <thread>
#include <utility>
#include <vector>

#include <nlohmann/json.hpp>

#include "log_capture.hpp"
#include "minimal/lifetime/pending_tasks.hpp"
#include "minimal/llm/json_policy.hpp"
#include "minimal/llm/metadata_catalog.hpp"
#include "minimal/net/body_pipe.hpp"
#include "minimal/testing/temp_dir.hpp"

// The plugin's own sources are compiled into the test binary; its headers
// are reached by path, like cost-tracker's.
#include "../plugins/server/metadata-modelsdev/modelsdev_catalog.hpp"
#include "../plugins/server/metadata-modelsdev/modelsdev_index.hpp"
#include "../plugins/server/metadata-modelsdev/modelsdev_settings.hpp"

using namespace minimal;
using namespace minimal::metadata_modelsdev;
using Catch::Matchers::ContainsSubstring;
using nlohmann::json;

namespace {

std::string FixtureText() {
    const auto path = std::filesystem::path(MINIMAL_TESTS_DATA_DIR) / "metadata_modelsdev" / "api.json";
    std::ifstream in(path);
    REQUIRE(in.good());
    std::stringstream text;
    text << in.rdbuf();
    return text.str();
}

const ModelsDevIndex& Fixture() {
    static const ModelsDevIndex index = ModelsDevIndex::ParseModelsDev(FixtureText());
    return index;
}

llm::MetadataQuery Query(std::string model, std::string base_url = "", std::string pin = "") {
    llm::MetadataQuery query;
    query.model_id = std::move(model);
    query.base_url = std::move(base_url);
    query.backend = "openai";
    query.provider_name = "p";
    query.metadata_provider = std::move(pin);
    return query;
}

LookupResult Find(const std::string& model, llm::MetadataMatch match = llm::MetadataMatch::Full,
                  const std::string& base_url = "", const std::string& pin = "") {
    return Fixture().Lookup(Query(model, base_url, pin), match);
}

using Efforts = std::vector<std::string>;

// Generous: CI machines are slow, and a background download is a thread
// that has to be scheduled.
constexpr auto kWait = std::chrono::seconds(30);

template <typename Predicate>
bool Eventually(Predicate predicate) {
    const auto deadline = std::chrono::steady_clock::now() + kWait;
    while (std::chrono::steady_clock::now() < deadline) {
        if (predicate()) return true;
        std::this_thread::sleep_for(std::chrono::milliseconds(5));
    }
    return predicate();
}

}  // namespace

// --- translation --------------------------------------------------------------

TEST_CASE("models.dev: limits and the effort ladder become the neutral answer",
          "[metadata_modelsdev]") {
    const auto sonnet = Find("claude-sonnet-5");
    REQUIRE(sonnet.answer.has_value());
    CHECK(sonnet.answer->context_window_tokens == 1000000);
    CHECK(sonnet.answer->max_tokens == 128000);
    // The effort entry's values, in order; the toggle beside it is no rung.
    CHECK(sonnet.answer->efforts == Efforts{"low", "medium", "high", "xhigh", "max"});

    // A token budget is no ladder either: the window and cap still answer.
    const auto haiku = Find("claude-haiku-4-5");
    REQUIRE(haiku.answer.has_value());
    CHECK(haiku.answer->context_window_tokens == 200000);
    CHECK(haiku.answer->efforts.empty());

    // A rung listed twice is one rung.
    const auto gpt = Find("gpt-5.5");
    REQUIRE(gpt.answer.has_value());
    CHECK(gpt.answer->efforts == Efforts{"none", "low", "medium", "high", "xhigh"});
    CHECK(gpt.answer->max_tokens == 128000);
}

TEST_CASE("models.dev: a malformed record or table is skipped, never guessed from",
          "[metadata_modelsdev][invariant]") {
    // A negative window and a fractional cap say nothing; a record that is
    // not an object and a table that is a string are skipped whole.
    CHECK_FALSE(Find("broken").answer.has_value());
    CHECK_FALSE(Find("not-a-record").answer.has_value());
    CHECK(ModelsDevIndex::FromModelsDev(json::array()).ModelCount() == 0);
    CHECK(ModelsDevIndex::FromModelsDev(json::parse(R"({"t": {"models": {"m": {
              "limit": {"context": "big"},
              "reasoning_options": [{"type": "effort", "values": "high"}]}}}})"))
              .ModelCount() == 0);
    CHECK(Fixture().ModelCount() == 11);
    CHECK(Fixture().TableCount() == 7);
}

// --- which table answers ------------------------------------------------------

TEST_CASE("models.dev: a resold copy counts as the model it copies", "[metadata_modelsdev]") {
    // gpt-4o is in openai's table and, as a copy with its own cap, in
    // azure's: the copy names its original, so the unpinned lookup has one
    // model to answer for, with the original's numbers.
    const auto gpt = Find("gpt-4o");
    REQUIRE(gpt.answer.has_value());
    CHECK(gpt.answer->max_tokens == 16384);
    CHECK(gpt.note.empty());
}

TEST_CASE("models.dev: different models under one id answer nothing, with a note",
          "[metadata_modelsdev]") {
    const auto shared = Find("shared-model");
    CHECK_FALSE(shared.answer.has_value());
    CHECK_THAT(shared.note, ContainsSubstring("example-a/shared-model"));
    CHECK_THAT(shared.note, ContainsSubstring("example-b/shared-model"));
    CHECK_THAT(shared.note, ContainsSubstring("metadata_provider"));
    CHECK_THAT(shared.note, !ContainsSubstring("metadata_match"));  // already exact
}

TEST_CASE("models.dev: the pin reads one table; an unknown pin answers nothing",
          "[metadata_modelsdev]") {
    const auto azure = Find("gpt-4o", llm::MetadataMatch::Full, "", "azure");
    REQUIRE(azure.answer.has_value());
    CHECK(azure.answer->max_tokens == 4096);  // the platform's own cap, as pinned
    const auto shared = Find("shared-model", llm::MetadataMatch::Full, "", "example-b");
    REQUIRE(shared.answer.has_value());
    CHECK(shared.answer->context_window_tokens == 65536);
    // Pinned to a table without the model: nothing, and no other table asked.
    CHECK_FALSE(Find("claude-sonnet-5", llm::MetadataMatch::Full, "", "openai").answer);

    const auto unknown = Find("gpt-4o", llm::MetadataMatch::Full, "", "no-such-table");
    CHECK_FALSE(unknown.answer.has_value());
    CHECK_THAT(unknown.note, ContainsSubstring("no-such-table"));
}

TEST_CASE("models.dev: the entry's url picks the platform's own table",
          "[metadata_modelsdev]") {
    // OpenRouter's numbers for the model, not Anthropic's: the cap and the
    // ladder are what the platform serves.
    const auto routed = Find("anthropic/claude-sonnet-5", llm::MetadataMatch::Full,
                             "https://OpenRouter.ai/api/v1/");
    REQUIRE(routed.answer.has_value());
    CHECK(routed.answer->max_tokens == 64000);
    CHECK(routed.answer->efforts == Efforts{"none", "low", "high"});
    // Its original named in a table models.dev lacks: the record itself.
    const auto glm = Find("z-ai/glm-5.3-flash", llm::MetadataMatch::Full,
                          "https://openrouter.ai/api/v1");
    REQUIRE(glm.answer.has_value());
    CHECK(glm.answer->efforts == Efforts{"max", "high", "low"});

    // Two tables on one host: the path decides.
    const auto b = Find("shared-model", llm::MetadataMatch::Full, "https://api.example.com/b/v1");
    REQUIRE(b.answer.has_value());
    CHECK(b.answer->context_window_tokens == 65536);
    // The scheme's own default port is the same origin; the other scheme's
    // is not (it used to be stripped too), so no table is the url's and the
    // two records disagree.
    const auto default_port =
        Find("shared-model", llm::MetadataMatch::Full, "https://api.example.com:443/b/v1");
    REQUIRE(default_port.answer.has_value());
    CHECK(default_port.answer->context_window_tokens == 65536);
    CHECK_FALSE(
        Find("shared-model", llm::MetadataMatch::Full, "https://api.example.com:80/b/v1").answer);

    // The url's table without the model: every table is asked.
    const auto elsewhere =
        Find("claude-sonnet-5", llm::MetadataMatch::Full, "https://openrouter.ai/api/v1");
    REQUIRE(elsewhere.answer.has_value());
    CHECK(elsewhere.answer->max_tokens == 128000);
}

// --- matching -------------------------------------------------------------------

TEST_CASE("models.dev: substring matching catches dated and prefixed ids",
          "[metadata_modelsdev]") {
    CHECK_FALSE(Find("claude-sonnet-4-5").answer.has_value());  // full: no such id
    const auto dated = Find("claude-sonnet-4-5", llm::MetadataMatch::Substring);
    REQUIRE(dated.answer.has_value());
    CHECK(dated.answer->context_window_tokens == 200000);

    const auto prefixed = Find("openai/gpt-5.5", llm::MetadataMatch::Substring);
    REQUIRE(prefixed.answer.has_value());
    CHECK(prefixed.answer->context_window_tokens == 400000);

    // An exact id outranks every containment match (gpt-4o-mini contains
    // gpt-4o).
    const auto exact = Find("gpt-4o", llm::MetadataMatch::Substring);
    REQUIRE(exact.answer.has_value());
    CHECK(exact.answer->max_tokens == 16384);

    // Several different models contain it: nothing, with a note.
    const auto ambiguous = Find("gpt-4", llm::MetadataMatch::Substring);
    CHECK_FALSE(ambiguous.answer.has_value());
    CHECK_THAT(ambiguous.note, ContainsSubstring("several different"));
    CHECK_THAT(ambiguous.note, ContainsSubstring("metadata_match"));
    // Pinned already, only exact matching is left to suggest.
    const auto pinned = Find("gpt-4", llm::MetadataMatch::Substring, "", "openai");
    CHECK_FALSE(pinned.answer.has_value());
    CHECK_THAT(pinned.note, ContainsSubstring("metadata_match"));
    CHECK_THAT(pinned.note, !ContainsSubstring("metadata_provider"));
}

// --- the stored form ------------------------------------------------------------

TEST_CASE("models.dev: a name of unencodable code points is noted as U+FFFD, bounded",
          "[metadata_modelsdev]") {
    // Regression: an encoded surrogate decodes to a code point AppendUtf8
    // refuses, so nothing was appended and the size bound never came.
    std::string pin;
    for (int i = 0; i < 4096; ++i) pin.append("\xED\xA0\x80");
    const auto noted = Fixture().Lookup(Query("m", "", pin), llm::MetadataMatch::Full);
    REQUIRE_FALSE(noted.answer.has_value());
    CHECK_THAT(noted.note, ContainsSubstring("\xEF\xBF\xBD"));
    CHECK(noted.note.size() < 2 * kMaxNotedNameBytes + 256);
}

TEST_CASE("models.dev: a note names remote ids bounded and without control characters",
          "[metadata_modelsdev]") {
    // Two tables disagree on one id; each candidate's name is the document's,
    // and the queried id a listing's -- remote too (review SP m61).
    const std::string long_id(4096, 'x');
    // Appended to, not concatenated: GCC 13 at -O2 reads a concatenated
    // temporary's buffer copy as out of bounds (-Warray-bounds).
    std::string queried = long_id;
    queried.append("\x1b[2J");
    json doc = json::object();
    doc["t\x1b[31m"]["models"][queried] = json{{"id", queried}, {"limit", {{"context", 1}}}};
    doc["u\u0085"]["models"][queried] = json{{"id", queried}, {"limit", {{"context", 2}}}};
    const auto index = ModelsDevIndex::FromModelsDev(doc);
    auto query = Query(queried);
    query.provider_name = "p\x1b[31m";
    const auto ambiguous = index.Lookup(query, llm::MetadataMatch::Full);
    REQUIRE_FALSE(ambiguous.answer.has_value());
    CHECK_THAT(ambiguous.note, ContainsSubstring("several different"));
    CHECK(ambiguous.note.find('\x1b') == std::string::npos);
    CHECK(ambiguous.note.find("\u0085") == std::string::npos);
    // Three names of at most kMaxNotedNameBytes each: the query's and two.
    CHECK(ambiguous.note.size() < 3 * kMaxNotedNameBytes + 512);

    // A pin models.dev does not have names the operator's provider and pin
    // the same way.
    auto pinned = Query("m");
    pinned.provider_name = "local\x1b[31m";
    pinned.metadata_provider = "nowhere\x07";
    const auto unknown = index.Lookup(pinned, llm::MetadataMatch::Full);
    CHECK_THAT(unknown.note, ContainsSubstring("does not have"));
    CHECK(unknown.note.find('\x1b') == std::string::npos);
    CHECK(unknown.note.find('\x07') == std::string::npos);
}

TEST_CASE("models.dev: the stored copy answers exactly as the download did",
          "[metadata_modelsdev]") {
    json header;
    const auto restored =
        ModelsDevIndex::ParseStored(Fixture().ToStored(json{{"fetched_at", 7}}), header);
    CHECK(restored == Fixture());
    CHECK(header.at("fetched_at") == 7);
    CHECK(restored.ModelCount() == Fixture().ModelCount());
    CHECK(restored.TableCount() == Fixture().TableCount());
    for (const auto& [model, base_url] : std::vector<std::pair<std::string, std::string>>{
             {"claude-sonnet-5", ""},
             {"gpt-4o", ""},
             {"gpt-5.5", ""},
             {"anthropic/claude-sonnet-5", "https://openrouter.ai/api/v1"},
             {"shared-model", "https://api.example.com/a/v1"}}) {
        CAPTURE(model);
        const auto query = Query(model, base_url);
        const auto before = Fixture().Lookup(query, llm::MetadataMatch::Full);
        const auto after = restored.Lookup(query, llm::MetadataMatch::Full);
        REQUIRE(before.answer.has_value());
        REQUIRE(after.answer.has_value());
        CHECK(after.answer->context_window_tokens == before.answer->context_window_tokens);
        CHECK(after.answer->max_tokens == before.answer->max_tokens);
        CHECK(after.answer->efforts == before.answer->efforts);
    }
    CHECK_THROWS(ModelsDevIndex::FromStored(json::parse(R"({"format": 0, "tables": {}})")));
    CHECK_THROWS(ModelsDevIndex::FromStored(json::array()));
    // A damaged table is named as a note names one: it reaches the log.
    json bad_table = {{"format", 1}, {"tables", json::object()}};
    std::string bad_name = "t\x1b[2J";
    bad_name.append(4096, 'x');
    bad_table["tables"][bad_name] = 3;
    try {
        (void)ModelsDevIndex::FromStored(bad_table);
        FAIL("a table that is not an object is refused");
    } catch (const std::runtime_error& error) {
        const std::string what = error.what();
        CHECK(what.find('\x1b') == std::string::npos);
        CHECK(what.size() < kMaxNotedNameBytes + 64);
    }

    // Read back under the download's rules: an empty record is dropped, a
    // repeated rung is one, a canonical id without its table is ignored.
    const auto damaged = ModelsDevIndex::FromStored(json::parse(R"({"format": 1, "tables": {
        "t": {"api": "", "models": {
            "empty": {},
            "m": {"context": 100, "efforts": ["low", "low", "", 3], "canonical": "no-slash"}}}}})"));
    CHECK(damaged.ModelCount() == 1);
    const auto m = damaged.Lookup(Query("m"), llm::MetadataMatch::Full);
    REQUIRE(m.answer.has_value());
    CHECK(m.answer->efforts == Efforts{"low"});
}

// --- streamed parse: the same index as the whole document's DOM -------------------

namespace {

// What a parse came to: the index, or the exception's message.
struct Outcome {
    std::optional<ModelsDevIndex> index;
    std::string error;
    json header;  // ParseStored's, its tables taken out
};

template <typename Parse>
Outcome OutcomeOf(Parse parse) {
    Outcome outcome;
    try {
        outcome.index = parse(outcome.header);
    } catch (const std::exception& error) {
        outcome.error = error.what();
    }
    return outcome;
}

// ParseModelsDev over `text` read as a download arrives: through a pipe, in
// `piece`-byte chunks.
ModelsDevIndex ParsedThroughPipe(std::string_view text, std::size_t piece) {
    ModelsDevIndex index;
    net::BodyPipe pipe([&index](net::BodyPipe::Iterator first, net::BodyPipe::Iterator last) {
        index = ModelsDevIndex::ParseModelsDev(first, last);
    });
    for (std::size_t at = 0; at < text.size(); at += piece) pipe.Feed(text.substr(at, piece));
    pipe.Finish();
    return index;
}

void CheckSameDownload(const std::string& text) {
    CAPTURE(text);
    const auto dom =
        OutcomeOf([&](json&) { return ModelsDevIndex::FromModelsDev(json::parse(text)); });
    const auto streamed = OutcomeOf([&](json&) { return ModelsDevIndex::ParseModelsDev(text); });
    CHECK(streamed.error == dom.error);
    CHECK(streamed.index == dom.index);
    // Chunks that end inside tokens and UTF-8 sequences; a byte at a time
    // where the text is short enough for it.
    std::vector<std::size_t> pieces = {7, 4096};
    if (text.size() < 4096) pieces.push_back(1);
    for (const std::size_t piece : pieces) {
        CAPTURE(piece);
        const auto piped = OutcomeOf([&](json&) { return ParsedThroughPipe(text, piece); });
        CHECK(piped.error == dom.error);
        CHECK(piped.index == dom.index);
    }
}

void CheckSameStored(const std::string& text) {
    CAPTURE(text);
    auto dom = OutcomeOf([&](json& header) {
        header = json::parse(text);
        return ModelsDevIndex::FromStored(header);
    });
    const auto streamed =
        OutcomeOf([&](json& header) { return ModelsDevIndex::ParseStored(text, header); });
    CHECK(streamed.error == dom.error);
    CHECK(streamed.index == dom.index);
    // Read back, the header is the document without its tables.
    if (dom.index) {
        dom.header.erase("tables");
        CHECK(streamed.header == dom.header);
    }
}

// `prefix` and `n`, appended: GCC 13 at -O2 reads a concatenated temporary's
// buffer copy as out of bounds (-Warray-bounds).
std::string Named(const char* prefix, int n, const char* suffix = "") {
    std::string out = prefix;
    out += std::to_string(n);
    out += suffix;
    return out;
}

// A models.dev-shaped document of `tables` tables of `models` records each,
// every record carrying the members a translation skips as well as the ones
// it reads.
std::string SyntheticCatalog(int tables, int models) {
    json document = json::object();
    for (int t = 0; t < tables; ++t) {
        const std::string name = Named("provider-", t);
        json table = {{"id", name}, {"name", "Provider"}, {"npm", "@ai-sdk/x"},
                      {"env", {"KEY_A", "KEY_B"}}, {"doc", "https://example.com/docs"}};
        if (t % 3 != 0) table["api"] = Named("https://api", t, ".example.com/v1");
        json records = json::object();
        for (int m = 0; m < models; ++m) {
            std::string id = Named("family-", m % 17);
            id += Named("/model-", m);
            json record = {{"id", id}, {"name", Named("Model ", m)},
                           {"family", "family"}, {"attachment", m % 2 == 0},
                           {"reasoning", true}, {"tool_call", true}, {"temperature", true},
                           {"knowledge", "2026-01"}, {"release_date", "2026-02-03"},
                           {"last_updated", "2026-04-05"},
                           {"modalities", {{"input", {"text", "image"}}, {"output", {"text"}}}},
                           {"open_weights", false},
                           {"cost", {{"input", 1.25}, {"output", 10}, {"cache_read", 0.125}}},
                           {"limit", {{"context", 1000 * (m + 1)}, {"output", 100 * (m + 1)}}}};
            if (m % 4 == 0) {
                record["reasoning_options"] = json::array(
                    {{{"type", "toggle"}},
                     {{"type", "effort"}, {"values", {"low", "medium", "high"}}}});
            }
            if (m % 5 == 0) record["canonical_model_id"] = std::string("provider-0/").append(id);
            if (m % 7 == 0) record["limit"]["context"] = -1;
            records[id] = std::move(record);
        }
        table["models"] = std::move(records);
        document[name] = std::move(table);
    }
    return document.dump();
}

}  // namespace

TEST_CASE("models.dev: the streamed download parse builds the DOM parse's index",
          "[metadata_modelsdev][invariant]") {
    CheckSameDownload(FixtureText());
    CheckSameDownload(SyntheticCatalog(12, 40));
    for (const char* text : {
             // Not a catalog at all, and not JSON.
             "[]", "5", "null", "{}", R"([{"t": {"models": {"m": {"limit": {"context": 1}}}}}])",
             "", "{", R"({"t": {"models": {"m": {"limit": {"context": 1}}}})",
             R"({"t": 1,})", R"({"a": {}} x)", "{\"t\": \"\xff\"}",
             // Tables and records of the wrong shape.
             R"({"t": 5, "u": [1, {"models": {}}], "v": {"models": 5}, "w": {"api": 7}})",
             R"({"t": {"api": {"x": {"y": 1}}, "models": {"m": 5, "n": [], "o": {"limit": 5},
                  "p": {"limit": [{"context": 1}]}, "q": {"limit": {"context": "big", "output": 1.5}},
                  "r": {"limit": {"context": 1}, "id": {"a": "b"}, "canonical_model_id": 3}}}})",
             // Limits at and past their types' bounds.
             R"({"t": {"models": {"a": {"limit": {"context": 0, "output": 0}},
                  "b": {"limit": {"context": 18446744073709551615, "output": 2147483648}},
                  "c": {"limit": {"context": 9223372036854775807, "output": 2147483647}},
                  "d": {"limit": {"context": -5, "output": true}}}}})",
             // The effort ladder, its rungs and its look-alikes.
             R"({"t": {"models": {
                  "a": {"reasoning_options": {"type": "effort", "values": ["low"]}},
                  "b": {"reasoning_options": [[{"type": "effort", "values": ["low"]}],
                        {"type": "effort", "values": "high"},
                        {"type": "effort", "values": ["low", {"x": "y"}, ["z"], "", "low", "max"]},
                        {"type": ["effort"], "values": ["mid"]},
                        {"values": ["none"], "type": "effort"},
                        {"type": "effort", "values": ["repeated"], "type": "toggle"}]}}}})",
             // A name given twice is the second, whatever either is.
             R"({"t": {"models": {"a": {"limit": {"context": 1}}}},
                 "t": {"models": {"b": {"limit": {"context": 2}}}}})",
             R"({"t": {"models": {"a": {"limit": {"context": 1}}}}, "t": 3})",
             R"({"t": 3, "t": {"models": {"a": {"limit": {"context": 1}}}}})",
             R"({"t": {"models": {"a": {"limit": {"context": 1}}},
                       "models": {"b": {"limit": {"context": 2}}}}})",
             R"({"t": {"models": {"a": {"limit": {"context": 1}, "limit": {"output": 2}}}}})",
             // Two keys with one id: the later key, in name order, holds it.
             R"({"t": {"models": {"b": {"id": "x", "limit": {"context": 1}},
                                  "a": {"id": "x", "limit": {"context": 2}}}}})",
             // Members nested deep under kept and skipped keys alike.
             R"({"t": {"deep": [[[[[{"a": {"b": {"c": [1, {"d": 2}]}}}]]]]],
                 "models": {"m": {"cost": {"x": [[[{"limit": {"context": 9}}]]]},
                   "limit": {"context": 5, "extra": [[[{"context": 7}]]]},
                   "reasoning_options": [{"type": "effort", "values": ["low"],
                     "more": {"values": ["high"]}}]}}}})",
             // Escaped and non-ASCII names.
             R"({"t\u00e9\n": {"api": "https://x/\u00e9",
                 "models": {"m\"\\": {"limit": {"context": 3}}}}})",
         }) {
        CheckSameDownload(text);
    }
}

TEST_CASE("models.dev: text that is not JSON fails to parse as json::parse fails",
          "[metadata_modelsdev]") {
    json header;
    CHECK_THROWS_AS(ModelsDevIndex::ParseModelsDev("{\"t\": "), json::parse_error);
    CHECK_THROWS_AS(ModelsDevIndex::ParseStored("{\"format\": 1,", header), json::parse_error);
}

TEST_CASE("models.dev: a download nested past the depth limit is refused as it opens",
          "[metadata_modelsdev]") {
    // Read as it arrives, there is no text to measure first: the parse
    // refuses the level past the limit.
    const auto nested = [](std::size_t levels) {
        std::string text = "{\"t\": {\"x\": ";
        text.append(levels - 2, '[');
        text.append(levels - 2, ']');
        text.append("}}");
        return text;
    };
    CHECK_NOTHROW(ModelsDevIndex::ParseModelsDev(nested(llm::kMaxJsonDepth)));
    CHECK_THROWS_WITH(ModelsDevIndex::ParseModelsDev(nested(llm::kMaxJsonDepth + 1)),
                      "nested too deeply");
    CHECK_THROWS_WITH(ParsedThroughPipe(nested(llm::kMaxJsonDepth + 1), 7), "nested too deeply");
}

TEST_CASE("models.dev: the streamed stored-copy parse reads what the DOM parse read",
          "[metadata_modelsdev][invariant]") {
    CheckSameStored(Fixture().ToStored(json{{"fetched_at", 7}, {"etag", "\"e\""}}));
    CheckSameStored(
        ModelsDevIndex::ParseModelsDev(SyntheticCatalog(12, 40)).ToStored(json::object()));
    for (const char* text : {
             "[]", "5", "{}", "{", R"({"format": 1, "tables": {})", R"({"format": 1, "tables": {}} x)",
             // The header: this version, and a tables object, wherever it is.
             R"({"format": 0, "tables": {}})", R"({"format": "1", "tables": {}})",
             R"({"tables": {}})", R"({"format": 1})", R"({"format": 1, "tables": []})",
             R"({"format": 1, "tables": [{"t": {"api": "", "models": {}}}]})",
             R"({"tables": {"t": {"models": {"m": {"context": 1}}}}, "format": 1, "fetched_at": 3})",
             R"({"format": 2, "tables": {"t": 5}})",
             // A damaged table refuses the copy: the first by name.
             R"({"format": 1, "tables": {"a": {"models": {"m": {"context": 1}}}, "b": 5}})",
             R"({"format": 1, "tables": {"b": {"api": ""}, "a": [1]}})",
             R"({"format": 1, "tables": {"b": 5, "a": {"api": ""}}})",
             R"({"format": 1, "tables": {"b": {"models": 5}, "c": null, "a": {"models": {}}}})",
             // A name given twice is the second.
             R"({"format": 1, "tables": {"a": 5, "a": {"models": {"m": {"context": 1}}}}})",
             R"({"format": 1, "tables": {"a": {"models": {"m": {"context": 1}}}, "a": 5}})",
             R"({"format": 1, "tables": {"a": {"models": {"m": {"context": 1}}}},
                 "tables": {"b": {"models": {"n": {"output": 2}}}}})",
             R"({"format": 1, "tables": {"a": 5}, "tables": {"b": {"models": {}}}})",
             R"({"format": 1, "tables": {"a": {"models": {"m": {"context": 1}}}}, "tables": 5})",
             // Records under the download's rules, with members of every shape.
             R"({"format": 1, "fetched_at": {"x": [1]}, "etag": [{"a": {}}], "tables": {"t": {
                 "api": {"x": 1}, "extra": {"models": 5}, "models": {
                 "": {"context": 1}, "e": {}, "f": 3,
                 "m": {"context": 100, "output": -1, "efforts": ["low", "low", "", 3],
                       "canonical": "no-slash", "deep": [[[{"context": 1}]]]},
                 "n": {"output": 2147483648, "efforts": "high", "canonical": "a/b"}}}}})",
         }) {
        CheckSameStored(text);
    }
}

TEST_CASE("models.dev: the stored text is the header's members and the tables, valid JSON",
          "[metadata_modelsdev]") {
    // A name that is not UTF-8 is replaced, as a dump replaces it, never a
    // text the next run cannot read.
    json document = json::object();
    document["t\xff"]["models"]["m\xfe"] = json{{"limit", {{"context", 1}}}};
    const auto index = ModelsDevIndex::FromModelsDev(document);
    const std::string text =
        index.ToStored(json{{"fetched_at", 5}, {"etag", "e"}, {"tables", "ignored"}});
    const json parsed = json::parse(text);
    // The header's own tables member is not written: one tables member.
    CHECK(text.find("\"tables\"") == text.rfind("\"tables\""));
    CHECK(parsed.at("format") == 1);
    CHECK(parsed.at("fetched_at") == 5);
    CHECK(parsed.at("etag") == "e");
    json header;
    CHECK(ModelsDevIndex::ParseStored(text, header).ModelCount() == 1);
    // And with no header at all.
    CHECK(ModelsDevIndex::ParseStored(index.ToStored(json()), header).ModelCount() == 1);
}

// --- settings -------------------------------------------------------------------

TEST_CASE("models.dev: settings default, bound, and refuse unknown keys",
          "[metadata_modelsdev]") {
    const Settings defaults = ParseSettings(json::object());
    CHECK(defaults.refresh_interval == std::chrono::hours(kDefaultRefreshHours));
    CHECK(defaults.fetch_timeout == kDefaultFetchTimeout);
    const Settings set = ParseSettings(json{{"refresh_hours", 6}, {"fetch_timeout_ms", 5000}});
    CHECK(set.refresh_interval == std::chrono::hours(6));
    CHECK(set.fetch_timeout == std::chrono::milliseconds(5000));
    // Zero would download again at every lookup.
    CHECK_THROWS_WITH(ParseSettings(json{{"refresh_hours", 0}}), ContainsSubstring("refresh_hours"));
    CHECK_THROWS_WITH(ParseSettings(json{{"fetch_timeout_ms", 0}}),
                      ContainsSubstring("fetch_timeout_ms"));
    CHECK_THROWS_WITH(ParseSettings(json{{"url", "x"}}), ContainsSubstring("url: unknown field"));
}

// --- the catalog: lazy download, stored copy, refresh -------------------------

namespace {

// A download that counts itself and hands over `body` in pieces, as a
// transfer does -- or throws, or waits for `release` when one is set.
struct FakeDownload {
    std::atomic<int> calls{0};
    std::atomic<int> finished{0};  // downloads that have returned or thrown
    std::string body = FixtureText();
    std::atomic<bool> fail{false};
    std::atomic<bool>* release = nullptr;

    Fetcher AsFetcher() {
        return [this](const net::HttpValidators& stored, const std::function<bool()>& stop,
                      const net::HttpBodyChunkSink& sink) {
            ++calls;
            {
                std::lock_guard<std::mutex> lock(seen_mtx);
                seen.push_back(stored);
            }
            struct Finish {
                std::atomic<int>& count;
                ~Finish() { ++count; }
            } finish{finished};
            if (release != nullptr) {
                while (!release->load() && !stop()) {
                    std::this_thread::sleep_for(std::chrono::milliseconds(1));
                }
                if (stop()) throw std::runtime_error("aborted by caller");
            }
            if (fail) throw std::runtime_error("Could not resolve host: models.dev");
            Fetched fetched;
            fetched.validators.etag = etag;
            if (!stored.empty() && stored.etag == etag && !etag.empty()) {
                fetched.not_modified = true;
                return fetched;
            }
            // Pieces that split tokens and UTF-8 sequences: the catalog
            // reads the body as it arrives.
            constexpr std::size_t kPiece = 7;
            for (std::size_t at = 0; at < body.size(); at += kPiece) {
                if (!sink(std::string_view(body).substr(at, kPiece))) {
                    throw std::runtime_error("aborted by sink");
                }
            }
            fetched.validators.last_modified = last_modified;
            return fetched;
        };
    }
    // The ETag this "server" sends ("" = none), and the validators each
    // download was asked with. Its Last-Modified rides a full answer only:
    // its 304 names the ETag alone.
    std::string etag;
    std::string last_modified;
    std::mutex seen_mtx;
    std::vector<net::HttpValidators> seen;
};

struct Harness {
    minimal::testing::TempDir dir;
    std::filesystem::path store = dir.path() / kStoreFileName;
    std::atomic<std::int64_t> now{1'000'000};
    Settings settings;

    Clock AsClock() {
        return [this] { return now.load(); };
    }
    std::unique_ptr<ModelsDevCatalog> Make(FakeDownload& download) {
        return std::make_unique<ModelsDevCatalog>(settings, store, download.AsFetcher(),
                                                  AsClock());
    }
    bool Stored() const { return std::filesystem::exists(store); }
    void Store(const std::string& text) const { std::ofstream(store) << text; }
    json StoredJson() const {
        std::ifstream in(store);
        return json::parse(in);
    }
};

std::optional<std::int64_t> WindowOf(const ModelsDevCatalog& catalog, const std::string& model) {
    const auto answer = catalog.Lookup(Query(model), llm::MetadataMatch::Full).answer;
    if (!answer) return std::nullopt;
    return answer->context_window_tokens;
}

bool Unavailable(const ModelsDevCatalog& catalog, const std::string& model) {
    const auto result = catalog.Lookup(Query(model), llm::MetadataMatch::Full);
    return !result.answer && result.unavailable;
}

std::string WithSonnetWindow(std::int64_t window) {
    json doc = json::parse(FixtureText());
    doc["anthropic"]["models"]["claude-sonnet-5"]["limit"]["context"] = window;
    return doc.dump();
}

}  // namespace

TEST_CASE("models.dev catalog: nothing is downloaded until the first lookup, then once",
          "[metadata_modelsdev][catalog]") {
    Harness harness;
    FakeDownload download;
    const auto catalog = harness.Make(download);
    CHECK(download.calls == 0);  // registration-time construction fetches nothing

    CHECK(WindowOf(*catalog, "claude-sonnet-5") == 1000000);
    CHECK(download.calls == 1);
    CHECK(WindowOf(*catalog, "gpt-5.5") == 400000);
    CHECK_FALSE(WindowOf(*catalog, "no-such-model").has_value());
    CHECK_FALSE(Unavailable(*catalog, "no-such-model"));  // a final miss: the data says so
    CHECK(download.calls == 1);
    CHECK(harness.Stored());
}

TEST_CASE("models.dev catalog: concurrent first lookups share one download",
          "[metadata_modelsdev][catalog][concurrency]") {
    Harness harness;
    FakeDownload download;
    const auto catalog = harness.Make(download);
    std::vector<std::thread> lookups;
    std::atomic<int> answered{0};
    for (int i = 0; i < 8; ++i) {
        lookups.emplace_back([&] {
            if (WindowOf(*catalog, "claude-sonnet-5") == 1000000) ++answered;
        });
    }
    for (auto& lookup : lookups) lookup.join();
    CHECK(answered == 8);
    CHECK(download.calls == 1);
}

TEST_CASE("models.dev catalog: a fresh stored copy answers the next run without a download",
          "[metadata_modelsdev][catalog]") {
    Harness harness;
    FakeDownload first;
    REQUIRE(WindowOf(*harness.Make(first), "claude-sonnet-5") == 1000000);

    FakeDownload second;
    harness.now += 3600;  // an hour later: within the day's refresh interval
    const auto catalog = harness.Make(second);
    CHECK(WindowOf(*catalog, "claude-sonnet-5") == 1000000);
    CHECK(second.calls == 0);
}

TEST_CASE("models.dev catalog: a stale copy answers at once and is refreshed behind it",
          "[metadata_modelsdev][catalog]") {
    Harness harness;
    FakeDownload first;
    REQUIRE(WindowOf(*harness.Make(first), "claude-sonnet-5") == 1000000);

    harness.now += 25 * 3600;  // past the 24 h interval
    std::atomic<bool> release{false};
    FakeDownload refresh;
    refresh.body = WithSonnetWindow(2000000);
    refresh.release = &release;
    const auto catalog = harness.Make(refresh);
    // The download is held open: the lookup is answered from the stored
    // copy regardless, and starts exactly one refresh.
    CHECK(WindowOf(*catalog, "claude-sonnet-5") == 1000000);
    REQUIRE(Eventually([&] { return refresh.calls.load() == 1; }));
    CHECK(WindowOf(*catalog, "claude-sonnet-5") == 1000000);
    release = true;
    REQUIRE(Eventually([&] { return WindowOf(*catalog, "claude-sonnet-5") == 2000000; }));
    CHECK(refresh.calls == 1);

    // And it was stored: the next run answers with it, downloading nothing.
    FakeDownload none;
    CHECK(WindowOf(*harness.Make(none), "claude-sonnet-5") == 2000000);
    CHECK(none.calls == 0);
}

TEST_CASE("models.dev catalog: an unchanged catalog is revalidated, not downloaded again",
          "[metadata_modelsdev][catalog]") {
    Harness harness;
    FakeDownload first;
    first.etag = "\"v1\"";
    REQUIRE(WindowOf(*harness.Make(first), "claude-sonnet-5") == 1000000);
    REQUIRE(first.seen.size() == 1);
    CHECK(first.seen.front().empty());  // nothing held: unconditional

    harness.now += 25 * 3600;  // stale
    FakeDownload revalidate;
    revalidate.etag = "\"v1\"";
    revalidate.body = "not json: a 304 is never parsed";
    auto catalog = harness.Make(revalidate);
    CHECK(WindowOf(*catalog, "claude-sonnet-5") == 1000000);
    REQUIRE(Eventually([&] { return revalidate.finished.load() == 1; }));
    {
        std::lock_guard<std::mutex> lock(revalidate.seen_mtx);
        REQUIRE(revalidate.seen.size() == 1);
        CHECK(revalidate.seen.front().etag == "\"v1\"");  // the stored copy's
    }
    CHECK(WindowOf(*catalog, "claude-sonnet-5") == 1000000);
    catalog.reset();  // joins the refresh: its store is done

    // The revalidation restarted the interval: an hour later the next run
    // neither downloads nor revalidates.
    harness.now += 3600;
    FakeDownload none;
    CHECK(WindowOf(*harness.Make(none), "claude-sonnet-5") == 1000000);
    CHECK(none.calls == 0);
}

TEST_CASE("models.dev catalog: a 304 naming one validator keeps the other",
          "[metadata_modelsdev][catalog]") {
    Harness harness;
    FakeDownload first;
    first.etag = "\"v1\"";
    first.last_modified = "Mon, 28 Dec 2026 00:00:00 GMT";
    REQUIRE(WindowOf(*harness.Make(first), "claude-sonnet-5") == 1000000);

    harness.now += 25 * 3600;  // stale
    FakeDownload revalidate;
    revalidate.etag = "\"v1\"";  // its 304 carries no Last-Modified
    auto catalog = harness.Make(revalidate);
    CHECK(WindowOf(*catalog, "claude-sonnet-5") == 1000000);
    REQUIRE(Eventually([&] { return revalidate.finished.load() == 1; }));
    catalog.reset();  // joins the refresh: its store is done
    const json stored = harness.StoredJson();
    CHECK(stored.value("etag", "") == "\"v1\"");
    CHECK(stored.value("last_modified", "") == "Mon, 28 Dec 2026 00:00:00 GMT");
}

TEST_CASE("models.dev catalog: a stored copy past a megabyte survives the next run",
          "[metadata_modelsdev][catalog]") {
    // The real catalog's translated index is ~1.3 MB: past PluginStorage's
    // per-value quota, which once kept it from ever being stored.
    Harness harness;
    json doc = json::parse(FixtureText());
    for (int i = 0; i < 15000; ++i) {
        const std::string id = "bulk-model-" + std::to_string(i) + "-with-a-long-enough-id";
        doc["bulk"]["models"][id] =
            json{{"id", id}, {"limit", {{"context", 128000}, {"output", 8192}}}};
    }
    FakeDownload first;
    first.body = doc.dump();
    REQUIRE(WindowOf(*harness.Make(first), "claude-sonnet-5") == 1000000);
    REQUIRE(harness.Stored());
    CHECK(std::filesystem::file_size(harness.store) > 1024 * 1024);

    FakeDownload none;
    const auto catalog = harness.Make(none);
    CHECK(WindowOf(*catalog, "bulk-model-14999-with-a-long-enough-id") == 128000);
    CHECK(none.calls == 0);
}

TEST_CASE("models.dev catalog: a stored time in the future or a damaged validator never wedges "
          "the refresh",
          "[metadata_modelsdev][catalog]") {
    Harness harness;
    FakeDownload first;
    first.etag = "\"v1\"";
    REQUIRE(WindowOf(*harness.Make(first), "claude-sonnet-5") == 1000000);
    json stored = harness.StoredJson();
    stored["fetched_at"] = harness.now.load() + 365 * 24 * 3600;  // a year ahead
    stored["etag"] = "\"v1\"\r\nX-Injected: 1";  // refused as a request header
    harness.Store(stored.dump());

    FakeDownload refresh;
    refresh.etag = "\"v2\"";
    refresh.body = WithSonnetWindow(2000000);
    const auto catalog = harness.Make(refresh);
    // The copy answers, reads as stale, and is refreshed -- unconditionally.
    CHECK(WindowOf(*catalog, "claude-sonnet-5") == 1000000);
    REQUIRE(Eventually([&] { return WindowOf(*catalog, "claude-sonnet-5") == 2000000; }));
    std::lock_guard<std::mutex> lock(refresh.seen_mtx);
    REQUIRE(refresh.seen.size() == 1);
    CHECK(refresh.seen.front().empty());
}

TEST_CASE("models.dev catalog: a stored time far in the past is stale, not an overflow",
          "[metadata_modelsdev][catalog]") {
    // Regression: now - INT64_MIN overflowed, and the copy could read as
    // fresh and never refresh.
    Harness harness;
    FakeDownload first;
    REQUIRE(WindowOf(*harness.Make(first), "claude-sonnet-5") == 1000000);
    json stored = harness.StoredJson();
    stored["fetched_at"] = std::numeric_limits<std::int64_t>::min() + 1;
    harness.Store(stored.dump());

    FakeDownload refresh;
    refresh.body = WithSonnetWindow(2000000);
    const auto catalog = harness.Make(refresh);
    CHECK(WindowOf(*catalog, "claude-sonnet-5") == 1000000);
    REQUIRE(Eventually([&] { return WindowOf(*catalog, "claude-sonnet-5") == 2000000; }));
}

TEST_CASE("models.dev catalog: offline is no answer, logged once, and not retried per lookup",
          "[metadata_modelsdev][catalog][invariant]") {
    Harness harness;
    FakeDownload download;
    download.fail = true;
    minimal::testing::LogCapture log;
    const auto catalog = harness.Make(download);

    // Not a final miss: the caller must ask again once there is data.
    CHECK(Unavailable(*catalog, "claude-sonnet-5"));
    CHECK(Unavailable(*catalog, "gpt-4o"));
    CHECK(download.calls == 1);  // a listing of many models costs one attempt
    CHECK(log.Count("downloading the models.dev catalog failed") == 1);

    // Past the back-off it tries again -- and says nothing new while it
    // keeps failing.
    harness.now += kRetryAfterFailure.count();
    CHECK_FALSE(WindowOf(*catalog, "claude-sonnet-5").has_value());
    CHECK(download.calls == 2);
    CHECK(log.Count("downloading the models.dev catalog failed") == 1);

    // Back online: answers again.
    download.fail = false;
    harness.now += kRetryAfterFailure.count();
    CHECK(WindowOf(*catalog, "claude-sonnet-5") == 1000000);
    CHECK(download.calls == 3);
}

TEST_CASE("models.dev catalog: a download that does not parse says why, read as it arrives",
          "[metadata_modelsdev][catalog]") {
    // The fake hands its body over in pieces, as a transfer does: the
    // reader's error must still reach the log, and nothing be stored.
    const auto nested = [] {
        std::string text = "{\"t\": {\"x\": ";
        text.append(llm::kMaxJsonDepth, '[');
        text.append(llm::kMaxJsonDepth, ']');
        return text + "}}";
    };
    for (const auto& [body, why] : std::vector<std::pair<std::string, std::string>>{
             {R"({"anthropic": {"models": {"m": )", "parse error"},
             {R"({"anthropic": tru})", "parse error"},
             {nested(), "nested too deeply"},
             {"{}", "the document lists no models"},
         }) {
        CAPTURE(body.substr(0, 40));
        Harness harness;
        FakeDownload download;
        download.body = body;
        minimal::testing::LogCapture log;
        const auto catalog = harness.Make(download);
        CHECK(Unavailable(*catalog, "claude-sonnet-5"));
        CHECK(log.Count("downloading the models.dev catalog failed") == 1);
        CHECK(log.Count(why) == 1);
        CHECK_FALSE(harness.Stored());
    }
}

TEST_CASE("models.dev catalog: a failed refresh keeps the stored copy",
          "[metadata_modelsdev][catalog]") {
    Harness harness;
    FakeDownload first;
    REQUIRE(WindowOf(*harness.Make(first), "claude-sonnet-5") == 1000000);

    harness.now += 25 * 3600;
    FakeDownload refresh;
    refresh.fail = true;
    minimal::testing::LogCapture log;
    const auto catalog = harness.Make(refresh);
    CHECK(WindowOf(*catalog, "claude-sonnet-5") == 1000000);
    REQUIRE(Eventually([&] { return log.Count("answering from the stored copy") == 1; }));
    // Still the stored copy; the back-off holds the next attempt.
    CHECK(WindowOf(*catalog, "claude-sonnet-5") == 1000000);
    catalog->Shutdown();
    CHECK(refresh.calls == 1);
}

TEST_CASE("models.dev catalog: an unreadable stored copy is downloaded again",
          "[metadata_modelsdev][catalog]") {
    Harness harness;
    harness.Store("{not json");
    FakeDownload download;
    minimal::testing::LogCapture log;
    CHECK(WindowOf(*harness.Make(download), "claude-sonnet-5") == 1000000);
    CHECK(download.calls == 1);
    CHECK(log.Count("stored models.dev catalog is unreadable") == 1);
}

TEST_CASE("models.dev catalog: without storage it still answers, from memory",
          "[metadata_modelsdev][catalog]") {
    FakeDownload download;
    ModelsDevCatalog catalog(Settings{}, {}, download.AsFetcher(), [] { return 1; });
    CHECK(WindowOf(catalog, "claude-sonnet-5") == 1000000);
    CHECK(WindowOf(catalog, "gpt-5.5") == 400000);
    CHECK(download.calls == 1);  // the second lookup answered from memory
}

TEST_CASE("models.dev catalog: shutdown abandons a download in flight",
          "[metadata_modelsdev][catalog]") {
    Harness harness;
    FakeDownload first;
    REQUIRE(WindowOf(*harness.Make(first), "claude-sonnet-5") == 1000000);
    harness.now += 25 * 3600;
    std::atomic<bool> never{false};
    FakeDownload hung;
    hung.release = &never;  // a download that never finishes on its own
    const auto catalog = harness.Make(hung);
    CHECK(WindowOf(*catalog, "claude-sonnet-5") == 1000000);
    REQUIRE(Eventually([&] { return hung.calls.load() == 1; }));
    catalog->Shutdown();  // returns: the stop callback ended the download
    CHECK(hung.finished == 1);  // ...and the thread running it was joined
    CHECK(WindowOf(*catalog, "claude-sonnet-5") == 1000000);
    CHECK(hung.calls == 1);  // no download starts after shutdown
}

TEST_CASE("models.dev catalog: a background refresh holds the server while it runs",
          "[metadata_modelsdev][catalog]") {
    // A pending task from the moment the refresh is decided until the
    // download is over, so the idle exit neither cuts it short nor waits
    // past it; the server's cancel signal abandons it like Shutdown() does.
    Harness harness;
    FakeDownload first;
    REQUIRE(WindowOf(*harness.Make(first), "claude-sonnet-5") == 1000000);
    harness.now += 25 * 3600;  // past the 24 h interval

    lifetime::PendingTasks tasks;
    std::atomic<bool> release{false};
    FakeDownload refresh;
    refresh.body = WithSonnetWindow(2000000);
    refresh.release = &release;
    const auto catalog = std::make_unique<ModelsDevCatalog>(
        harness.settings, harness.store, refresh.AsFetcher(), harness.AsClock(), &tasks);
    CHECK(tasks.Count() == 0);  // nothing is pending before a lookup decides on one
    CHECK(WindowOf(*catalog, "claude-sonnet-5") == 1000000);
    CHECK(tasks.Count() == 1);  // begun with the decision, before the download
    release = true;
    REQUIRE(Eventually([&] { return WindowOf(*catalog, "claude-sonnet-5") == 2000000; }));
    REQUIRE(Eventually([&] { return tasks.Count() == 0; }));

    // The server stopping abandons the next one: nothing stored or published.
    harness.now += 25 * 3600;
    std::atomic<bool> never{false};
    FakeDownload hung;
    hung.body = WithSonnetWindow(3000000);
    hung.release = &never;
    const auto cancelled = std::make_unique<ModelsDevCatalog>(
        harness.settings, harness.store, hung.AsFetcher(), harness.AsClock(), &tasks);
    CHECK(WindowOf(*cancelled, "claude-sonnet-5") == 2000000);
    REQUIRE(Eventually([&] { return hung.calls.load() == 1; }));
    tasks.CancelAll();
    REQUIRE(Eventually([&] { return tasks.Count() == 0; }));
    CHECK(hung.finished == 1);
    CHECK(WindowOf(*cancelled, "claude-sonnet-5") == 2000000);
}

TEST_CASE("models.dev catalog: shutdown waits out a first-use download on a lookup's thread",
          "[metadata_modelsdev][catalog]") {
    // Nothing stored: the first lookup downloads on its own thread, not the
    // refresher's. Shutdown must not return while it could still write to
    // storage.
    Harness harness;
    std::atomic<bool> never{false};
    FakeDownload hung;
    hung.release = &never;
    const auto catalog = harness.Make(hung);
    // The lookup thread asserts nothing (Catch2's assertions are not
    // thread-safe): it records, and is joined before anything is checked.
    std::atomic<bool> answered{false};
    std::thread lookup([&] { answered = WindowOf(*catalog, "claude-sonnet-5").has_value(); });
    const bool started = Eventually([&] { return hung.calls.load() == 1; });
    catalog->Shutdown();
    const int finished_at_shutdown = hung.finished.load();
    lookup.join();
    REQUIRE(started);
    CHECK(finished_at_shutdown == 1);
    CHECK_FALSE(answered.load());
    CHECK_FALSE(harness.Stored());
}

TEST_CASE("models.dev catalog: a first-use download is a pending task the server's cancel ends",
          "[metadata_modelsdev][catalog][shutdown]") {
    // A lookup's download may run on a thread the exit joins BEFORE the
    // plugins shut down (a discovery refresh filling its listing): only the
    // pending tasks' cancel, raised before that join, reaches it there.
    Harness harness;
    lifetime::PendingTasks tasks;
    std::atomic<bool> never{false};
    FakeDownload hung;
    hung.release = &never;
    const auto catalog = std::make_unique<ModelsDevCatalog>(
        harness.settings, harness.store, hung.AsFetcher(), harness.AsClock(), &tasks);
    // The lookup thread asserts nothing: it records, and is joined first.
    std::atomic<bool> answered{false};
    std::thread lookup([&] { answered = WindowOf(*catalog, "claude-sonnet-5").has_value(); });
    const bool started = Eventually([&] { return hung.calls.load() == 1; });
    const std::size_t pending = tasks.Count();
    tasks.CancelAll();  // the exit's cancel -- not Shutdown -- ends it
    const bool stopped = Eventually([&] { return hung.finished.load() == 1; });
    never = true;  // a regression is released, not hung on
    lookup.join();
    REQUIRE(started);
    CHECK(pending == 1);
    CHECK(stopped);
    CHECK_FALSE(answered.load());
    CHECK(tasks.Count() == 0);
    CHECK_FALSE(harness.Stored());
}

TEST_CASE("models.dev catalog: a lookup after shutdown never reads storage",
          "[metadata_modelsdev][catalog]") {
    Harness harness;
    FakeDownload first;
    REQUIRE(WindowOf(*harness.Make(first), "claude-sonnet-5") == 1000000);  // stored now
    FakeDownload none;
    const auto catalog = harness.Make(none);
    catalog->Shutdown();  // before its first lookup: nothing loaded
    // The stored copy is not read (the host's storage may be gone), and no
    // download starts: no data, not a final miss.
    CHECK(Unavailable(*catalog, "claude-sonnet-5"));
    CHECK(none.calls == 0);
}

TEST_CASE("models.dev catalog: destroying it joins the refresh in flight",
          "[metadata_modelsdev][catalog]") {
    Harness harness;
    FakeDownload first;
    REQUIRE(WindowOf(*harness.Make(first), "claude-sonnet-5") == 1000000);
    harness.now += 25 * 3600;
    std::atomic<bool> never{false};
    FakeDownload hung;
    hung.release = &never;
    {
        const auto catalog = harness.Make(hung);
        CHECK(WindowOf(*catalog, "claude-sonnet-5") == 1000000);
        REQUIRE(Eventually([&] { return hung.calls.load() == 1; }));
    }  // the destructor, before the storage it writes to goes
    CHECK(hung.finished == 1);
}

TEST_CASE("models.dev catalog: a stored copy with no models is downloaded again",
          "[metadata_modelsdev][catalog]") {
    Harness harness;
    harness.Store(R"({"format": 1, "tables": {}, "fetched_at": 1000000})");
    FakeDownload download;
    CHECK(WindowOf(*harness.Make(download), "claude-sonnet-5") == 1000000);
    CHECK(download.calls == 1);
}

TEST_CASE("models.dev catalog: an ambiguity is noted once, however often asked",
          "[metadata_modelsdev][catalog]") {
    Harness harness;
    FakeDownload download;
    minimal::testing::LogCapture log;
    const auto catalog = harness.Make(download);
    for (int i = 0; i < 3; ++i) CHECK_FALSE(WindowOf(*catalog, "shared-model").has_value());
    CHECK(log.Count("several different models.dev models") == 1);
}

// --- live (opt-in) ------------------------------------------------------------

TEST_CASE("live models.dev catalog downloads and answers for a well-known model",
          "[metadata_modelsdev][live]") {
    const char* live = std::getenv("MINIMAL_LIVE_MODELSDEV");
    if (live == nullptr || std::string(live) != "1") {
        SKIP("set MINIMAL_LIVE_MODELSDEV=1 -- no live models.dev to talk to");
    }
    ModelsDevCatalog catalog(Settings{}, {}, HttpFetcher(std::chrono::seconds(60)));
    const auto answer = catalog.Lookup(Query("gpt-4o"), llm::MetadataMatch::Full).answer;
    REQUIRE(answer.has_value());
    REQUIRE(answer->context_window_tokens.has_value());
    CHECK(*answer->context_window_tokens > 0);
}

TEST_CASE("models.dev catalog: a clock stepped back ends the back-off instead of stretching it",
          "[metadata_modelsdev][catalog][regression]") {
    // now - failed_at went negative, which read as "just failed" until the
    // clock caught up again.
    Harness harness;
    FakeDownload download;
    download.fail = true;
    const auto catalog = harness.Make(download);
    CHECK(Unavailable(*catalog, "claude-sonnet-5"));
    CHECK(download.calls == 1);
    download.fail = false;
    harness.now -= 24 * 3600;
    CHECK(WindowOf(*catalog, "claude-sonnet-5") == 1000000);
    CHECK(download.calls == 2);
}
