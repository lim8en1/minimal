// metadata-huggingface: a self-hosted model's ladder from its upstream
// repository's chat template -- the template reading, the name and
// repository choice, and the catalog's lookups, stored answers and failure
// handling. No test touches the network: the API's answers are recorded
// responses (tests/data/metadata_huggingface/, real Hugging Face responses,
// search pages trimmed to their first results; each test names its fixture's
// request), and the live check below is opt-in.

#include <catch2/catch_test_macros.hpp>
#include <catch2/matchers/catch_matchers_string.hpp>

#include <atomic>
#include <chrono>
#include <cstdint>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <functional>
#include <map>
#include <memory>
#include <mutex>
#include <sstream>
#include <stdexcept>
#include <string>
#include <thread>
#include <vector>

#include <nlohmann/json.hpp>

#include "log_capture.hpp"
#include "loopback_http_server.hpp"
#include "minimal/lifetime/pending_tasks.hpp"
#include "minimal/llm/metadata_catalog.hpp"
#include "minimal/testing/temp_dir.hpp"

// The plugin's own sources are compiled into the test binary; its headers
// are reached by path, like metadata-modelsdev's.
#include "../plugins/server/metadata-huggingface/hf_catalog.hpp"
#include "../plugins/server/metadata-huggingface/hf_repo.hpp"
#include "../plugins/server/metadata-huggingface/hf_settings.hpp"
#include "../plugins/server/metadata-huggingface/hf_template.hpp"

using namespace minimal;
using namespace minimal::metadata_huggingface;
using Catch::Matchers::ContainsSubstring;
using nlohmann::json;
using Efforts = std::vector<std::string>;

namespace {

std::string Fixture(const std::string& name) {
    const auto path = std::filesystem::path(MINIMAL_TESTS_DATA_DIR) / "metadata_huggingface" / name;
    std::ifstream in(path);
    REQUIRE(in.good());
    std::stringstream text;
    text << in.rdbuf();
    return text.str();
}

std::string TemplateOf(const std::string& info_fixture) {
    const auto chat_template = ChatTemplateOf(json::parse(Fixture(info_fixture)));
    REQUIRE(chat_template.has_value());
    return *chat_template;
}

}  // namespace

// --- the chat template --------------------------------------------------------

TEST_CASE("huggingface: a Qwen-style template is a thinking toggle without efforts",
          "[metadata_huggingface]") {
    // Qwen3.5 ships chat_template.jinja (config.chat_template_jinja); Qwen3
    // the tokenizer_config string. Both close the think block when
    // enable_thinking is false.
    for (const char* fixture : {"info_qwen3.5-4b.json", "info_qwen3-8b.json"}) {
        CAPTURE(fixture);
        const TemplateFacts facts = AnalyzeChatTemplate(TemplateOf(fixture));
        CHECK(facts.thinking_toggle);
        CHECK(facts.efforts.empty());
        CHECK(facts.renders_reasoning);
        CHECK(facts.renders_tool_calls);
    }
}

TEST_CASE("huggingface: gpt-oss interpolates its effort and names no values: no ladder",
          "[metadata_huggingface]") {
    // "Reasoning: " + reasoning_effort, defaulting to "medium": any word
    // renders, so the template does not say which the model takes. The
    // effort words in its text ("defaults to \"medium\"") are not code.
    const TemplateFacts facts = AnalyzeChatTemplate(TemplateOf("info_gpt-oss-20b.json"));
    CHECK_FALSE(facts.thinking_toggle);
    CHECK(facts.efforts.empty());
    CHECK(facts.renders_tool_calls);
}

TEST_CASE("huggingface: a template with neither says nothing about reasoning",
          "[metadata_huggingface]") {
    const TemplateFacts llama = AnalyzeChatTemplate(TemplateOf("info_llama-3.2-1b-instruct.json"));
    CHECK_FALSE(llama.thinking_toggle);
    CHECK(llama.efforts.empty());
    CHECK_FALSE(llama.renders_reasoning);
    const TemplateFacts hy = AnalyzeChatTemplate(TemplateOf("info_hy-mt3-7b.json"));
    CHECK(hy == TemplateFacts{});
}

TEST_CASE("huggingface: a list of named templates is read through its default one",
          "[metadata_huggingface]") {
    // Hermes 3: [{"name": "default", ...}, {"name": "tool_use", ...}].
    const json info = json::parse(Fixture("info_hermes-3-llama-3.1-8b.json"));
    const auto chat_template = ChatTemplateOf(info);
    REQUIRE(chat_template.has_value());
    const auto& named = info.at("config").at("tokenizer_config").at("chat_template");
    REQUIRE(named.is_array());
    CHECK(*chat_template == named.at(0).at("template").get<std::string>());

    CHECK_FALSE(ChatTemplateOf(json{{"config", {{"tokenizer_config", {{"chat_template", json::array(
                                   {{{"name", "tool_use"}, {"template", "x"}}})}}}}}})
                    .has_value());
    CHECK_FALSE(ChatTemplateOf(json{{"config", json::object()}}).has_value());
    CHECK_FALSE(ChatTemplateOf(json{{"config", {{"chat_template_jinja", ""}}}}).has_value());
    CHECK_FALSE(ChatTemplateOf(json::array()).has_value());
    // chat_template.jinja wins over the tokenizer config's.
    CHECK(ChatTemplateOf(json{{"config",
                               {{"chat_template_jinja", "a"},
                                {"tokenizer_config", {{"chat_template", "b"}}}}}}) == "a");
}

TEST_CASE("huggingface: compared effort values and the default are the ladder, lowest first",
          "[metadata_huggingface]") {
    // No well-known template branches on its effort values (Dec 2026); this
    // one is written for the shapes the reading takes.
    const std::string chat_template = R"({%- set reasoning_effort = 'medium' -%}
{%- if reasoning_effort == "high" %}Think hard.{% elif 'low' == reasoning_effort %}Be brief.
{%- elif reasoning_effort in ['minimal', "auto"] %}Barely.{% endif %}
{{- 'Reasoning: ' + reasoning_effort }})";
    const TemplateFacts facts = AnalyzeChatTemplate(chat_template);
    // "auto" is no effort word; "medium" is the default, which it takes.
    CHECK(facts.efforts == Efforts{"minimal", "low", "medium", "high"});
    CHECK_FALSE(facts.thinking_toggle);

    // A filter default counts the same; != compares too, and so do lists
    // after one, and `not in`.
    CHECK(AnalyzeChatTemplate("{% if reasoning_effort | default('low') != 'max' %}x{% endif %}")
              .efforts == Efforts{"low", "max"});
    CHECK(AnalyzeChatTemplate(
              "{% if reasoning_effort | default('medium') in ['low', 'high'] %}x{% endif %}")
              .efforts == Efforts{"low", "medium", "high"});
    CHECK(AnalyzeChatTemplate("{% if reasoning_effort not in ('none', 'xhigh') %}x{% endif %}")
              .efforts == Efforts{"none", "xhigh"});
}

TEST_CASE("huggingface: what is not the variable's code says nothing", "[metadata_huggingface]") {
    // A default alone names one value, not values the template tells apart.
    CHECK(AnalyzeChatTemplate("{%- set reasoning_effort = 'high' %}{{ reasoning_effort }}")
              .efforts.empty());
    // Text, comments and string contents are not code.
    CHECK(AnalyzeChatTemplate("reasoning_effort == 'low' and enable_thinking").efforts.empty());
    CHECK(AnalyzeChatTemplate("{# if reasoning_effort == 'low' or enable_thinking #}") ==
          TemplateFacts{});
    CHECK(AnalyzeChatTemplate("{{ 'enable_thinking %} reasoning_effort == \"low\"' }}") ==
          TemplateFacts{});
    // An attribute of the same name is a message's, not the caller's switch.
    CHECK(AnalyzeChatTemplate("{% if message.reasoning_effort == 'low' or m.enable_thinking %}x"
                              "{% endif %}") == TemplateFacts{});
    // A raw section is printed, not run.
    CHECK(AnalyzeChatTemplate("{% raw %}{% if enable_thinking %}{{ reasoning_effort == 'low' }}"
                              "{% endraw %}") == TemplateFacts{});
    CHECK(AnalyzeChatTemplate("{%- raw -%}x{%- endraw -%}{% if enable_thinking %}{% endif %}")
              .thinking_toggle);
    // Review (SP m60): the section ends at the endraw tag, not at the word.
    CHECK(AnalyzeChatTemplate("{% raw %}endraw %}{% if enable_thinking %}{% endif %}"
                              "{% endraw %}") == TemplateFacts{});
    // A template that sets or binds the name itself does not read the
    // caller's switch.
    CHECK_FALSE(AnalyzeChatTemplate("{% set enable_thinking = true %}").thinking_toggle);
    CHECK_FALSE(AnalyzeChatTemplate("{% for enable_thinking in [1] %}{% endfor %}").thinking_toggle);
    CHECK_FALSE(AnalyzeChatTemplate("{% macro m(enable_thinking) %}{% endmacro %}").thinking_toggle);
    CHECK_FALSE(AnalyzeChatTemplate("{% with enable_thinking = 1 %}{% endwith %}").thinking_toggle);
    CHECK_FALSE(AnalyzeChatTemplate("{% set enable_thinking %}x{% endset %}").thinking_toggle);
    CHECK_FALSE(AnalyzeChatTemplate("{% from 'm' import enable_thinking %}").thinking_toggle);
    CHECK(AnalyzeChatTemplate("{% set enable_thinking = enable_thinking | default(true) %}")
              .thinking_toggle);
    // Only the bound names are not reads: a binding tag's values, filters
    // and defaults still read the switch.
    CHECK(AnalyzeChatTemplate("{% with x = enable_thinking %}{% endwith %}").thinking_toggle);
    CHECK(AnalyzeChatTemplate("{% for x in [1] if enable_thinking %}{% endfor %}").thinking_toggle);
    CHECK(AnalyzeChatTemplate("{% macro m(a=enable_thinking) %}{% endmacro %}").thinking_toggle);
    // A read of the bound name, in its scope or after a set, is not the
    // caller's switch; after the scope closes it is again.
    CHECK_FALSE(AnalyzeChatTemplate("{% macro m(enable_thinking) %}{% if enable_thinking %}x"
                                    "{% endif %}{% endmacro %}")
                    .thinking_toggle);
    CHECK_FALSE(AnalyzeChatTemplate("{% set enable_thinking = true %}{% if enable_thinking %}x"
                                    "{% endif %}")
                    .thinking_toggle);
    CHECK_FALSE(AnalyzeChatTemplate("{% set a, enable_thinking = 1, 2 %}{{ enable_thinking }}")
                    .thinking_toggle);
    CHECK(AnalyzeChatTemplate("{% for enable_thinking in [1] %}{{ enable_thinking }}{% endfor %}"
                              "{% if enable_thinking %}x{% endif %}")
              .thinking_toggle);
    // An import binds what it names: the alias, when there is one.
    CHECK_FALSE(AnalyzeChatTemplate("{% from 'm' import enable_thinking %}{% if enable_thinking %}x"
                                    "{% endif %}")
                    .thinking_toggle);
    CHECK(AnalyzeChatTemplate("{% from 'm' import enable_thinking as other %}"
                              "{% if enable_thinking %}x{% endif %}")
              .thinking_toggle);
    CHECK_FALSE(AnalyzeChatTemplate("{% from 'm' import enable_thinking as other %}").thinking_toggle);
    // A set inside a block or filter section ends with it.
    CHECK(AnalyzeChatTemplate("{% block b %}{% set enable_thinking = 1 %}{% endblock %}"
                              "{% if enable_thinking %}x{% endif %}")
              .thinking_toggle);
    CHECK(AnalyzeChatTemplate("{% filter upper %}{% set enable_thinking = 1 %}{% endfilter %}"
                              "{% if enable_thinking %}x{% endif %}")
              .thinking_toggle);
    // A list with anything but literals is no list of values.
    CHECK(AnalyzeChatTemplate("{% if reasoning_effort in ['low', level] %}x{% endif %}")
              .efforts.empty());
    // Unterminated blocks and quotes end the reading, not the process.
    CHECK(AnalyzeChatTemplate("{% if enable_thinking").thinking_toggle);
    CHECK(AnalyzeChatTemplate("{{ 'open").efforts.empty());
    CHECK(AnalyzeChatTemplate("{").efforts.empty());
}

TEST_CASE("huggingface: Muse-Glimmer's effort is a key of a named map: low to xhigh",
          "[metadata_huggingface]") {
    // meta-models/Muse-Glimmer-1.5-30B (GET /api/models/<repo>?expand[]=config,
    // Dec 2026; tokenizer_config dropped): `set reasoning_effort_map =
    // {'low': 8, 'medium': 32, 'high': 256, 'xhigh': 512}`, and an effort not
    // in it raises. Its default, `default('xhigh', true)`, is one of them.
    const TemplateFacts facts = AnalyzeChatTemplate(TemplateOf("info_muse-glimmer-1.5-30b.json"));
    CHECK(facts.efforts == Efforts{"low", "medium", "high", "xhigh"});
    CHECK_FALSE(facts.thinking_toggle);
}

TEST_CASE("huggingface: NemoChonk's GGUF template compares an alias: low, high, max",
          "[metadata_huggingface]") {
    // unsloth/NemoChonk-Nano-95B-A7B-Preview-GGUF (GET /api/models/<repo>?
    // expand[]=gguf&expand[]=tags&expand[]=cardData, Dec 2026; language tags
    // and gguf sizes dropped): `set effort = reasoning_effort | default('high',
    // true)`, and `effort not in ['low', 'high', 'max']` raises.
    const auto chat_template =
        GgufChatTemplateOf(json::parse(Fixture("gguf_unsloth_nemochonk-nano-95b-a7b-preview-gguf.json")));
    REQUIRE(chat_template.has_value());
    const TemplateFacts facts = AnalyzeChatTemplate(*chat_template);
    CHECK(facts.efforts == Efforts{"low", "high", "max"});
    CHECK_FALSE(facts.thinking_toggle);
    CHECK(facts.renders_reasoning);
    CHECK(facts.renders_tool_calls);

    // mistralai/NemoChonk-Nano-95B-A7B-Preview (expand[]=config, Dec 2026, the
    // whole response): Mistral format, no template of its own.
    const json upstream = json::parse(Fixture("info_nemochonk-nano-95b-a7b-preview.json"));
    CHECK_FALSE(ChatTemplateOf(upstream).has_value());
    CHECK_FALSE(GgufChatTemplateOf(upstream).has_value());
    CHECK_FALSE(GgufChatTemplateOf(json{{"gguf", {{"chat_template", ""}}}}).has_value());
    CHECK_FALSE(GgufChatTemplateOf(json{{"gguf", "x"}}).has_value());
    CHECK_FALSE(GgufChatTemplateOf(json::array()).has_value());
}

TEST_CASE("huggingface: a named list or dict counts only when it holds one set of literals",
          "[metadata_huggingface]") {
    // A list or tuple set once; a dict's string keys, whatever its values.
    CHECK(AnalyzeChatTemplate("{% set levels = ['low', 'high'] %}"
                              "{% if reasoning_effort in levels %}x{% endif %}")
              .efforts == Efforts{"low", "high"});
    CHECK(AnalyzeChatTemplate("{% set levels = ('minimal', 'max',) %}{% if reasoning_effort not in "
                              "levels %}{{ raise_exception('no') }}{% endif %}")
              .efforts == Efforts{"minimal", "max"});
    CHECK(AnalyzeChatTemplate("{%- set budget = {'low': [1, 2], \"high\": {'n': (3)},} -%}"
                              "{{ budget[reasoning_effort] if reasoning_effort in budget }}")
              .efforts == Efforts{"low", "high"});

    // A dict with a key that is no string literal says nothing about which
    // words are in it; nor does one that does not parse.
    CHECK(AnalyzeChatTemplate("{% set m = {'low': 1, 2: 'high'} %}"
                              "{% if reasoning_effort in m %}x{% endif %}")
              .efforts.empty());
    CHECK(AnalyzeChatTemplate("{% set m = {low: 1} %}{% if reasoning_effort in m %}x{% endif %}")
              .efforts.empty());
    CHECK(AnalyzeChatTemplate("{% set m = {'low': } %}{% if reasoning_effort in m %}x{% endif %}")
              .efforts.empty());
    CHECK(AnalyzeChatTemplate("{% set m = {'low': 1) %}{% if reasoning_effort in m %}x{% endif %}")
              .efforts.empty());

    // A list set again, changed in place, or bound by a loop is ambiguous.
    CHECK(AnalyzeChatTemplate("{% set levels = ['low', 'high'] %}{% if x %}{% set levels = ['max'] %}"
                              "{% endif %}{% if reasoning_effort in levels %}x{% endif %}")
              .efforts.empty());
    CHECK(AnalyzeChatTemplate("{% set levels = ['low'] %}{% do levels.append('max') %}"
                              "{% if reasoning_effort in levels %}x{% endif %}")
              .efforts.empty());
    CHECK(AnalyzeChatTemplate("{% set levels = ['low'] %}{% for levels in [['max']] %}"
                              "{% if reasoning_effort in levels %}x{% endif %}{% endfor %}")
              .efforts.empty());
    CHECK(AnalyzeChatTemplate("{% set levels = ['low', level] %}"
                              "{% if reasoning_effort in levels %}x{% endif %}")
              .efforts.empty());

    // Membership in something made from the list is not in the list.
    for (const char* tail : {"levels | reject('eq', 'low')", "levels[1:]", "levels + more",
                             "['low', 'high'] + more", "levels.keys()"}) {
        CAPTURE(tail);
        CHECK(AnalyzeChatTemplate(std::string("{% set levels = ['low', 'high'] %}{% if reasoning_effort in ") +
                                  tail + " %}x{% endif %}")
                  .efforts.empty());
    }
    // A parenthesized string is no tuple: `in` on it tests for a substring.
    CHECK(AnalyzeChatTemplate("{% if reasoning_effort in ('xhigh') %}x{% endif %}").efforts.empty());
    // A comparison of something built from the effort is not of the effort.
    CHECK(AnalyzeChatTemplate("{% if 'x' ~ reasoning_effort == 'low' %}x{% endif %}").efforts.empty());
    CHECK(AnalyzeChatTemplate("{% if reasoning_effort == 'lo' ~ 'w' %}x{% endif %}").efforts.empty());
    CHECK(AnalyzeChatTemplate("{% if 'a' ~ 'low' == reasoning_effort %}x{% endif %}").efforts.empty());
}

TEST_CASE("huggingface: a name set once to the effort is read as the effort",
          "[metadata_huggingface]") {
    CHECK(AnalyzeChatTemplate("{% set e = reasoning_effort %}{% if e == 'low' %}a"
                              "{% elif 'max' == e %}b{% endif %}")
              .efforts == Efforts{"low", "max"});
    // Its default counts, with default's second argument in either spelling.
    CHECK(AnalyzeChatTemplate("{% set e = reasoning_effort | default('medium', boolean=true) %}"
                              "{% if e != 'high' %}x{% endif %}")
              .efforts == Efforts{"medium", "high"});
    CHECK(AnalyzeChatTemplate("{% set e = reasoning_effort | default('none', True) %}"
                              "{% if e in ['low'] %}x{% endif %}")
              .efforts == Efforts{"none", "low"});
    // An alias of an alias, and a named list compared with one.
    CHECK(AnalyzeChatTemplate("{% set a = reasoning_effort | default('low') %}{% set b = a %}"
                              "{% set ok = {'low': 1, 'xhigh': 2} %}{% if b in ok %}x{% endif %}")
              .efforts == Efforts{"low", "xhigh"});

    // An alias set again, or bound by a loop or a macro parameter, may hold
    // something else where it is compared -- and so may an alias of it.
    for (const char* rebinding : {"{% set e = 'max' %}", "{% for e in xs %}{% endfor %}",
                                  "{% macro m(e) %}{% endmacro %}", "{% set e, f = 1, 2 %}",
                                  "{% set e %}max{% endset %}"}) {
        CAPTURE(rebinding);
        CHECK(AnalyzeChatTemplate(std::string("{% set e = reasoning_effort %}") + rebinding +
                                  "{% if e == 'low' %}x{% endif %}")
                  .efforts.empty());
        CHECK(AnalyzeChatTemplate(std::string("{% set e = reasoning_effort %}") + rebinding +
                                  "{% set f2 = e %}{% if f2 == 'low' %}x{% endif %}")
                  .efforts.empty());
    }
    // Not an alias: set to something computed, or an attribute set.
    CHECK(AnalyzeChatTemplate("{% set e = reasoning_effort | lower %}{% if e == 'low' %}x{% endif %}")
              .efforts.empty());
    CHECK(AnalyzeChatTemplate("{% set e = reasoning_effort if reasoning_effort else 'high' %}"
                              "{% if e == 'low' %}x{% endif %}")
              .efforts.empty());
    CHECK(AnalyzeChatTemplate("{% set ns.e = reasoning_effort %}{% if ns.e == 'low' %}x{% endif %}")
              .efforts.empty());
    // A default whose second argument is no boolean is not understood.
    CHECK(AnalyzeChatTemplate("{% if reasoning_effort | default('high', x) == 'low' %}x{% endif %}")
              .efforts.empty());
}

// --- the name and the repository ---------------------------------------------

TEST_CASE("huggingface: a GGUF artifact reduces to its model's name", "[metadata_huggingface]") {
    CHECK(UpstreamName("Qwen3.5-4B-IQ4_XS") == "Qwen3.5-4B");
    CHECK(UpstreamName("Llama-3.2-1B-Instruct-UD-Q6_K_XL") == "Llama-3.2-1B-Instruct");
    CHECK(UpstreamName("Meta-Llama-3.1-8B-Instruct.Q4_K_M") == "Meta-Llama-3.1-8B-Instruct");
    CHECK(UpstreamName("gpt-oss-20b-mxfp4.gguf") == "gpt-oss-20b");
    // A split file's shard suffix goes too.
    CHECK(UpstreamName("Qwen3.5-4B-Q4_K_M-00001-of-00002.gguf") == "Qwen3.5-4B");
    CHECK(UpstreamName("qwen2.5-7b-instruct-q4_k_m") == "qwen2.5-7b-instruct");
    CHECK(UpstreamName("Hy-MT3-30B-A3B.i1-Q4_K_S") == "Hy-MT3-30B-A3B");
    CHECK(UpstreamName("Qwen3-8B-BF16") == "Qwen3-8B");
    CHECK(UpstreamName("unsloth/Qwen3.5-4B-GGUF") == "Qwen3.5-4B");
    CHECK(UpstreamName("hugging-quants/Llama-3.2-1B-Instruct-Q4_K_M-GGUF") ==
          "Llama-3.2-1B-Instruct");
    // A version or size that looks like nothing it strips stays.
    CHECK(UpstreamName("Ornith-1.5-9B") == "Ornith-1.5-9B");
    CHECK(UpstreamName("Muse-Glimmer-1.5-30B") == "Muse-Glimmer-1.5-30B");

    // Nothing searchable: no lookup.
    CHECK_FALSE(UpstreamName("").has_value());
    CHECK_FALSE(UpstreamName("name with spaces").has_value());
    CHECK_FALSE(UpstreamName("a&b=c").has_value());
    CHECK_FALSE(UpstreamName(std::string(kMaxNameBytes + 1, 'a')).has_value());
    CHECK_FALSE(UpstreamName(std::string(kMaxArtifactBytes + 1, 'a')).has_value());
}

TEST_CASE("huggingface: the upstream is the most downloaded repository of that exact name",
          "[metadata_huggingface]") {
    // The real page for "Qwen3.5-4B": the upstream, then its GGUF copies and
    // fine-tunes, whose names only contain it.
    const json qwen = json::parse(Fixture("search_qwen3.5-4b.json"));
    CHECK(PickUpstream("Qwen3.5-4B", {qwen}) == "Qwen/Qwen3.5-4B");
    CHECK(PickUpstream("qwen3.5-4b", {qwen}) == "Qwen/Qwen3.5-4B");  // case aside
    // A near name is never taken.
    CHECK_FALSE(PickUpstream("Qwen3.5", {qwen}).has_value());

    // "Hy-MT3-7B": its quantized copies outrank the upstream; the first
    // page holds none of that name, the base-only one the upstream and a
    // re-upload.
    const json crowded = json::parse(Fixture("search_hy-mt3-7b.json"));
    const json base = json::parse(Fixture("search_hy-mt3-7b_base.json"));
    CHECK_FALSE(PickUpstream("Hy-MT3-7B", {crowded}).has_value());
    CHECK(PickUpstream("Hy-MT3-7B", {crowded, base}) == "tencent/Hy-MT3-7B");

    // A quantization or adapter of another is never the upstream, however
    // popular; a fine-tune of a base model may be (Qwen3.5-4B is one).
    const json derived = json::array(
        {{{"id", "q/M-1"}, {"downloads", 900}, {"tags", {"gguf", "base_model:quantized:o/M-1"}}},
         {{"id", "a/M-1"}, {"downloads", 800}, {"tags", {"base_model:adapter:o/M-1"}}},
         {{"id", "o/M-1"}, {"downloads", 10}, {"tags", {"base_model:finetune:o/M-1-Base"}}}});
    CHECK(PickUpstream("M-1", {derived}) == "o/M-1");
    // A tie goes to the smaller id; malformed results are skipped.
    const json tie = json::array({{{"id", "b/M"}, {"downloads", 5}},
                                  {{"id", "a/M"}, {"downloads", 5}},
                                  {{"id", 7}},
                                  "x",
                                  {{"id", "bad id/M"}, {"downloads", 99}}});
    CHECK(PickUpstream("M", {tie}) == "a/M");
    CHECK_FALSE(PickUpstream("M", {json::object()}).has_value());
}

TEST_CASE("huggingface: an upstream's GGUF copy is a quantization of it alone, of the same name",
          "[metadata_huggingface]") {
    // The real page for "NemoChonk-Nano-95B-A7B-Preview" (GET /api/models?
    // search=..., Dec 2026, its first 16 results): the GGUF copies, the
    // upstream, a fine-tune of a copy.
    const json nemo = json::parse(Fixture("search_nemochonk-nano-95b-a7b-preview.json"));
    CHECK(PickUpstream("NemoChonk-Nano-95B-A7B-Preview", {nemo}) ==
          "mistralai/NemoChonk-Nano-95B-A7B-Preview");
    CHECK(PickGgufCopy("mistralai/NemoChonk-Nano-95B-A7B-Preview", {nemo}) ==
          "unsloth/NemoChonk-Nano-95B-A7B-Preview-GGUF");
    // "Muse-Glimmer-1.5-30B" (its first 29 results): the most downloaded is
    // AtomicChat's Uncensored GGUF, which declares itself a quantization of
    // the upstream -- a renamed variant is another model, and not taken.
    const json muse = json::parse(Fixture("search_muse-glimmer-1.5-30b.json"));
    CHECK(PickUpstream("Muse-Glimmer-1.5-30B", {muse}) == "meta-models/Muse-Glimmer-1.5-30B");
    CHECK(PickGgufCopy("meta-models/Muse-Glimmer-1.5-30B", {muse}) == "unsloth/Muse-Glimmer-1.5-30B-GGUF");
    CHECK_FALSE(PickGgufCopy("meta-models/Muse-Glimmer-1.5-30B", {nemo}).has_value());
    CHECK_FALSE(PickGgufCopy("not a repository", {nemo}).has_value());

    // Declared by a tag, or by cardData alone (case aside).
    const std::string up = "o/M-1";
    CHECK(QuantizationOf(json{{"tags", json::array({"gguf", "base_model:o/M-1", "base_model:quantized:o/M-1"})}},
                         up));
    CHECK(QuantizationOf(json{{"cardData", {{"base_model", "o/M-1"}, {"base_model_relation", "quantized"}}}},
                         up));
    CHECK(QuantizationOf(
        json{{"cardData", {{"base_model", json::array({"O/m-1"})}, {"base_model_relation", "quantized"}}}}, up));
    // Not declared: no relation, or only the base model.
    CHECK_FALSE(QuantizationOf(json{{"tags", json::array({"gguf"})}}, up));
    CHECK_FALSE(QuantizationOf(json{{"tags", json::array({"gguf", "base_model:o/M-1"})}}, up));
    CHECK_FALSE(QuantizationOf(json{{"cardData", {{"base_model", "o/M-1"}}}}, up));
    CHECK_FALSE(QuantizationOf(json::array(), up));
    // A fine-tune, adapter or merge, a quantization of another: never, even
    // beside the declaration.
    for (const json& other :
         {json{{"tags", json::array({"base_model:finetune:o/M-1"})}},
          json{{"tags", json::array({"base_model:quantized:o/M-1", "base_model:finetune:o/M-1"})}},
          json{{"tags", json::array({"base_model:quantized:o/M-1", "base_model:adapter:o/M-1"})}},
          json{{"tags", json::array({"base_model:quantized:o/M-1", "base_model:quantized:x/Other"})}},
          json{{"tags", json::array({"base_model:quantized:o/M-1", "base_model:x/Other"})}},
          json{{"tags", json::array({"base_model:quantized:o/M-1-Base"})}},
          json{{"tags", json::array({"base_model:quantized:o/M-1"})},
               {"cardData", {{"base_model", json::array({"o/M-1", "x/Other"})}}}},
          json{{"tags", json::array({"base_model:quantized:o/M-1"})},
               {"cardData", {{"base_model", "o/M-1"}, {"base_model_relation", "finetune"}}}},
          json{{"tags", json::array({"base_model:quantized:o/M-1"})}, {"cardData", {{"base_model", json::array()}}}},
          json{{"tags", json::array({"base_model:quantized:o/M-1"})}, {"cardData", {{"base_model", 7}}}}}) {
        CAPTURE(other.dump());
        CHECK_FALSE(QuantizationOf(other, up));
    }

    // Among copies: a GGUF one, of that name, declaring the relation; the
    // most downloaded, a tie to the smaller id.
    const json page = json::array(
        {{{"id", "t/M-1-Uncensored-GGUF"}, {"downloads", 900}, {"tags", {"gguf", "base_model:quantized:o/M-1"}}},
         {{"id", "f/M-1-GGUF"}, {"downloads", 800}, {"tags", {"gguf", "base_model:finetune:o/M-1"}}},
         {{"id", "m/M-1"}, {"downloads", 700}, {"tags", {"mlx", "base_model:quantized:o/M-1"}}},
         {{"id", "n/M-1-GGUF"}, {"downloads", 600}, {"tags", {"gguf"}}},
         {{"id", "o/M-1"}, {"downloads", 500}, {"tags", {"gguf", "base_model:quantized:o/M-1"}}},
         {{"id", "b/M-1-Q4_K_M-GGUF"}, {"downloads", 100}, {"tags", {"gguf", "base_model:quantized:o/M-1"}}},
         {{"id", "a/M-1-GGUF"}, {"downloads", 100}, {"tags", {"gguf", "base_model:quantized:o/M-1"}}}});
    CHECK(PickGgufCopy("o/M-1", {page}) == "a/M-1-GGUF");

    CHECK(GgufInfoUrl("unsloth/X-GGUF") ==
          "https://huggingface.co/api/models/unsloth/X-GGUF"
          "?expand%5B%5D=gguf&expand%5B%5D=tags&expand%5B%5D=cardData");
    CHECK_THROWS_AS(GgufInfoUrl("../x"), std::invalid_argument);
}

TEST_CASE("huggingface: the API requests", "[metadata_huggingface]") {
    CHECK(SearchUrl("Qwen3.5-4B", false) ==
          "https://huggingface.co/api/models?search=Qwen3.5-4B&sort=downloads&direction=-1"
          "&limit=100");
    CHECK(SearchUrl("Qwen3.5-4B", true) ==
          "https://huggingface.co/api/models?search=Qwen3.5-4B&sort=downloads&direction=-1"
          "&limit=100&base_model_relation=base");
    CHECK(ModelInfoUrl("Qwen/Qwen3.5-4B") ==
          "https://huggingface.co/api/models/Qwen/Qwen3.5-4B?expand%5B%5D=config");
    CHECK(IsRepoId("Qwen/Qwen3.5-4B"));
    CHECK_FALSE(IsRepoId("Qwen3.5-4B"));
    CHECK_FALSE(IsRepoId("a/b/c"));
    CHECK_FALSE(IsRepoId("../etc"));
    CHECK_FALSE(IsRepoId("a/b?x=1"));
}

TEST_CASE("huggingface: settings default, bound, and refuse unknown keys",
          "[metadata_huggingface]") {
    const Settings defaults = ParseSettings(json::object());
    CHECK(defaults.refresh_interval == std::chrono::hours(kDefaultRefreshHours));
    CHECK(defaults.fetch_timeout == kDefaultFetchTimeout);
    const Settings set = ParseSettings(json{{"refresh_hours", 6}, {"fetch_timeout_ms", 5000}});
    CHECK(set.refresh_interval == std::chrono::hours(6));
    CHECK(set.fetch_timeout == std::chrono::milliseconds(5000));
    CHECK_THROWS_WITH(ParseSettings(json{{"refresh_hours", 0}}), ContainsSubstring("refresh_hours"));
    CHECK_THROWS_WITH(ParseSettings(json{{"fetch_timeout_ms", 0}}),
                      ContainsSubstring("fetch_timeout_ms"));
    CHECK_THROWS_WITH(ParseSettings(json{{"token", "x"}}), ContainsSubstring("token: unknown field"));
}

// --- the catalog --------------------------------------------------------------

namespace {

constexpr const char* kQwenSearch =
    "https://huggingface.co/api/models?search=Qwen3.5-4B&sort=downloads&direction=-1&limit=100";
// The second search, of repositories that declare no base model.
constexpr const char* kQwenBaseSearch =
    "https://huggingface.co/api/models?search=Qwen3.5-4B&sort=downloads&direction=-1&limit=100"
    "&base_model_relation=base";
constexpr const char* kQwenInfo =
    "https://huggingface.co/api/models/Qwen/Qwen3.5-4B?expand%5B%5D=config";
constexpr const char* kQwenEtag = "W/\"1e5c-qwen\"";

// The API, answering recorded responses by URL; an unknown URL is a 404 (as
// the API answers an unknown repository, 401 aside). Counts every request
// and keeps what it was sent.
struct FakeApi {
    struct Reply {
        int status = 200;
        std::string body;
        std::string etag;
    };
    std::map<std::string, Reply> replies;
    bool offline = false;
    std::mutex mtx;
    std::vector<std::string> urls;
    std::vector<net::HttpValidators> validators;

    FakeApi() {
        replies[kQwenSearch] = {200, Fixture("search_qwen3.5-4b.json"), ""};
        replies[kQwenInfo] = {200, Fixture("info_qwen3.5-4b.json"), kQwenEtag};
    }

    Fetcher AsFetcher() {
        return [this](const std::string& url, const net::HttpValidators& stored,
                      const std::function<bool()>& stop) {
            {
                std::lock_guard<std::mutex> lock(mtx);
                urls.push_back(url);
                validators.push_back(stored);
            }
            if (stop()) throw std::runtime_error("aborted by caller");
            if (offline) throw std::runtime_error("Could not resolve host: huggingface.co");
            const auto it = replies.find(url);
            if (it == replies.end()) return Fetched{404, "{\"error\":\"not found\"}", {}};
            Fetched fetched{it->second.status, it->second.body, {}};
            fetched.validators.etag = it->second.etag;
            if (!stored.etag.empty() && stored.etag == it->second.etag) {
                fetched.status = 304;
                fetched.body.clear();
            }
            return fetched;
        };
    }
    std::size_t Count() {
        std::lock_guard<std::mutex> lock(mtx);
        return urls.size();
    }
};

struct Harness {
    testing::TempDir dir;
    std::int64_t now = 1'800'000'000;
    std::filesystem::path Store() const { return dir.path() / kStoreFileName; }
    std::unique_ptr<HuggingFaceCatalog> Make(FakeApi& api, bool stored = true) {
        return std::make_unique<HuggingFaceCatalog>(Settings{}, stored ? Store() : std::filesystem::path{},
                                                    api.AsFetcher(), [this] { return now; });
    }
};

llm::MetadataQuery Query(std::string artifact, std::string model = "local-alias") {
    llm::MetadataQuery query;
    query.model_id = std::move(model);
    query.backend = "openai";
    query.provider_name = "local";
    query.artifact = std::move(artifact);
    return query;
}

llm::MetadataResult Ask(const HuggingFaceCatalog& catalog, const std::string& artifact) {
    return catalog.Lookup(Query(artifact), llm::MetadataMatch::Full);
}

constexpr std::int64_t kWeek = 7 * 24 * 3600;

}  // namespace

TEST_CASE("huggingface catalog: a query without an artifact is a final miss, asking nothing",
          "[metadata_huggingface][catalog][invariant]") {
    // A platform's model id (gpt-4o, an alias) is no repository name.
    Harness harness;
    FakeApi api;
    const auto catalog = harness.Make(api);
    const auto result = catalog->Lookup(Query("", "gpt-4o"), llm::MetadataMatch::Substring);
    CHECK_FALSE(result.answer.has_value());
    CHECK_FALSE(result.unavailable);
    // Nor one that reduces to nothing searchable.
    CHECK_FALSE(Ask(*catalog, "bad name!").answer.has_value());
    CHECK(api.Count() == 0);
    CHECK_FALSE(std::filesystem::exists(harness.Store()));
}

TEST_CASE("huggingface catalog: the upstream's template answers, once, and is stored",
          "[metadata_huggingface][catalog]") {
    Harness harness;
    FakeApi api;
    minimal::testing::LogCapture log;
    {
        const auto catalog = harness.Make(api);
        // Nothing at construction.
        CHECK(api.Count() == 0);
        const auto result = Ask(*catalog, "Qwen3.5-4B-IQ4_XS");
        REQUIRE(result.answer.has_value());
        CHECK(result.answer->thinking_toggle);
        CHECK(result.answer->efforts.empty());
        CHECK_FALSE(result.answer->context_window_tokens.has_value());
        CHECK_FALSE(result.answer->max_tokens.has_value());
        CHECK(llm::MetadataEffortLadder(*result.answer) == Efforts{"none"});
        // One search (the upstream was on the first page) and its model info.
        REQUIRE(api.Count() == 2);
        CHECK(api.urls[0] == kQwenSearch);
        CHECK(api.urls[1] == kQwenInfo);
        CHECK(log.Count("'Qwen3.5-4B' is Qwen/Qwen3.5-4B: thinking can be switched off") == 1);

        // Another quantization of the same model: the same answer, no request.
        CHECK(Ask(*catalog, "Qwen3.5-4B-Q8_0").answer.has_value());
        CHECK(Ask(*catalog, "unsloth/Qwen3.5-4B-GGUF").answer.has_value());
        CHECK(api.Count() == 2);
    }
    // The next server run answers from the stored file.
    FakeApi later;
    const auto catalog = harness.Make(later);
    const auto result = Ask(*catalog, "Qwen3.5-4B-IQ4_XS");
    REQUIRE(result.answer.has_value());
    CHECK(result.answer->thinking_toggle);
    CHECK(later.Count() == 0);
}

TEST_CASE("huggingface catalog: an upstream crowded out of the first page is found by the base-only one",
          "[metadata_huggingface][catalog]") {
    Harness harness;
    FakeApi api;
    api.replies["https://huggingface.co/api/models?search=Hy-MT3-7B&sort=downloads&direction=-1"
                "&limit=100"] = {200, Fixture("search_hy-mt3-7b.json"), ""};
    api.replies["https://huggingface.co/api/models?search=Hy-MT3-7B&sort=downloads&direction=-1"
                "&limit=100&base_model_relation=base"] = {200, Fixture("search_hy-mt3-7b_base.json"), ""};
    api.replies["https://huggingface.co/api/models/tencent/Hy-MT3-7B?expand%5B%5D=config"] = {
        200, Fixture("info_hy-mt3-7b.json"), "W/\"hy\""};
    const auto catalog = harness.Make(api);
    // Found -- and its template says nothing about reasoning: a final miss,
    // stored like an answer.
    const auto result = Ask(*catalog, "Hy-MT3-7B-Q4_K_M");
    CHECK_FALSE(result.answer.has_value());
    CHECK_FALSE(result.unavailable);
    REQUIRE(api.Count() == 3);
    CHECK(api.urls[2] == "https://huggingface.co/api/models/tencent/Hy-MT3-7B?expand%5B%5D=config");
    CHECK_FALSE(Ask(*catalog, "Hy-MT3-7B-Q4_K_M").answer.has_value());
    CHECK(api.Count() == 3);
}

namespace {

constexpr const char* kNemoSearch =
    "https://huggingface.co/api/models?search=NemoChonk-Nano-95B-A7B-Preview&sort=downloads"
    "&direction=-1&limit=100";
constexpr const char* kNemoInfo =
    "https://huggingface.co/api/models/mistralai/NemoChonk-Nano-95B-A7B-Preview?expand%5B%5D=config";
constexpr const char* kNemoCopy =
    "https://huggingface.co/api/models/unsloth/NemoChonk-Nano-95B-A7B-Preview-GGUF"
    "?expand%5B%5D=gguf&expand%5B%5D=tags&expand%5B%5D=cardData";
constexpr const char* kNemoArtifact = "NemoChonk-Nano-95B-A7B-Preview-UD-Q4_K_XL";

// The copy's recorded model info with `edit` applied.
std::string NemoCopy(const std::function<void(json&)>& edit = {}) {
    json info = json::parse(Fixture("gguf_unsloth_nemochonk-nano-95b-a7b-preview-gguf.json"));
    if (edit) edit(info);
    return info.dump();
}

void AddNemo(FakeApi& api) {
    api.replies[kNemoSearch] = {200, Fixture("search_nemochonk-nano-95b-a7b-preview.json"), ""};
    api.replies[kNemoInfo] = {200, Fixture("info_nemochonk-nano-95b-a7b-preview.json"), "W/\"nemo\""};
    api.replies[kNemoCopy] = {200, NemoCopy(), "W/\"copy\""};
}

}  // namespace

TEST_CASE("huggingface catalog: Muse-Glimmer's ladder comes from its own template",
          "[metadata_huggingface][catalog]") {
    Harness harness;
    FakeApi api;
    api.replies["https://huggingface.co/api/models?search=Muse-Glimmer-1.5-30B&sort=downloads"
                "&direction=-1&limit=100"] = {200, Fixture("search_muse-glimmer-1.5-30b.json"), ""};
    api.replies["https://huggingface.co/api/models/meta-models/Muse-Glimmer-1.5-30B?expand%5B%5D=config"] = {
        200, Fixture("info_muse-glimmer-1.5-30b.json"), "W/\"muse\""};
    const auto catalog = harness.Make(api);
    // The user's file may be any copy's; the hint is reduced to the name.
    const auto result = Ask(*catalog, "Muse-Glimmer-1.5-30B-UD-Q4_K_XL.gguf");
    REQUIRE(result.answer.has_value());
    CHECK(result.answer->efforts == Efforts{"low", "medium", "high", "xhigh"});
    CHECK_FALSE(result.answer->thinking_toggle);
    // Its own template: no copy is asked.
    CHECK(api.Count() == 2);
}

TEST_CASE("huggingface catalog: an upstream without a template reads its GGUF copy's extracted metadata",
          "[metadata_huggingface][catalog][invariant]") {
    Harness harness;
    FakeApi api;
    AddNemo(api);
    minimal::testing::LogCapture log;
    {
        const auto catalog = harness.Make(api);
        const auto result = Ask(*catalog, kNemoArtifact);
        REQUIRE(result.answer.has_value());
        CHECK(result.answer->efforts == Efforts{"low", "high", "max"});
        CHECK_FALSE(result.answer->thinking_toggle);
        // The search, the upstream's model info (no template), the copy's
        // model info -- the copy taken from the search, no second one.
        REQUIRE(api.Count() == 3);
        CHECK(api.urls[0] == kNemoSearch);
        CHECK(api.urls[1] == kNemoInfo);
        CHECK(api.urls[2] == kNemoCopy);
        // Hugging Face's API only: never a model file, ranged or whole.
        for (const std::string& url : api.urls) {
            CHECK_THAT(url, Catch::Matchers::StartsWith("https://huggingface.co/api/models"));
            CHECK_THAT(url, !ContainsSubstring("/resolve/") && !ContainsSubstring(".gguf"));
        }
        CHECK(log.Count("'NemoChonk-Nano-95B-A7B-Preview' is mistralai/NemoChonk-Nano-95B-A7B-Preview "
                        "(its template from unsloth/NemoChonk-Nano-95B-A7B-Preview-GGUF): efforts "
                        "low/high/max") == 1);
    }
    // Stored, with where the template came from: the next run asks nothing.
    {
        FakeApi later;
        const auto catalog = harness.Make(later);
        const auto result = Ask(*catalog, kNemoArtifact);
        REQUIRE(result.answer.has_value());
        CHECK(result.answer->efforts == Efforts{"low", "high", "max"});
        CHECK(later.Count() == 0);
    }

    const auto catalog = harness.Make(api);
    // Stale: the upstream (still without a template) and the copy, each
    // conditional on its own ETag -- two 304s, the answer kept.
    harness.now += kWeek;
    const auto kept = Ask(*catalog, kNemoArtifact);
    REQUIRE(kept.answer.has_value());
    CHECK(kept.answer->efforts == Efforts{"low", "high", "max"});
    REQUIRE(api.Count() == 5);
    CHECK(api.urls[3] == kNemoInfo);
    CHECK(api.validators[3].etag == "W/\"nemo\"");
    CHECK(api.urls[4] == kNemoCopy);
    CHECK(api.validators[4].etag == "W/\"copy\"");
    harness.now += kWeek - 1;
    CHECK(Ask(*catalog, kNemoArtifact).answer.has_value());
    CHECK(api.Count() == 5);

    // The upstream changed, still without a template: the copy is checked on
    // its own ETag, not chosen afresh.
    harness.now += kWeek;
    api.replies[kNemoInfo].etag = "W/\"nemo2\"";
    const auto changed_upstream = Ask(*catalog, kNemoArtifact);
    REQUIRE(changed_upstream.answer.has_value());
    CHECK(changed_upstream.answer->efforts == Efforts{"low", "high", "max"});
    REQUIRE(api.Count() == 7);
    CHECK(api.urls[5] == kNemoInfo);
    CHECK(api.urls[6] == kNemoCopy);
    CHECK(api.validators[6].etag == "W/\"copy\"");

    // The copy's template changed: read again.
    harness.now += kWeek;
    api.replies[kNemoCopy] = {200, NemoCopy([](json& info) {
                                  info["gguf"]["chat_template"] =
                                      "{% if reasoning_effort in ['low', 'medium'] %}x{% endif %}";
                              }),
                              "W/\"copy2\""};
    const auto reread = Ask(*catalog, kNemoArtifact);
    REQUIRE(reread.answer.has_value());
    CHECK(reread.answer->efforts == Efforts{"low", "medium"});
    CHECK(api.Count() == 9);

    // A rate limit on the copy is trouble, not a miss: the stored answer
    // stands, however old.
    harness.now += kWeek;
    const FakeApi::Reply changed = api.replies[kNemoCopy];
    api.replies[kNemoCopy] = {429, "", ""};
    const auto limited = Ask(*catalog, kNemoArtifact);
    REQUIRE(limited.answer.has_value());
    CHECK(limited.answer->efforts == Efforts{"low", "medium"});
    CHECK(api.Count() == 11);
    api.replies[kNemoCopy] = changed;

    // The copy no longer calls itself a quantization of the upstream: its
    // template is not taken -- the search finds no other.
    harness.now += kWeek;
    api.replies[kNemoCopy] = {200, NemoCopy([](json& info) {
                                  info["tags"].push_back(
                                      "base_model:finetune:mistralai/NemoChonk-Nano-95B-A7B-Preview");
                              }),
                              "W/\"copy3\""};
    const auto disowned = Ask(*catalog, kNemoArtifact);
    CHECK_FALSE(disowned.answer.has_value());
    CHECK_FALSE(disowned.unavailable);
    REQUIRE(api.Count() == 15);  // upstream 304, copy, search, copy again
    CHECK(api.urls[13] == kNemoSearch);
    CHECK(api.urls[14] == kNemoCopy);
}

TEST_CASE("huggingface catalog: an upstream without a template and no GGUF copy of that name answers nothing",
          "[metadata_huggingface][catalog][invariant]") {
    Harness harness;
    FakeApi api;
    AddNemo(api);
    // Only the copies that are not it: a fine-tune of a copy, a renamed
    // "quantization" -- and the upstream.
    json page = json::parse(Fixture("search_nemochonk-nano-95b-a7b-preview.json"));
    json kept = json::array();
    for (const json& result : page) {
        const std::string id = result.at("id");
        if (id.rfind("mistralai/", 0) == 0 || id.rfind("Kujirachan/", 0) == 0) kept.push_back(result);
    }
    kept.push_back({{"id", "AtomicChat/NemoChonk-Nano-95B-A7B-Uncensored-GGUF"},
                    {"downloads", 1101982},
                    {"tags", {"gguf", "base_model:quantized:mistralai/NemoChonk-Nano-95B-A7B-Preview"}}});
    api.replies[kNemoSearch].body = kept.dump();
    minimal::testing::LogCapture log;
    const auto catalog = harness.Make(api);
    const auto result = Ask(*catalog, kNemoArtifact);
    CHECK_FALSE(result.answer.has_value());
    CHECK_FALSE(result.unavailable);
    CHECK(api.Count() == 2);  // the search and the upstream: no copy asked
    CHECK(log.Count("which has no chat template, nor a GGUF copy of that name") == 1);
    // A variant's own name is no upstream of that name: no guess.
    for (const char* only_base : {"", "&base_model_relation=base"}) {
        api.replies[std::string("https://huggingface.co/api/models?search=NemoChonk-Nano-95B-A7B-Uncensored"
                                "&sort=downloads&direction=-1&limit=100") +
                    only_base] = {200, json::array({kept.back()}).dump(), ""};
    }
    const auto variant = Ask(*catalog, "NemoChonk-Nano-95B-A7B-Uncensored-Q4_K_M");
    CHECK_FALSE(variant.answer.has_value());
    CHECK_FALSE(variant.unavailable);
}

TEST_CASE("huggingface catalog: answers stored by an older version are looked up again",
          "[metadata_huggingface][catalog]") {
    // An older reading of the same template (an unchanged repository's 304
    // would keep it): discarded, quietly.
    Harness harness;
    FakeApi api;
    std::filesystem::create_directories(harness.Store().parent_path());
    std::ofstream(harness.Store()) << json{
        {"version", 1},
        {"answers",
         {{"qwen3.5-4b",
           {{"name", "Qwen3.5-4B"}, {"repo", "Qwen/Qwen3.5-4B"}, {"etag", kQwenEtag},
            {"fetched_at", harness.now}, {"thinking_toggle", false}}}}}}
        .dump();
    minimal::testing::LogCapture log;
    const auto catalog = harness.Make(api);
    const auto result = Ask(*catalog, "Qwen3.5-4B-IQ4_XS");
    REQUIRE(result.answer.has_value());
    CHECK(result.answer->thinking_toggle);
    CHECK(api.Count() == 2);
    CHECK(api.validators[1].etag.empty());
    CHECK(log.Count("the stored answers are unreadable") == 0);
    CHECK(log.Count("from an older version") == 1);
}

TEST_CASE("huggingface catalog: gpt-oss and a model no repository is named after answer nothing",
          "[metadata_huggingface][catalog][invariant]") {
    Harness harness;
    FakeApi api;
    api.replies["https://huggingface.co/api/models?search=gpt-oss-20b&sort=downloads&direction=-1"
                "&limit=100"] = {200, R"([{"id": "openai/gpt-oss-20b", "downloads": 4734904}])", ""};
    api.replies["https://huggingface.co/api/models/openai/gpt-oss-20b?expand%5B%5D=config"] = {
        200, Fixture("info_gpt-oss-20b.json"), ""};
    // What the API answers a search that matches nothing.
    for (const char* only_base : {"", "&base_model_relation=base"}) {
        api.replies[std::string("https://huggingface.co/api/models?search=my-private-merge"
                                "&sort=downloads&direction=-1&limit=100") +
                    only_base] = {200, "[]", ""};
    }
    minimal::testing::LogCapture log;
    const auto catalog = harness.Make(api);

    // Its effort values are not in its template: no ladder, never a guess.
    const auto oss = Ask(*catalog, "gpt-oss-20b-mxfp4");
    CHECK_FALSE(oss.answer.has_value());
    CHECK_FALSE(oss.unavailable);
    REQUIRE(api.Count() == 2);  // looked up: the search and its model info
    CHECK(api.urls[1] == "https://huggingface.co/api/models/openai/gpt-oss-20b?expand%5B%5D=config");

    // Searched twice (all, then base-only), nothing of that name: final,
    // and remembered.
    const std::size_t before = api.Count();
    const auto unknown = Ask(*catalog, "my-private-merge-Q4_K_M");
    CHECK_FALSE(unknown.answer.has_value());
    CHECK_FALSE(unknown.unavailable);
    CHECK(api.Count() == before + 2);
    CHECK(log.Count("no Hugging Face repository is named 'my-private-merge'") == 1);
    CHECK_FALSE(Ask(*catalog, "my-private-merge-Q4_K_M").answer.has_value());
    CHECK(api.Count() == before + 2);

    // The next server run remembers both misses.
    FakeApi later;
    later.replies.clear();
    const auto next = harness.Make(later);
    CHECK_FALSE(Ask(*next, "my-private-merge-Q4_K_M").answer.has_value());
    CHECK_FALSE(Ask(*next, "gpt-oss-20b-mxfp4").answer.has_value());
    CHECK(later.Count() == 0);

    // Once stale it is searched for again: the repository may exist now.
    harness.now += kWeek;
    (void)Ask(*catalog, "my-private-merge-Q4_K_M");
    CHECK(api.Count() == before + 4);
}

TEST_CASE("huggingface catalog: what the API refuses or garbles is no answer yet, never a final miss",
          "[metadata_huggingface][catalog][invariant]") {
    // Only a search that answers, with nothing of that name, says there is
    // no repository.
    struct Case {
        const char* what;
        const char* url;
        FakeApi::Reply reply;
    };
    const std::string deep = std::string(100000, '[') + std::string(100000, ']');
    const std::vector<Case> cases = {
        {"a refused search", kQwenSearch, {401, "{}", ""}},
        {"a search timed out", kQwenSearch, {408, "", ""}},
        {"a redirected search", kQwenSearch, {302, "", ""}},
        {"a search that is not JSON", kQwenSearch, {200, "<html>busy</html>", ""}},
        {"a search nested too deeply", kQwenSearch, {200, deep, ""}},
        {"model info that is not JSON", kQwenInfo, {200, "{\"config\": ", ""}},
        {"model info timed out", kQwenInfo, {408, "", ""}},
        // Review (SP m59): JSON of the wrong shape read as an empty answer --
        // a search with no results, model info with no template.
        {"a search that is not a list", kQwenSearch, {200, "{\"error\": \"busy\"}", ""}},
        {"model info that is not an object", kQwenInfo, {200, "[]", ""}},
    };
    for (const auto& [what, url, reply] : cases) {
        CAPTURE(what);
        Harness harness;
        FakeApi api;
        // The base-only search finds nothing: only the case's own reply
        // decides between "unavailable" and "no repository".
        api.replies[kQwenBaseSearch] = {200, "[]", ""};
        api.replies[url] = reply;
        const auto catalog = harness.Make(api);
        const auto result = Ask(*catalog, "Qwen3.5-4B-IQ4_XS");
        CHECK_FALSE(result.answer.has_value());
        CHECK(result.unavailable);
        CHECK_FALSE(std::filesystem::exists(harness.Store()));
    }

    // A repository the search found that then answers "not there" (closed,
    // gone since): a final miss, looked up again once stale.
    Harness harness;
    FakeApi api;
    api.replies[kQwenInfo] = {401, "{}", ""};
    const auto catalog = harness.Make(api);
    const auto closed = Ask(*catalog, "Qwen3.5-4B-IQ4_XS");
    CHECK_FALSE(closed.answer.has_value());
    CHECK_FALSE(closed.unavailable);
}

TEST_CASE("huggingface catalog: a clock set back neither keeps an answer fresh nor the back-off on",
          "[metadata_huggingface][catalog]") {
    Harness harness;
    FakeApi api;
    const auto catalog = harness.Make(api);
    REQUIRE(Ask(*catalog, "Qwen3.5-4B-IQ4_XS").answer.has_value());
    REQUIRE(api.Count() == 2);
    // An answer from "the future" is checked now, not kept for a week past it.
    harness.now -= kWeek;
    CHECK(Ask(*catalog, "Qwen3.5-4B-IQ4_XS").answer.has_value());
    CHECK(api.Count() == 3);

    // A failure "in the future" does not hold the back-off on.
    api.offline = true;
    harness.now += kWeek;  // stale again
    CHECK(Ask(*catalog, "Qwen3.5-4B-IQ4_XS").answer.has_value());  // the stored one
    const std::size_t failed = api.Count();
    harness.now -= kWeek;
    api.offline = false;
    (void)Ask(*catalog, "Llama-3.2-1B-Instruct-Q6_K");
    CHECK(api.Count() > failed);
}

TEST_CASE("huggingface catalog: a stale answer is checked with its ETag, not looked up again",
          "[metadata_huggingface][catalog]") {
    Harness harness;
    FakeApi api;
    const auto catalog = harness.Make(api);
    REQUIRE(Ask(*catalog, "Qwen3.5-4B-IQ4_XS").answer.has_value());
    REQUIRE(api.Count() == 2);

    // Fresh: no request.
    harness.now += kWeek - 1;
    CHECK(Ask(*catalog, "Qwen3.5-4B-IQ4_XS").answer.has_value());
    CHECK(api.Count() == 2);

    // Stale: the repository's model info, conditional -- unchanged, a 304.
    harness.now += 1;
    CHECK(Ask(*catalog, "Qwen3.5-4B-IQ4_XS").answer.has_value());
    REQUIRE(api.Count() == 3);
    CHECK(api.urls[2] == kQwenInfo);
    CHECK(api.validators[2].etag == kQwenEtag);
    // ...which restarts its age.
    harness.now += kWeek - 1;
    CHECK(Ask(*catalog, "Qwen3.5-4B-IQ4_XS").answer.has_value());
    CHECK(api.Count() == 3);

    // A changed template is read again.
    harness.now += kWeek;
    api.replies[kQwenInfo] = {200, Fixture("info_llama-3.2-1b-instruct.json"), "W/\"v2\""};
    CHECK_FALSE(Ask(*catalog, "Qwen3.5-4B-IQ4_XS").answer.has_value());
    CHECK(api.Count() == 4);

    // A repository gone is searched for again.
    harness.now += kWeek;
    api.replies.erase(kQwenInfo);
    CHECK_FALSE(Ask(*catalog, "Qwen3.5-4B-IQ4_XS").answer.has_value());
    REQUIRE(api.Count() >= 6);
    CHECK(api.urls[5] == kQwenSearch);
}

TEST_CASE("huggingface catalog: offline is no answer yet, logged once, and not retried per model",
          "[metadata_huggingface][catalog][invariant]") {
    Harness harness;
    FakeApi api;
    api.offline = true;
    minimal::testing::LogCapture log;
    const auto catalog = harness.Make(api);

    // Not a final miss: the caller asks again once there may be data.
    const auto first = Ask(*catalog, "Qwen3.5-4B-IQ4_XS");
    CHECK_FALSE(first.answer.has_value());
    CHECK(first.unavailable);
    CHECK(Ask(*catalog, "Llama-3.2-1B-Instruct-Q6_K").unavailable);
    CHECK(api.Count() == 1);  // a listing of many models costs one attempt
    CHECK(log.Count("asking Hugging Face failed") == 1);

    // Past the back-off it tries again, and says nothing new.
    harness.now += kRetryAfterFailure.count();
    CHECK(Ask(*catalog, "Qwen3.5-4B-IQ4_XS").unavailable);
    CHECK(api.Count() == 2);
    CHECK(log.Count("asking Hugging Face failed") == 1);

    // Back online: answers.
    api.offline = false;
    harness.now += kRetryAfterFailure.count();
    CHECK(Ask(*catalog, "Qwen3.5-4B-IQ4_XS").answer.has_value());
}

TEST_CASE("huggingface catalog: a rate limit or server error keeps a stale answer in force",
          "[metadata_huggingface][catalog]") {
    Harness harness;
    FakeApi api;
    const auto catalog = harness.Make(api);
    REQUIRE(Ask(*catalog, "Qwen3.5-4B-IQ4_XS").answer.has_value());

    harness.now += kWeek;
    for (const int status : {429, 503}) {
        CAPTURE(status);
        api.replies[kQwenInfo].status = status;
        api.replies[kQwenInfo].etag.clear();  // no 304 for it
        const std::size_t before = api.Count();
        const auto result = Ask(*catalog, "Qwen3.5-4B-IQ4_XS");
        CHECK(api.Count() == before + 1);  // asked, and refused
        CHECK(result.answer.has_value());  // the stored answer, however old
        CHECK_FALSE(result.unavailable);
        // Backing off: answered from it again, without asking.
        CHECK(Ask(*catalog, "Qwen3.5-4B-IQ4_XS").answer.has_value());
        CHECK(api.Count() == before + 1);
        harness.now += kRetryAfterFailure.count();
    }
    // A model with nothing stored waits for data instead.
    Harness fresh;
    FakeApi limited;
    limited.replies[kQwenSearch].status = 429;
    const auto empty = fresh.Make(limited);
    const auto result = Ask(*empty, "Qwen3.5-4B-IQ4_XS");
    CHECK_FALSE(result.answer.has_value());
    CHECK(result.unavailable);
}

TEST_CASE("huggingface catalog: shutdown abandons the request in flight and stores nothing after",
          "[metadata_huggingface][catalog][invariant]") {
    Harness harness;
    FakeApi api;
    std::unique_ptr<HuggingFaceCatalog> catalog;
    std::thread shutter;
    // The search sees shutdown arrive and is abandoned (the transport's
    // abort); Shutdown waits for it, on its own thread.
    catalog = std::make_unique<HuggingFaceCatalog>(
        Settings{}, harness.Store(),
        [&](const std::string& url, const net::HttpValidators& stored,
            const std::function<bool()>& stop) -> Fetched {
            REQUIRE_FALSE(shutter.joinable());  // asked once: nothing after shutdown
            shutter = std::thread([&] { catalog->Shutdown(); });
            while (!stop()) std::this_thread::sleep_for(std::chrono::milliseconds(1));
            // A response that arrives anyway, whole: still not stored.
            return api.AsFetcher()(url, stored, [] { return false; });
        },
        [&] { return harness.now; });
    const auto result = Ask(*catalog, "Qwen3.5-4B-IQ4_XS");
    shutter.join();
    CHECK_FALSE(result.answer.has_value());
    CHECK(result.unavailable);
    CHECK_FALSE(std::filesystem::exists(harness.Store()));

    CHECK(api.Count() == 1);  // the search answered, and no more was asked

    // After it, nothing is asked.
    FakeApi quiet;
    const auto after = harness.Make(quiet);
    after->Shutdown();
    CHECK(Ask(*after, "Qwen3.5-4B-IQ4_XS").unavailable);
    CHECK(quiet.Count() == 0);
}

TEST_CASE("huggingface catalog: a lookup on the network is a pending task the server's cancel aborts",
          "[metadata_huggingface][catalog][shutdown]") {
    // Regression: the lookup's thread may be one the exit joins BEFORE the
    // plugins shut down, so only the pending tasks' cancel reaches it there;
    // without a task the request ran out its fetch_timeout. The real
    // transport, against a server that accepts the request and never answers.
    using namespace std::chrono_literals;
    Harness harness;
    lifetime::PendingTasks tasks;
    test::SilentHttpServer stalled;
    const Fetcher transport = HttpFetcher(60s);  // far past the waits below
    const auto catalog = std::make_unique<HuggingFaceCatalog>(
        Settings{}, harness.Store(),
        [&](const std::string&, const net::HttpValidators& stored,
            const std::function<bool()>& stop) { return transport(stalled.url(), stored, stop); },
        [&] { return harness.now; }, &tasks);
    // The lookup thread asserts nothing: it records, and is joined first.
    std::atomic<bool> done{false};
    llm::MetadataResult result;
    std::thread lookup([&] {
        result = Ask(*catalog, "Qwen3.5-4B-IQ4_XS");
        done = true;
    });
    const bool in_flight = stalled.AcceptRequest(10s);
    const auto pending = tasks.Snapshot();
    tasks.CancelAll();  // the exit's cancel -- not Shutdown -- ends it
    bool stopped = false;
    for (int i = 0; i < 2000 && !stopped; ++i) {  // up to ~10 s, well inside the 60 s timeout
        stopped = done.load();
        if (!stopped) std::this_thread::sleep_for(5ms);
    }
    lookup.join();
    REQUIRE(in_flight);
    REQUIRE(pending.size() == 1);
    CHECK(pending[0].name == "metadata-huggingface: model lookup");
    // Model metadata: it shows as such, and does not hold the server.
    CHECK(pending[0].kind == lifetime::PendingTaskKind::kModelMetadata);
    CHECK(stopped);
    CHECK(tasks.Count() == 0);
    CHECK_FALSE(result.answer.has_value());
    CHECK(result.unavailable);
    CHECK_FALSE(std::filesystem::exists(harness.Store()));
}

TEST_CASE("huggingface catalog: a damaged stored file or entry is looked up again",
          "[metadata_huggingface][catalog]") {
    Harness harness;
    FakeApi api;
    std::filesystem::create_directories(harness.Store().parent_path());
    {
        std::ofstream(harness.Store()) << "{not json";
        minimal::testing::LogCapture log;
        const auto catalog = harness.Make(api);
        CHECK(Ask(*catalog, "Qwen3.5-4B-IQ4_XS").answer.has_value());
        CHECK(log.Count("the stored answers are unreadable") == 1);
        CHECK(api.Count() == 2);
    }
    // An entry naming a repository no API path can hold, a validator with a
    // control character, a time in the future: none is trusted.
    std::ofstream(harness.Store()) << json{
        {"version", 2},
        {"answers",
         {{"qwen3.5-4b",
           {{"name", "Qwen3.5-4B"}, {"repo", "../../etc"}, {"fetched_at", harness.now},
            {"thinking_toggle", true}}},
          {"llama-3.2-1b-instruct",
           {{"name", "Llama-3.2-1B-Instruct"}, {"repo", "meta-llama/Llama-3.2-1B-Instruct"},
            {"etag", "a\nb"}, {"fetched_at", harness.now + kWeek}, {"thinking_toggle", true}}}}}}
        .dump();
    FakeApi again;
    again.replies["https://huggingface.co/api/models/meta-llama/Llama-3.2-1B-Instruct"
                  "?expand%5B%5D=config"] = {200, Fixture("info_llama-3.2-1b-instruct.json"), ""};
    const auto catalog = harness.Make(again);
    // The bad repository: dropped, so looked up afresh.
    CHECK(Ask(*catalog, "Qwen3.5-4B-IQ4_XS").answer.has_value());
    REQUIRE(again.Count() == 2);
    CHECK(again.urls[0] == kQwenSearch);
    // The future time reads as ancient: its repository is checked now (no
    // search), without the damaged ETag.
    CHECK_FALSE(Ask(*catalog, "Llama-3.2-1B-Instruct-Q6_K").answer.has_value());
    REQUIRE(again.Count() == 3);
    CHECK(again.urls[2] ==
          "https://huggingface.co/api/models/meta-llama/Llama-3.2-1B-Instruct?expand%5B%5D=config");
    CHECK(again.validators[2].etag.empty());

    // One entry of the wrong shape costs only itself.
    std::ofstream(harness.Store()) << json{
        {"version", 2},
        {"answers",
         {{"qwen3.5-4b", {{"name", 7}}},
          {"llama-3.2-1b-instruct",
           {{"name", "Llama-3.2-1B-Instruct"}, {"repo", ""}, {"fetched_at", harness.now},
            {"thinking_toggle", true}}}}}}
        .dump();
    FakeApi third;
    const auto reread = harness.Make(third);
    // A repository-less entry carries no facts, whatever it says.
    const auto llama = Ask(*reread, "Llama-3.2-1B-Instruct-Q6_K");
    CHECK_FALSE(llama.answer.has_value());
    CHECK_FALSE(llama.unavailable);
    CHECK(third.Count() == 0);
}

TEST_CASE("huggingface catalog: a stored entry named twice is the second, wherever the version is",
          "[metadata_huggingface][catalog]") {
    // Read entry by entry as the file is parsed, then judged as the whole
    // document: the version after the answers still decides, and a repeated
    // name or answers member is the later one's, as a DOM has it.
    Harness harness;
    std::filesystem::create_directories(harness.Store().parent_path());
    const std::string answer =
        json{{"name", "Qwen3.5-4B"}, {"repo", "Qwen/Qwen3.5-4B"}, {"etag", kQwenEtag},
             {"template_repo", "Qwen/Qwen3.5-4B"}, {"fetched_at", harness.now},
             {"thinking_toggle", true}}
            .dump();
    const auto lookups = [&](const std::string& text) {
        std::ofstream(harness.Store()) << text;
        FakeApi api;
        const auto catalog = harness.Make(api);
        CHECK(Ask(*catalog, "Qwen3.5-4B-IQ4_XS").answer.has_value());
        return api.Count();
    };
    std::string text = R"({"answers": {"qwen3.5-4b": )";
    text += answer;
    text += R"(}, "version": 2})";
    CHECK(lookups(text) == 0);
    text = R"({"answers": {"qwen3.5-4b": 5, "qwen3.5-4b": )";
    text += answer;
    text += R"(}, "version": 2})";
    CHECK(lookups(text) == 0);
    text = R"({"answers": {"qwen3.5-4b": )";
    text += answer;
    text += R"(, "qwen3.5-4b": [1]}, "version": 2})";
    CHECK(lookups(text) == 2);
    text = R"({"answers": {"qwen3.5-4b": )";
    text += answer;
    text += R"(}, "answers": {}, "version": 2})";
    CHECK(lookups(text) == 2);
    text = R"({"answers": {"qwen3.5-4b": )";
    text += answer;
    text += R"(}, "version": 1})";
    CHECK(lookups(text) == 2);
    // Entries anywhere but the root's answers object are no answers.
    text = R"({"version": 2, "answers": {}, "other": {"qwen3.5-4b": )";
    text += answer;
    text += "}}";
    CHECK(lookups(text) == 2);
}

TEST_CASE("huggingface catalog: without storage it answers from memory",
          "[metadata_huggingface][catalog]") {
    Harness harness;
    FakeApi api;
    const auto catalog = harness.Make(api, /*stored=*/false);
    CHECK(Ask(*catalog, "Qwen3.5-4B-IQ4_XS").answer.has_value());
    CHECK(Ask(*catalog, "Qwen3.5-4B-IQ4_XS").answer.has_value());
    CHECK(api.Count() == 2);
}

// --- live (opt-in) ------------------------------------------------------------

TEST_CASE("live huggingface catalog finds a well-known model's upstream and template",
          "[metadata_huggingface][live]") {
    const char* live = std::getenv("MINIMAL_LIVE_HUGGINGFACE");
    if (live == nullptr || std::string(live) != "1") {
        SKIP("set MINIMAL_LIVE_HUGGINGFACE=1 -- no live Hugging Face to talk to");
    }
    HuggingFaceCatalog catalog(Settings{}, {}, HttpFetcher(std::chrono::seconds(30)));
    // Qwen3's template switches thinking off; Llama 3.2's has no switch.
    const auto qwen = catalog.Lookup(Query("Qwen3-8B-Q4_K_M"), llm::MetadataMatch::Full);
    REQUIRE(qwen.answer.has_value());
    CHECK(qwen.answer->thinking_toggle);
    const auto llama =
        catalog.Lookup(Query("Llama-3.2-1B-Instruct-UD-Q6_K_XL"), llm::MetadataMatch::Full);
    CHECK_FALSE(llama.answer.has_value());
    CHECK_FALSE(llama.unavailable);
}

TEST_CASE("huggingface catalog: a stored file past the bound keeps the newest answers",
          "[metadata_huggingface][catalog][regression]") {
    // The bound was applied one oldest entry at a time, rescanning the whole
    // map for each: a file holding far more than the bound stalled the first
    // store with both locks held. Now it is cut once, on load.
    Harness harness;
    FakeApi api;
    std::filesystem::create_directories(harness.Store().parent_path());
    const std::size_t stored = kMaxStoredAnswers + 10;
    json answers = json::object();
    for (std::size_t i = 0; i < stored; ++i) {
        const std::string name = "Model-" + std::to_string(i);
        answers["model-" + std::to_string(i)] = {
            {"name", name},
            {"repo", ""},
            {"fetched_at", harness.now - static_cast<std::int64_t>(stored - i)}};
    }
    std::ofstream(harness.Store()) << json{{"version", 2}, {"answers", answers}}.dump();
    {
        const auto catalog = harness.Make(api);
        REQUIRE(Ask(*catalog, "Qwen3.5-4B-IQ4_XS").answer.has_value());  // stores
    }
    std::ifstream in(harness.Store());
    const json record = json::parse(in);
    const auto& kept = record.at("answers");
    CHECK(kept.size() == kMaxStoredAnswers);
    CHECK(kept.contains("qwen3.5-4b"));
    CHECK_FALSE(kept.contains("model-0"));
    CHECK_FALSE(kept.contains("model-10"));
    CHECK(kept.contains("model-11"));
}

TEST_CASE("huggingface: a long alias chain resolves, and an oversized template says nothing",
          "[metadata_huggingface][regression]") {
    // Aliases set in reverse order: the fixed-point scan took one pass per
    // link, each over every alias.
    std::string chat_template;
    constexpr int kLinks = 2000;
    for (int i = kLinks; i > 0; --i) {
        chat_template += "{% set a" + std::to_string(i) + " = " +
                         (i == 1 ? std::string("reasoning_effort") : "a" + std::to_string(i - 1)) +
                         " %}";
    }
    chat_template += "{% if a" + std::to_string(kLinks) + " == 'low' %}x{% elif a" +
                     std::to_string(kLinks) + " == 'high' %}y{% endif %}";
    CHECK(AnalyzeChatTemplate(chat_template).efforts == std::vector<std::string>{"low", "high"});

    std::string huge = "{% if enable_thinking %}x{% endif %}";
    huge += std::string(kMaxTemplateBytes, ' ');
    CHECK(AnalyzeChatTemplate(huge) == TemplateFacts{});
}
