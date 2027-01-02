// The "structured" compaction strategy: the record_summary tool call, its
// schema and template (the prompt file's frontmatter, the built-in when it
// has none), the per-preset prompt, the reload, and the fallbacks. The shared
// half (cut selection, request shape, refusal chain) is compact_messages' and
// is only re-asserted here where the two could drift.

#include <catch2/catch_test_macros.hpp>
#include <catch2/matchers/catch_matchers_string.hpp>
#include <nlohmann/json.hpp>

#include <algorithm>
#include <chrono>
#include <filesystem>
#include <fstream>
#include <memory>
#include <utility>
#include <vector>

#include "fakes.hpp"
#include "log_capture.hpp"
#include "minimal/agent/agent_preset.hpp"
#include "minimal/agent/compaction_strategy.hpp"
#include "minimal/common/read_file.hpp"
#include "minimal/testing/temp_dir.hpp"
#include "structured_compaction.hpp"
#include "structured_prompt.hpp"

using namespace minimal;
using namespace minimal::agent;
using namespace minimal::compaction_structured;
using namespace minimal::testing;

namespace {

llm::Message LocalUserText(const std::string& text) {
    return llm::Message{llm::Role::User, {llm::TextBlock{text}}};
}

// The tool-call response a conforming summarizer returns: one record_summary
// call carrying the schema fields as its input.
llm::ChatResponse SummaryResponse(nlohmann::json input) {
    llm::ChatResponse response;
    response.content.push_back(llm::ToolUseBlock{"sum1", "record_summary", std::move(input)});
    response.stop_reason = llm::StopReason::ToolUse;
    response.usage.input_tokens = 10;
    response.usage.output_tokens = 5;
    return response;
}

// A JSON array of `items`, spelled out: a one-element braced list is not
// reliably an array across compilers.
nlohmann::json Arr(std::initializer_list<nlohmann::json> items) {
    return nlohmann::json(std::vector<nlohmann::json>(items));
}

// One `important` entry.
nlohmann::json Item(const std::string& name, const std::string& why, const std::string& how) {
    return nlohmann::json{{"name", name}, {"why", why}, {"how", how}};
}

// A call input of the built-in schema's shape: every field, "nothing to say"
// in each, with `fields` over them.
nlohmann::json Full(const nlohmann::json& fields = nlohmann::json::object()) {
    nlohmann::json input{{"current_task", ""},
                         {"user_instructions", nlohmann::json::array()},
                         {"done", nlohmann::json::array()},
                         {"next_steps", nlohmann::json::array()},
                         {"topics", nlohmann::json::array()},
                         {"important", nlohmann::json::array()},
                         {"lessons", nlohmann::json::array()},
                         {"future_tasks", nlohmann::json::array()}};
    input.update(fields);
    return input;
}

// The built-in prompt with the strategy's own instruction as its body.
const StructuredPrompt& Default() {
    static const auto prompt = MakeDefaultPrompt("STRUCTURED PROMPT");
    return *prompt;
}

StructuredPrompt Parse(const std::string& text) {
    std::vector<std::string> ignored;
    return ParseStructuredPrompt(text, ignored);
}

agent::CompactionRequest Params(std::optional<std::int64_t> context_tokens = std::nullopt) {
    agent::CompactionRequest params;
    params.model_name = "model-x";
    params.compression_prompt = "THE PROMPT";
    params.context_tokens = context_tokens;
    return params;
}

// One tool-call cycle plus an assistant turn: enough history that the
// pass-through assertions are about tool blocks actually present.
std::vector<llm::Message> MixedHistory() {
    std::vector<llm::Message> messages;
    messages.push_back(UserText("read the file for me"));
    messages.push_back(llm::Message{llm::Role::Assistant,
                                    {llm::ToolUseBlock{"tu1", "read",
                                                       nlohmann::json{{"path", "a.txt"}}}}});
    messages.push_back(llm::Message{
        llm::Role::User, {llm::ToolResultBlock{"tu1", {llm::TextBlock{"file contents"}}, false}}});
    messages.push_back(llm::Message{llm::Role::Assistant, {llm::TextBlock{"here you go"}}});
    return messages;
}

const llm::ChatRequest& SingleRequest(const FakeLlmProvider& provider) {
    REQUIRE(provider.requests().size() == 1);
    return provider.requests().front();
}

// A copy: the result is often a temporary.
std::string SummaryText(const std::optional<CompactionResult>& result) {
    REQUIRE(result.has_value());
    return std::get<llm::TextBlock>(result->summary_message.content.front()).text;
}

// --- the renderer the built-in template replaced ------------------------------
//
// RenderStructuredSummary and its parse as they were before the template, kept
// here as the oracle the built-in template must match byte for byte, for the
// well-formed inputs a strict schema admits: a blank string was empty, a blank
// list item no entry, an `important` entry's blank how no suffix, and one
// with a blank name or why no entry.

struct OldImportant {
    std::string name, why, how;
};

struct OldSummary {
    std::string current_task;
    std::vector<std::string> user_instructions, done, next_steps, topics;
    std::vector<OldImportant> important;
    std::vector<std::string> lessons, future_tasks;
};

std::string OldSection(std::string_view title) { return "## " + std::string(title) + "\n"; }

void OldList(std::string& out, std::string_view title, const std::vector<std::string>& items) {
    if (items.empty()) return;
    out += OldSection(title);
    for (const auto& item : items) out += "- " + item + "\n";
}

std::string OldRender(const OldSummary& summary) {
    std::string out(kSummaryFraming);
    out += OldSection("Current task");
    out += (summary.current_task.empty() ? "(current task: not reported)" : summary.current_task) +
           "\n";
    OldList(out, "User instructions", summary.user_instructions);
    OldList(out, "Done", summary.done);
    OldList(out, "Next steps", summary.next_steps);
    OldList(out, "Topics", summary.topics);
    if (!summary.important.empty()) {
        out += OldSection("Important");
        for (const auto& item : summary.important) {
            out += "- " + item.name + " -- " + item.why;
            if (!item.how.empty()) out += " (how: " + item.how + ")";
            out += "\n";
        }
    }
    OldList(out, "Lessons", summary.lessons);
    OldList(out, "Future tasks", summary.future_tasks);
    return out;
}

std::vector<std::string> OldStrings(const nlohmann::json& items) {
    std::vector<std::string> out;
    for (const auto& item : items) {
        if (!IsBlank(item.get<std::string>())) out.push_back(item.get<std::string>());
    }
    return out;
}

OldSummary OldParse(const nlohmann::json& input) {
    OldSummary summary;
    const auto& task = input.at("current_task").get_ref<const std::string&>();
    summary.current_task = IsBlank(task) ? std::string() : task;
    summary.user_instructions = OldStrings(input.at("user_instructions"));
    summary.done = OldStrings(input.at("done"));
    summary.next_steps = OldStrings(input.at("next_steps"));
    summary.topics = OldStrings(input.at("topics"));
    for (const auto& item : input.at("important")) {
        // The old renderer skipped an entry with a blank name or why.
        if (IsBlank(item.at("name").get<std::string>()) ||
            IsBlank(item.at("why").get<std::string>())) {
            continue;
        }
        const auto how = item.at("how").get<std::string>();
        summary.important.push_back(OldImportant{item.at("name").get<std::string>(),
                                                 item.at("why").get<std::string>(),
                                                 IsBlank(how) ? std::string() : how});
    }
    summary.lessons = OldStrings(input.at("lessons"));
    summary.future_tasks = OldStrings(input.at("future_tasks"));
    return summary;
}

// What the built-in renders of a call's input, as compact_messages_structured
// hands it to the template.
std::string NewRender(const nlohmann::json& input) {
    return Default().render.Render(NormalizeSummary(input));
}

// Sets the file's mtime apart from its last reading: the store re-reads a
// file by its stamp, and two writes within one clock tick of the same size
// would otherwise look unchanged.
void Write(const std::filesystem::path& path, const std::string& text, int tick) {
    std::ofstream(path, std::ios::trunc) << text;
    std::filesystem::last_write_time(
        path, std::filesystem::file_time_type::clock::now() + std::chrono::seconds(tick));
}

const std::string kCustomPrompt =
    "---\n"
    "description: Record the gist of the conversation.\n"
    "schema:\n"
    "  type: object\n"
    "  additionalProperties: false\n"
    "  required: [goal, state, files]\n"
    "  properties:\n"
    "    goal: {type: string}\n"
    "    state: {type: string, enum: [working, blocked, done]}\n"
    "    files:\n"
    "      type: array\n"
    "      items:\n"
    "        type: object\n"
    "        additionalProperties: false\n"
    "        required: [path, note]\n"
    "        properties:\n"
    "          path: {type: string}\n"
    "          note: {type: string}\n"
    "render: |\n"
    "  GOAL ({{ upper(state) }}): {{ goal }}\n"
    "  {% for file in files %}* {{ file.path }}: {{ file.note }}\n"
    "  {% endfor -%}\n"
    "---\n"
    "Record the goal, the state and the files.\n";

}  // namespace

// --- the built-in rendering, byte for byte ----------------------------------

TEST_CASE("structured: the built-in template renders exactly what the old renderer did",
          "[structured][render][golden]") {
    const std::vector<nlohmann::json> inputs = {
        // Every section, several entries, a how and a missing how.
        Full({{"current_task", "refactoring the compactor"},
              {"user_instructions", Arr({"never commit", "ask before deleting"})},
              {"done", Arr({"wrote src/compactor.cpp", "ran the tests: 3 failed"})},
              {"next_steps", Arr({"fix the 3 failures"})},
              {"topics", Arr({"compaction", "the cache issue"})},
              {"important", Arr({Item("src/compactor.cpp", "the code under change",
                                      "keep the refusal chain intact"),
                                 Item("compaction", "the topic", "")})},
              {"lessons", Arr({"the loop is worker-thread-only"})},
              {"future_tasks", Arr({"port to the client"})}}),
        // The task alone.
        Full({{"current_task", "the task"}}),
        // No task: the marker, then what there is.
        Full({{"current_task", "  \n"}, {"done", Arr({"something finished"})}}),
        // Blank items are no entries; a blank how no suffix.
        Full({{"current_task", "t"},
              {"done", Arr({" ", "kept", ""})},
              {"important", Arr({Item("b.txt", "named", " ")})}}),
        // An entry without a name or a why is left out, and the section with
        // it when none is left.
        Full({{"current_task", "t"},
              {"important", Arr({Item("", "no name", "h"), Item("kept", "why", ""),
                                 Item("no why", " ", "")})}}),
        Full({{"current_task", "t"},
              {"important", Arr({Item(" ", "no name", ""), Item("no why", "", "h")})},
              {"lessons", Arr({"l"})}}),
        // Template syntax, Markdown and non-ASCII in values are text.
        Full({{"current_task", "render {{ current_task }} and {% if x %} literally"},
              {"topics", Arr({"## not a heading", "{# not a comment #}", "ünïcödé — ✓"})},
              {"lessons", Arr({"a\nmulti-line\nentry"})}}),
    };
    for (const auto& input : inputs) {
        CAPTURE(input.dump());
        CHECK(NewRender(input) == OldRender(OldParse(input)));
    }

    // And one pinned as text, independent of the oracle.
    CHECK(NewRender(inputs[1]) == std::string(kSummaryFraming) + "## Current task\nthe task\n");
    CHECK(NewRender(inputs[5]) ==
          std::string(kSummaryFraming) + "## Current task\nt\n## Lessons\n- l\n");
    CHECK(NewRender(Full({{"current_task", "t"},
                          {"important", Arr({Item("a", "b", "c")})},
                          {"future_tasks", Arr({"f"})}})) ==
          std::string(kSummaryFraming) +
              "## Current task\nt\n## Important\n- a -- b (how: c)\n## Future tasks\n- f\n");
}

TEST_CASE("structured: the bundled prompt's frontmatter is the built-in", "[structured]") {
    // The seeded file spells the built-in out as an editable example; the two
    // must not drift, or a fresh install renders differently from an old one.
    const auto read =
        common::ReadFile(std::filesystem::path(MINIMAL_BUNDLED_DIR) / "prompts" /
                         "compression-structured.md");
    REQUIRE(read.ok());
    std::vector<std::string> ignored;
    const StructuredPrompt bundled = ParseStructuredPrompt(read.contents, ignored);
    CHECK(ignored.empty());
    CHECK(bundled.tool.input_schema == DefaultRecordSummarySchema());
    CHECK(bundled.tool.description == DefaultRecordSummaryDescription());
    CHECK(bundled.render.source() == DefaultSummaryTemplate());
    CHECK(bundled.tool.strict);
    CHECK(bundled.instruction.starts_with("The harness is compacting"));
    CHECK(bundled.instruction.find("---") == std::string::npos);
}

TEST_CASE("structured: a file without frontmatter is the built-in with its body",
          "[structured]") {
    const StructuredPrompt plain = Parse("Call record_summary.\n");
    CHECK(plain.instruction == "Call record_summary.\n");
    CHECK(plain.tool.name == "record_summary");
    CHECK(plain.tool.input_schema == DefaultRecordSummarySchema());
    CHECK(plain.tool.description == DefaultRecordSummaryDescription());
    CHECK(plain.render.source() == DefaultSummaryTemplate());
    CHECK(plain.tool.strict);

    // A description alone keeps the built-in schema and rendering.
    const StructuredPrompt described = Parse("---\ndescription: Save it.\n---\nBody\n");
    CHECK(described.tool.description == "Save it.");
    CHECK(described.tool.input_schema == DefaultRecordSummarySchema());
    CHECK(described.render.source() == DefaultSummaryTemplate());
}

TEST_CASE("structured: a prompt file's frontmatter is checked when it is read", "[structured]") {
    // A schema that does not compile, one whose root is no object, a
    // template that does not compile (with its position), a schema without
    // its own render, wrong types.
    CHECK_THROWS_WITH(Parse("---\nschema: {type: strng}\nrender: x\n---\nb\n"),
                      Catch::Matchers::ContainsSubstring("not a valid JSON Schema"));
    CHECK_THROWS_WITH(Parse("---\nschema: {type: array}\nrender: x\n---\nb\n"),
                      Catch::Matchers::ContainsSubstring("type: object"));
    CHECK_THROWS_WITH(Parse("---\nrender: \"{% if x %}\"\n---\nb\n"),
                      Catch::Matchers::ContainsSubstring("render does not compile: 1:"));
    CHECK_THROWS_WITH(Parse("---\nschema: {type: object}\n---\nb\n"),
                      Catch::Matchers::ContainsSubstring("needs a render"));
    CHECK_THROWS_WITH(Parse("---\ndescription: [a]\n---\nb\n"),
                      Catch::Matchers::ContainsSubstring("description must be a string"));
    CHECK_THROWS_WITH(Parse("---\nschema: [a]\nrender: x\n---\nb\n"),
                      Catch::Matchers::ContainsSubstring("schema must be a map"));
    CHECK_THROWS(Parse("---\nunterminated: frontmatter\nb\n"));
    // A key given twice is not last-wins: which one meant is unknowable.
    CHECK_THROWS_WITH(Parse("---\ndescription: a\ndescription: b\n---\nb\n"),
                      Catch::Matchers::ContainsSubstring("'description' is given twice"));
    // An include would read a file: refused at compile.
    CHECK_THROWS_WITH(Parse("---\nrender: '{% include \"x\" %}'\n---\nb\n"),
                      Catch::Matchers::ContainsSubstring("include"));

    // A key it does not know is left out and named.
    std::vector<std::string> ignored;
    const auto prompt = ParseStructuredPrompt("---\nname: mine\n---\nBody\n", ignored);
    CHECK(ignored == std::vector<std::string>{"name"});
    CHECK(prompt.instruction == "Body\n");
}

TEST_CASE("structured: a schema is sent strict only when strict mode can take it",
          "[structured]") {
    const StructuredPrompt strict = Parse(kCustomPrompt);
    CHECK(strict.tool.strict);
    // Not every property required: enforced by validation, not decoding.
    const StructuredPrompt open = Parse(
        "---\nschema: {type: object, required: [goal], properties: {goal: {type: string}, "
        "extra: {type: string}}}\nrender: '{{ goal }}'\n---\nb\n");
    CHECK_FALSE(open.tool.strict);
    CHECK(open.tool.input_schema["required"] == nlohmann::json::array({"goal"}));

    // Logged once per schema: an edit of the rest does not say it again,
    // though it does change the declared tool.
    TempDir dir;
    const auto path = dir.path() / "compression-structured.md";
    const std::string schema =
        "schema: {type: object, required: [goal], properties: {goal: {type: string}, "
        "extra: {type: string}}}\nrender: '{{ goal }}'\n";
    Write(path, "---\n" + schema + "---\nb\n", 1);
    LogCapture log;
    PromptStore store(dir.path());
    CHECK_FALSE(store.Get({})->tool.strict);
    CHECK(log.Count("record_summary is sent non-strict") == 1);
    Write(path, "---\ndescription: Another.\n" + schema + "---\nb\n", 2);
    CHECK(store.Refresh().changed ==
          std::vector<std::string>{"record_summary description changed",
                                   "structured compaction prompt re-read"});
    CHECK(log.Count("record_summary is sent non-strict") == 1);
}

// --- the compaction ----------------------------------------------------------

TEST_CASE("compact_messages_structured reports the summarizer's usage", "[structured][billing]") {
    FakeLlmProvider provider;
    auto response = SummaryResponse(Full({{"current_task", "the task"}}));
    response.usage.input_tokens = 1200;
    response.usage.output_tokens = 80;
    provider.PushResponse(response);
    auto params = Params(1234);
    int calls = 0;
    std::int64_t input = 0;
    params.on_usage = [&](const llm::Usage& usage) {
        ++calls;
        input = usage.input_tokens;
    };
    REQUIRE(compact_messages_structured(MixedHistory(), provider, params, Default()).has_value());
    CHECK(calls == 1);
    CHECK(input == 1200);
}

TEST_CASE("compact_messages_structured sends the session prefix plus an instruction, with "
          "record_summary offered but not forced",
          "[structured]") {
    FakeLlmProvider provider;
    provider.PushResponse(SummaryResponse(Full({{"current_task", "the task"}})));

    auto params = Params(1234);
    params.session_id = "s1";
    params.system = "SESSION SYSTEM";
    params.tools = {llm::ToolDefinition{"read", "reads", nlohmann::json{{"type", "object"}}}};
    const auto result = compact_messages_structured(MixedHistory(), provider, params, Default());
    REQUIRE(result.has_value());
    CHECK(result->context_tokens_before == 1234);

    const auto& request = SingleRequest(provider);
    REQUIRE(request.system.has_value());
    CHECK(*request.system == "SESSION SYSTEM");
    // The session's tools plus record_summary, sorted -- a loop's own tools
    // already carry it and the array is left untouched.
    REQUIRE(request.tools.size() == 2);
    CHECK(request.tools[0].name == "read");
    CHECK(request.tools[1].name == "record_summary");
    CHECK(request.tools[1].strict);
    CHECK(request.tools[1].input_schema == DefaultRecordSummarySchema());
    // Offered, never forced: a forced tool_choice invalidates the messages
    // cache and is rejected outright by newer Claude models.
    CHECK(request.tool_choice.kind == llm::ToolChoiceKind::Auto);
    // Same sampling/routing passthrough contract as compact_messages.
    CHECK(request.model == "model-x");
    CHECK(request.session_id == "s1");
    CHECK(request.stream);

    // Raw pass-through of the WHOLE history, then one instruction message.
    const auto expected = MixedHistory();
    REQUIRE(request.messages.size() == expected.size() + 1);
    const auto* use = std::get_if<llm::ToolUseBlock>(&request.messages[1].content.front());
    REQUIRE(use != nullptr);
    CHECK(use->id == "tu1");
    // The prompt's body, verbatim.
    const auto& instruction = std::get<llm::TextBlock>(request.messages.back().content.front()).text;
    CHECK(instruction == "STRUCTURED PROMPT");
}

TEST_CASE("compact_messages_structured renders a call through the built-in template",
          "[structured][golden]") {
    const auto input = Full({{"current_task", "shipping structured compaction"},
                             {"done", Arr({"wrote the schema", "parsed the call"})},
                             {"next_steps", Arr({"run tests"})},
                             {"topics", Arr({"compaction"})},
                             {"important", Arr({Item("context_compactor.hpp",
                                                     "owns the shared half",
                                                     "read before touching the compactor")})},
                             {"lessons", Arr({"refusals must degrade"})},
                             {"future_tasks", Arr({"kv-cache reuse"})}});
    FakeLlmProvider provider;
    provider.PushResponse(SummaryResponse(input));

    const auto result = compact_messages_structured(MixedHistory(), provider, Params(50), Default());
    REQUIRE(result.has_value());
    CHECK(result->summary_message.role == llm::Role::User);
    CHECK(SummaryText(result) == OldRender(OldParse(input)));
}

TEST_CASE("compact_messages_structured: a custom schema and template, end to end",
          "[structured]") {
    const StructuredPrompt prompt = Parse(kCustomPrompt);
    FakeLlmProvider provider;
    provider.PushResponse(SummaryResponse(nlohmann::json{
        {"goal", "ship the {{ template }}"},
        {"state", "blocked"},
        {"files", Arr({nlohmann::json{{"path", "a.cpp"}, {"note", "half done"}},
                       nlohmann::json{{"path", "b.md"}, {"note", "todo"}}})}}));

    const auto result = compact_messages_structured(MixedHistory(), provider, Params(5), prompt);
    // The template's text, exactly: nothing it did not write is added, and
    // a value holding template syntax is inserted as text.
    CHECK(SummaryText(result) ==
          "GOAL (BLOCKED): ship the {{ template }}\n* a.cpp: half done\n* b.md: todo\n");

    const auto& request = SingleRequest(provider);
    REQUIRE(request.tools.size() == 1);
    CHECK(request.tools[0].description == "Record the gist of the conversation.");
    CHECK(request.tools[0].input_schema == prompt.tool.input_schema);
    CHECK(request.tools[0].strict);
    CHECK(std::get<llm::TextBlock>(request.messages.back().content.front()).text ==
          "Record the goal, the state and the files.\n");
}

TEST_CASE("compact_messages_structured: a call off its schema is kept as framed text",
          "[structured][invariant]") {
    // A refusal here re-fires next turn while occupancy climbs toward a hard
    // 400, and not every backend decodes strictly: the call is still the
    // model's summary.
    FakeLlmProvider provider;
    const nlohmann::json off_schema{{"current_task", "the task"},
                                    {"done", Arr({"good item", 42})},
                                    {"surprise", "field"}};
    provider.PushResponse(SummaryResponse(off_schema));

    LogCapture log;
    const auto result = compact_messages_structured(MixedHistory(), provider, Params(10), Default());
    const std::string text = SummaryText(result);
    CHECK(text.starts_with(kSummaryFraming));
    const auto kept = nlohmann::json::parse(text.substr(kSummaryFraming.size()));
    CHECK(kept == off_schema);
    CHECK(log.Count("does not match its schema") == 1);
}

TEST_CASE("compact_messages_structured: a template that fails is kept as framed text",
          "[structured][invariant]") {
    // A compaction never fails because of the template: an undefined variable
    // is an error at render, and the call's input is kept instead.
    const StructuredPrompt prompt =
        Parse("---\nrender: '{{ current_task }} / {{ no_such_field }}'\n---\nBody\n");
    FakeLlmProvider provider;
    provider.PushResponse(SummaryResponse(Full({{"current_task", "the task"}})));

    LogCapture log;
    const std::string text =
        SummaryText(compact_messages_structured(MixedHistory(), provider, Params(10), prompt));
    CHECK(text.starts_with(kSummaryFraming));
    // All of the call, normalized, and nothing else.
    CHECK(nlohmann::json::parse(text.substr(kSummaryFraming.size())) ==
          NormalizeSummary(Full({{"current_task", "the task"}})));
    CHECK(log.Count("the summary template failed") == 1);
    CHECK(log.Count("no_such_field") == 1);

    // One that renders only whitespace is no summary text either.
    const StructuredPrompt blank = Parse("---\nrender: '  {{ \"\" }}'\n---\nBody\n");
    FakeLlmProvider again;
    again.PushResponse(SummaryResponse(Full({{"current_task", "the task"}})));
    CHECK(SummaryText(compact_messages_structured(MixedHistory(), again, Params(10), blank))
              .starts_with(std::string(kSummaryFraming) + "{"));
}

TEST_CASE("compact_messages_structured: a call that carries no text is refused",
          "[structured][invariant]") {
    // A header skeleton must not replace half the conversation: every string
    // blank and every list empty, whatever the schema.
    for (const auto& empty :
         {nlohmann::json::object(), Full(),
          Full({{"current_task", "  "}, {"done", Arr({"", " \n"})}}),
          Full({{"important", Arr({Item(" ", "", "")})}})}) {
        CAPTURE(empty.dump());
        FakeLlmProvider provider;
        provider.PushResponse(SummaryResponse(empty));
        CHECK_FALSE(
            compact_messages_structured(MixedHistory(), provider, Params(10), Default()).has_value());
    }
    const StructuredPrompt custom = Parse(kCustomPrompt);
    FakeLlmProvider provider;
    provider.PushResponse(SummaryResponse(nlohmann::json{
        {"goal", ""}, {"state", "working"}, {"files", nlohmann::json::array()}}));
    // "working" is text: this one is not empty.
    CHECK(compact_messages_structured(MixedHistory(), provider, Params(10), custom).has_value());
}

TEST_CASE("structured: the summary's emptiness and normalization are generic", "[structured]") {
    CHECK(IsEmptySummary(nlohmann::json::object()));
    CHECK(IsEmptySummary(nlohmann::json{{"a", ""},
                                        {"b", Arr({" ", nullptr})},
                                        {"c", nlohmann::json{{"d", nullptr}, {"f", ""}}}}));
    CHECK_FALSE(IsEmptySummary(
        nlohmann::json{{"a", ""}, {"b", Arr({nlohmann::json{{"c", "x"}, {"d", ""}}})}}));
    // A number or a boolean is a value a custom schema summarizes with.
    CHECK_FALSE(IsEmptySummary(nlohmann::json{{"a", ""}, {"progress", 0}}));
    CHECK_FALSE(IsEmptySummary(nlohmann::json{{"a", ""}, {"c", nlohmann::json{{"blocked", false}}}}));

    const auto normalized = NormalizeSummary(nlohmann::json{
        {"text", " \t"},
        {"list", Arr({"", "kept", " ", 0, false})},
        {"objects", Arr({nlohmann::json{{"name", " "}, {"note", ""}},
                         nlohmann::json{{"name", " "}, {"n", 1}},
                         nlohmann::json{{"name", "n"}, {"n", 2}}})},
        {"nested", nlohmann::json{{"deep", Arr({"", "x"})}, {"k", "v"}}}});
    CHECK(normalized == nlohmann::json{{"text", ""},
                                       {"list", Arr({"kept", 0, false})},
                                       {"objects", Arr({nlohmann::json{{"name", ""}, {"n", 1}},
                                                        nlohmann::json{{"name", "n"}, {"n", 2}}})},
                                       {"nested", nlohmann::json{{"deep", Arr({"x"})}, {"k", "v"}}}});
}

TEST_CASE("compact_messages_structured without a structured prompt runs as free text",
          "[structured]") {
    FakeLlmProvider provider;
    provider.PushResponse(TextResponse("plain summary"));
    const auto result =
        compact_messages_structured(MixedHistory(), provider, Params(1), *MakeDefaultPrompt(""));
    REQUIRE(result.has_value());
    const auto& request = SingleRequest(provider);
    CHECK(request.tools.empty());
    CHECK(std::get<llm::TextBlock>(request.messages.back().content.front()).text == "THE PROMPT");
}

TEST_CASE("compact_messages_structured without a structured prompt takes a record_summary call",
          "[structured][regression]") {
    // The strategy declares record_summary whatever its instruction holds, so
    // a model may call it under the free-text prompt too; handing that
    // compaction to core's compact_messages refused the call, every turn.
    FakeLlmProvider provider;
    provider.PushResponse(SummaryResponse(Full({{"current_task", "the task"}})));
    auto params = Params(1);
    const auto prompt = MakeDefaultPrompt(" \n");
    params.tools = {prompt->tool};
    const auto result = compact_messages_structured(MixedHistory(), provider, params, *prompt);
    CHECK(SummaryText(result).find("## Current task\nthe task\n") != std::string::npos);
    const auto& request = SingleRequest(provider);
    CHECK(request.tools.size() == 1);
    const auto& instruction = std::get<llm::TextBlock>(request.messages.back().content.front()).text;
    CHECK(instruction.starts_with("THE PROMPT"));
}

TEST_CASE("compact_messages_structured leaves an already-offered record_summary alone",
          "[structured]") {
    FakeLlmProvider provider;
    provider.PushResponse(SummaryResponse(Full({{"current_task", "t"}})));
    auto params = Params(1);
    params.tools = {llm::ToolDefinition{"a", "", nlohmann::json::object()}, Default().tool};
    REQUIRE(compact_messages_structured(MixedHistory(), provider, params, Default()).has_value());
    const auto& request = SingleRequest(provider);
    REQUIRE(request.tools.size() == 2);
    CHECK(request.tools[1].name == "record_summary");
}

TEST_CASE("compact_messages_structured runs a custom prompt as free text", "[structured]") {
    FakeLlmProvider provider;
    provider.PushResponse(TextResponse("custom-shaped summary"));
    auto params = Params(1);
    params.custom_prompt = true;
    const auto result = compact_messages_structured(MixedHistory(), provider, params, Default());
    CHECK(SummaryText(result).ends_with("custom-shaped summary"));
    const auto& request = SingleRequest(provider);
    CHECK(request.tools.empty());
    const auto& instruction = std::get<llm::TextBlock>(request.messages.back().content.front()).text;
    CHECK(instruction.starts_with("THE PROMPT"));
}

TEST_CASE("compact_messages_structured takes a custom prompt's record_summary call",
          "[structured][regression]") {
    // The session's tools still offer record_summary under a custom prompt;
    // a model that calls it used to make every compaction refuse.
    FakeLlmProvider provider;
    provider.PushResponse(SummaryResponse(Full({{"current_task", "the task"}})));
    auto params = Params(1);
    params.custom_prompt = true;
    params.tools = {Default().tool};
    const auto result = compact_messages_structured(MixedHistory(), provider, params, Default());
    CHECK(SummaryText(result).find("## Current task\nthe task\n") != std::string::npos);
    // The custom prompt, not the strategy's instruction; the tools unchanged.
    const auto& request = SingleRequest(provider);
    CHECK(request.tools.size() == 1);
    const auto& instruction = std::get<llm::TextBlock>(request.messages.back().content.front()).text;
    CHECK(instruction.starts_with("THE PROMPT"));
}

TEST_CASE("compact_messages_structured: text beside another tool call is no summary",
          "[structured]") {
    FakeLlmProvider provider;
    llm::ChatResponse carrying_on;
    carrying_on.content.push_back(llm::TextBlock{"Let me read the file first."});
    carrying_on.content.push_back(llm::ToolUseBlock{"t1", "read", nlohmann::json::object()});
    carrying_on.stop_reason = llm::StopReason::ToolUse;
    provider.PushResponse(std::move(carrying_on));
    CHECK_FALSE(
        compact_messages_structured(MixedHistory(), provider, Params(10), Default()).has_value());
}

TEST_CASE("compact_messages_structured: unparseable tool-call arguments are refused",
          "[structured][invariant]") {
    FakeLlmProvider provider;
    llm::ChatResponse response;
    response.content.push_back(
        llm::ToolUseBlock{"sum1", "record_summary", nlohmann::json{}});  // not an object
    response.stop_reason = llm::StopReason::ToolUse;
    provider.PushResponse(std::move(response));

    CHECK_FALSE(
        compact_messages_structured(MixedHistory(), provider, Params(10), Default()).has_value());
}

TEST_CASE("compact_messages_structured: arguments the provider could not parse are named so",
          "[structured][regression]") {
    // The provider's placeholder {} read as a call with no usable fields.
    FakeLlmProvider provider;
    llm::ChatResponse response;
    llm::ToolUseBlock use{"sum1", "record_summary", nlohmann::json::object()};
    use.malformed_input = "the arguments were cut off";
    response.content.push_back(std::move(use));
    response.stop_reason = llm::StopReason::ToolUse;
    provider.PushResponse(std::move(response));

    LogCapture log;
    CHECK_FALSE(
        compact_messages_structured(MixedHistory(), provider, Params(10), Default()).has_value());
    CHECK(log.Count("arguments are malformed") == 1);
}

TEST_CASE("compact_messages_structured refuses a truncated summary before parsing",
          "[structured][invariant]") {
    // Truncated args are precisely the unparseable-JSON case; refusing at the
    // stop-reason check reports the real cause instead of a misleading parse
    // failure -- the same rule compact_messages applies to free text.
    FakeLlmProvider provider;
    provider.PushResponse(TextResponse("The user asked me to refac", llm::StopReason::MaxTokens));

    CHECK_FALSE(
        compact_messages_structured(MixedHistory(), provider, Params(10), Default()).has_value());
}

TEST_CASE("compact_messages_structured refuses a filtered or refused reply",
          "[structured][regression]") {
    // Regression: a reply stopped by a content filter or a refusal was folded
    // in -- its partial call as the summary, or its refusal text through the
    // free-text fallback -- and the compacted half was lost.
    for (const auto stop : {llm::StopReason::ContentFilter, llm::StopReason::Refusal}) {
        FakeLlmProvider text_provider;
        text_provider.PushResponse(TextResponse("I can't help with that.", stop));
        CHECK_FALSE(compact_messages_structured(MixedHistory(), text_provider, Params(10),
                                                Default())
                        .has_value());
        FakeLlmProvider call_provider;
        auto partial = SummaryResponse(Full({{"current_task", "the ta"}}));
        partial.stop_reason = stop;
        call_provider.PushResponse(partial);
        CHECK_FALSE(compact_messages_structured(MixedHistory(), call_provider, Params(10),
                                                Default())
                        .has_value());
    }
}

TEST_CASE("compact_messages_structured: a model that did not call the tool degrades to the "
          "free-text head",
          "[structured][invariant]") {
    // A non-conforming backend must degrade to yesterday's behavior, not
    // turn every compaction into a failure spiral.
    FakeLlmProvider provider;
    provider.PushResponse(TextResponse("the free-text summary"));

    const auto result = compact_messages_structured(MixedHistory(), provider, Params(99), Default());
    REQUIRE(result.has_value());
    CHECK(result->context_tokens_before == 99);
    const std::string text = SummaryText(result);
    CHECK(text.starts_with(kSummaryFraming));
    CHECK(text.ends_with("the free-text summary"));
}

TEST_CASE("compact_messages_structured: no tool call and no text is refused", "[structured]") {
    FakeLlmProvider provider;
    llm::ChatResponse weird;
    weird.content.push_back(llm::ToolUseBlock{"t1", "read", nlohmann::json::object()});
    weird.stop_reason = llm::StopReason::EndTurn;
    provider.PushResponse(std::move(weird));

    CHECK_FALSE(
        compact_messages_structured(MixedHistory(), provider, Params(10), Default()).has_value());
}

TEST_CASE("compact_messages_structured shares compact_messages' refusal chain", "[structured]") {
    // Blank custom prompt: skip the provider entirely. (The default prompt is
    // not used by the structured path, so only a custom one can be blank.)
    FakeLlmProvider blank;
    auto blank_params = Params(10);
    blank_params.compression_prompt = "  \n\t";
    blank_params.custom_prompt = true;
    CHECK_FALSE(
        compact_messages_structured(MixedHistory(), blank, blank_params, Default()).has_value());
    CHECK(blank.call_count() == 0);

    // Provider error (retryable or not): degrade to no compaction.
    FakeLlmProvider transport;
    transport.PushError(llm::LlmError(llm::LlmErrorCategory::Transport, "connection reset"));
    CHECK_FALSE(
        compact_messages_structured(MixedHistory(), transport, Params(10), Default()).has_value());

    FakeLlmProvider request_error;
    request_error.PushError(llm::LlmError(llm::LlmErrorCategory::RequestError, "context too long"));
    CHECK_FALSE(compact_messages_structured(MixedHistory(), request_error, Params(10), Default())
                    .has_value());

    // Cancellation aborts the call and yields no compaction.
    FakeLlmProvider cancelled;
    cancelled.PushResponse(TextResponse("never assembled"), {llm::TextDeltaEvent{0, "partial"}});
    auto cancel_params = Params(10);
    cancel_params.is_cancelled = [] { return true; };
    CHECK_FALSE(compact_messages_structured(MixedHistory(), cancelled, cancel_params, Default())
                    .has_value());
}

TEST_CASE("compact_messages_structured carries the preset's sampling settings", "[structured]") {
    FakeLlmProvider provider;
    provider.PushResponse(SummaryResponse(Full({{"current_task", "t"}})));

    auto params = Params(10);
    params.parameters = nlohmann::json{{"temperature", 0.1}};
    params.max_tokens = 2048;
    REQUIRE(compact_messages_structured(MixedHistory(), provider, params, Default()).has_value());

    const auto& request = SingleRequest(provider);
    CHECK(request.parameters == nlohmann::json{{"temperature", 0.1}});
    REQUIRE(request.max_tokens.has_value());
    CHECK(*request.max_tokens == 2048);
}

TEST_CASE("context_tokens_before under the structured compactor is the caller's figure",
          "[structured]") {
    const std::vector<llm::Message> history = {LocalUserText(std::string(4000, 'x'))};

    FakeLlmProvider unknown_provider;
    unknown_provider.PushResponse(SummaryResponse(Full({{"current_task", "t"}})));
    const auto unknown = compact_messages_structured(history, unknown_provider, Params(), Default());

    FakeLlmProvider counted_provider;
    counted_provider.PushResponse(SummaryResponse(Full({{"current_task", "t"}})));
    const auto counted =
        compact_messages_structured(history, counted_provider, Params(2000), Default());

    REQUIRE(unknown.has_value());
    REQUIRE(counted.has_value());
    CHECK(unknown->context_tokens_before == 0);
    CHECK(counted->context_tokens_before == 2000);
}

// --- the strategy -------------------------------------------------------------

TEST_CASE("MakeStructuredCompactionStrategy: same cut selection as summarize, structured "
          "summarizer",
          "[structured]") {
    TempDir dir;
    const auto structured =
        MakeStructuredCompactionStrategy(std::make_shared<PromptStore>(dir.path()));
    const auto summarize = MakeSummarizeCompactionStrategy();

    REQUIRE(structured.cut_selector != nullptr);
    REQUIRE(structured.summarize != nullptr);

    // Where to cut is orthogonal to how to summarize: the strategies must
    // agree on the cut, and differ in (only) the summarizer.
    std::vector<llm::Message> history;
    for (int i = 0; i < 10; ++i) history.push_back(LocalUserText("msg"));
    const agent::MessageTokenCount none;
    CHECK(structured.cut_selector(history, 0, none) == summarize.cut_selector(history, 0, none));
    CHECK(structured.cut_selector(history, 0, none) == 5);
    CHECK(structured.cut_selector(history, 100, none) == summarize.cut_selector(history, 100, none));
    // Declared whatever the prompt file holds (here: none): an instruction
    // added or blanked at /reload must not move the tools array. A preset's
    // own reading replaces it, at resolve.
    REQUIRE(structured.request_tools.size() == 1);
    CHECK(structured.request_tools.front().input_schema == DefaultRecordSummarySchema());
    CHECK_FALSE(structured.stray_call_reply.empty());
    Write(dir.path() / "compression-structured.md", kCustomPrompt, 1);
    const auto store = std::make_shared<PromptStore>(dir.path());
    const auto with_file = MakeStructuredCompactionStrategy(store);
    (void)store->Get({});
    REQUIRE(with_file.request_tools.size() == 1);
    CHECK(with_file.request_tools.front().input_schema == DefaultRecordSummarySchema());
}

TEST_CASE("the structured strategy summarizes with the prompt its session's preset bound",
          "[structured]") {
    // The preset's state is the prompt the session declared record_summary
    // from; without one, the store's default file as it is now.
    TempDir dir;
    Write(dir.path() / "compression-structured.md", "Call record_summary.\n", 1);
    CompactionStrategyRegistry registry;
    CHECK(registry.Register("structured",
                            MakeStructuredCompactionStrategy(std::make_shared<PromptStore>(dir.path()))));
    const auto* strategy = registry.Find("structured");
    REQUIRE(strategy != nullptr);

    FakeLlmProvider by_default;
    by_default.PushResponse(SummaryResponse(Full({{"current_task", "the task"}})));
    const auto result = strategy->summarize(MixedHistory(), by_default, Params(7));
    CHECK(SummaryText(result).find("## Current task\nthe task\n") != std::string::npos);
    CHECK(result->context_tokens_before == 7);
    CHECK(std::get<llm::TextBlock>(SingleRequest(by_default).messages.back().content.front())
              .text == "Call record_summary.\n");

    const StructuredPrompt custom = Parse(kCustomPrompt);
    FakeLlmProvider by_preset;
    by_preset.PushResponse(SummaryResponse(
        nlohmann::json{{"goal", "g"}, {"state", "done"}, {"files", nlohmann::json::array()}}));
    auto params = Params(7);
    params.preset_state = &custom;
    CHECK(SummaryText(strategy->summarize(MixedHistory(), by_preset, params)) ==
          "GOAL (DONE): g\n");
}

// --- the store: per-preset prompts, reload, last good ------------------------

TEST_CASE("structured: a preset's options select its prompt file", "[structured][preset]") {
    TempDir dir;
    Write(dir.path() / "compression-structured.md", "Default body.\n", 1);
    Write(dir.path() / "gist.md", kCustomPrompt, 1);
    const auto store = std::make_shared<PromptStore>(dir.path());
    const auto binder = MakeStructuredPromptBinder(store);
    const std::string key = "preset";

    const auto bind = [&](const nlohmann::json* options) {
        return StructuredPromptOf(binder(PresetStateContext{key, options}).get());
    };
    // No options: the default file.
    const StructuredPrompt* plain = bind(nullptr);
    REQUIRE(plain != nullptr);
    CHECK(plain->instruction == "Default body.\n");
    CHECK(plain->tool.input_schema == DefaultRecordSummarySchema());

    const nlohmann::json gist{{"prompt", "gist"}};
    const StructuredPrompt* selected = bind(&gist);
    REQUIRE(selected != nullptr);
    CHECK(selected->instruction == "Record the goal, the state and the files.\n");
    CHECK(selected->tool.input_schema["required"] ==
          nlohmann::json::array({"goal", "state", "files"}));

    // The definition the preset's sessions declare.
    const agent::AgentPreset preset;
    const agent::PresetToolEnv env;
    const std::filesystem::path root;
    const auto state = binder(PresetStateContext{key, &gist});
    const auto build = MakeRecordSummaryDefinitionBuilder(store);
    const llm::ToolDefinition declared =
        build(PresetToolContext{preset, key, env, root, state.get()});
    CHECK(declared.name == "record_summary");
    CHECK(declared.description == "Record the gist of the conversation.");
    CHECK(declared.input_schema == selected->tool.input_schema);
    // A preset this plugin bound nothing for declares the default file's,
    // which the strategy then summarizes with.
    CHECK(build(PresetToolContext{preset, key, env, root, nullptr}).input_schema ==
          DefaultRecordSummarySchema());
    Write(dir.path() / "compression-structured.md", kCustomPrompt, 2);
    CHECK(build(PresetToolContext{preset, key, env, root, nullptr}).input_schema ==
          Parse(kCustomPrompt).tool.input_schema);

    // Refused at resolve: a name with no file, a path, an unknown key, a
    // non-string name.
    for (const auto& bad : {nlohmann::json{{"prompt", "nope"}}, nlohmann::json{{"prompt", "../x"}},
                            nlohmann::json{{"promt", "gist"}}, nlohmann::json{{"prompt", 3}},
                            nlohmann::json::array()}) {
        CAPTURE(bad.dump());
        CHECK_THROWS_AS(bind(&bad), std::invalid_argument);
    }
    const nlohmann::json nope{{"prompt", "nope"}};
    CHECK_THROWS_WITH(bind(&nope), Catch::Matchers::ContainsSubstring("no prompt 'nope'"));
}

TEST_CASE("structured: a reload re-reads the prompt files and says what changed",
          "[structured][hot_reload]") {
    TempDir dir;
    const auto path = dir.path() / "compression-structured.md";
    Write(path, "Call record_summary.\n", 1);
    PromptStore store(dir.path());
    const auto first = store.Get({});
    CHECK(first->instruction == "Call record_summary.\n");

    auto report = store.Refresh();
    CHECK(report.changed.empty());
    CHECK(report.problems.empty());
    // Unchanged, the same reading.
    CHECK(store.Get({}) == first);

    // The body alone.
    Write(path, "Call record_summary, briefly.\n", 2);
    report = store.Refresh();
    CHECK(report.changed == std::vector<std::string>{"structured compaction prompt re-read"});
    CHECK(store.Get({})->instruction == "Call record_summary, briefly.\n");

    // A schema of its own: the declared tool changes.
    Write(path, kCustomPrompt, 3);
    report = store.Refresh();
    CHECK(report.changed == std::vector<std::string>{"record_summary schema changed",
                                                     "structured compaction prompt re-read"});
    CHECK(store.Get({})->tool.description == "Record the gist of the conversation.");

    // Gone: the built-in, summarizing as free text.
    std::filesystem::remove(path);
    report = store.Refresh();
    CHECK(report.problems.empty());
    CHECK(report.changed ==
          std::vector<std::string>{
              "record_summary schema changed",
              "structured compaction prompt is empty; compactions summarize as free text"});
    CHECK(store.Get({})->instruction.empty());
    CHECK(store.Get({})->tool.input_schema == DefaultRecordSummarySchema());

    // A named prompt a preset selected is refreshed too, and named so.
    Write(dir.path() / "gist.md", kCustomPrompt, 4);
    (void)store.Get("gist");
    Write(dir.path() / "gist.md", "Plain now.\n", 5);
    report = store.Refresh();
    CHECK(report.changed ==
          std::vector<std::string>{
              "record_summary schema changed (structured compaction prompt 'gist')",
              "structured compaction prompt 'gist' re-read"});
}

TEST_CASE("structured: an invalid schema or template keeps the last good prompt",
          "[structured][hot_reload]") {
    TempDir dir;
    const auto path = dir.path() / "compression-structured.md";
    Write(path, kCustomPrompt, 1);
    PromptStore store(dir.path());
    const auto good = store.Get({});
    REQUIRE(good->tool.description == "Record the gist of the conversation.");

    int tick = 2;
    for (const std::string& broken :
         {std::string("---\nschema: {type: strng}\nrender: x\n---\nBody\n"),
          std::string("---\nrender: \"{% for %}\"\n---\nBody\n"),
          std::string("---\nunterminated: frontmatter\n")}) {
        CAPTURE(broken);
        Write(path, broken, ++tick);
        LogCapture log;
        const auto report = store.Refresh();
        CHECK(report.changed.empty());
        REQUIRE(report.problems.size() == 1);
        CHECK(report.problems.front().find("the previous one stays") != std::string::npos);
        CHECK(store.Get({}) == good);
        // Said once when met; the standing problem is reported again, not logged.
        CHECK(log.Count("the previous one stays") == 1);
        CHECK(store.Refresh().problems == report.problems);
        CHECK(log.Count("the previous one stays") == 1);
    }

    // Fixed: taken, the problem gone, and the change against the last good
    // one reported.
    Write(path, "Plain.\n", 10);
    const auto report = store.Refresh();
    CHECK(report.problems.empty());
    CHECK(report.changed == std::vector<std::string>{"record_summary schema changed",
                                                     "structured compaction prompt re-read"});
    CHECK(store.Get({})->instruction == "Plain.\n");
    CHECK(store.Get({})->tool.input_schema == DefaultRecordSummarySchema());
}

TEST_CASE("structured: a prompt file that never read is the built-in, summarizing as free text",
          "[structured]") {
    // A bundled plugin's registration that throws aborts the server's
    // startup; the prompt file is the operator's to edit.
    TempDir dir;
    Write(dir.path() / "compression-structured.md", "---\nunterminated: frontmatter\nBody\n", 1);
    PromptStore store(dir.path());
    const auto prompt = store.Get({});
    CHECK(prompt->instruction.empty());
    CHECK(prompt->tool.input_schema == DefaultRecordSummarySchema());
    const auto report = store.Refresh();
    REQUIRE(report.problems.size() == 1);
    CHECK(report.problems.front().find("compactions summarize as free text") != std::string::npos);

    // No file at all: the same, and no problem.
    TempDir empty;
    PromptStore none(empty.path());
    CHECK(none.Get({})->instruction.empty());
    CHECK(none.Refresh().problems.empty());
}
