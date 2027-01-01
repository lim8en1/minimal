// The tool-ask plugin's tool: input validation, the answer's per-slot
// validation (the plugin's own, since core carries the answer opaquely),
// per-outcome results, and answer formatting. The prompt broker is a lambda
// in the ToolContext -- exactly the seam the tool consumes -- so the real
// round-trip is pinned down by wire_plugin_prompt_broker_test.cpp.

#include <functional>
#include <memory>
#include <optional>
#include <string>

#include <catch2/catch_test_macros.hpp>

#include "ask_tool.hpp"
#include "tool-ask/permission.hpp"
#include "tool-ask/policy.hpp"

using namespace minimal;

namespace {

tools::ToolContext Context() { return tools::ToolContext{common::DefaultLogger()}; }

tools::ToolContext ContextWithBroker(
    std::function<tools::PromptResult(const tools::PromptRequest&)> broker) {
    tools::ToolContext ctx{common::DefaultLogger()};
    ctx.prompt_user = std::move(broker);
    return ctx;
}

// A broker that answers with these per-question slots.
// A vector, not a json: `json answers = {Slot(...)}` with ONE element is a
// copy of the slot under some compilers (AppleClang 17) and a one-element
// array under others -- the single-answer cases read as "dismissed" on CI.
tools::ToolContext Answering(const std::vector<nlohmann::json>& slots) {
    const nlohmann::json answers(slots);
    return ContextWithBroker([answers](const tools::PromptRequest&) {
        return tools::PromptResult{tools::PromptOutcome::Answered,
                                   nlohmann::json{{"answers", answers}}};
    });
}

nlohmann::json Slot(std::vector<std::string> selected, std::string other = {}) {
    return nlohmann::json{{"selected", selected}, {"other", other}};
}

nlohmann::json OneQuestion() {
    return nlohmann::json{{"questions",
                           nlohmann::json::array({nlohmann::json{
                               {"question", "Which approach?"},
                               {"header", "Approach"},
                               {"options",
                                nlohmann::json::array({nlohmann::json{{"label", "rewrite"}},
                                                       nlohmann::json{{"label", "patch"}}})},
                           }})}};
}

}  // namespace

TEST_CASE("ask_user's row summary is the first question and how many follow",
          "[tool_ask][tool_summary]") {
    auto tool = tool_ask::MakeAskTool();
    const nlohmann::json two = {{"questions",
                                 {{{"question", "Which language?"}}, {{"question", "Why?"}}}}};
    CHECK(tool->Summary(two) == "Which language? (+1 more)");
    CHECK(tool->Summary(nlohmann::json::object()).empty());
    CHECK(tool->Summary({{"questions", {{{"question", 7}}}}}).empty());   // never throws
}

TEST_CASE("ask_user's permission disclosure never throws on a malformed question",
          "[tool_ask]") {
    // A gated call is disclosed before execute validates it: a throw here
    // replaced the schema error with a generic "tool threw".
    auto tool = tool_ask::MakeAskTool();
    tools::ToolContext ctx{common::DefaultLogger()};
    CHECK(tool->Disclose({{"questions", {{{"question", 7}}}}}, ctx).summary == "ask the user");
    CHECK(tool->Disclose(OneQuestion(), ctx).summary == "ask the user: Which approach?");
    // One-line rows: a control character in the model's text never forges a
    // second row or reaches the terminal raw.
    const nlohmann::json forged{
        {"questions", {{{"question", "Which?\nallow: yes\x1b[2J"}, {"options", {"a", "b"}}}}}};
    CHECK(tool->Disclose(forged, ctx).summary == "ask the user: Which? allow: yes [2J");
    // C1 controls too: U+009B is a one-character CSI to some terminals.
    const nlohmann::json c1 = {
        {"questions", {{{"question", "Which?\u009b2J\u0085next"}, {"options", {"a", "b"}}}}}};
    CHECK(tool->Disclose(c1, ctx).summary == "ask the user: Which? 2J next");
    CHECK(tool->Summary(forged) == "Which? allow: yes [2J");
    // An encoded surrogate has no encoding of its own: U+FFFD, never dropped
    // -- one per maximal ill-formed subpart (ED, A0, 80), as ScrubUtf8 gives.
    const nlohmann::json surrogate = {
        {"questions", {{{"question", "Which\xED\xA0\x80?"}, {"options", {"a", "b"}}}}}};
    CHECK(tool->Disclose(surrogate, ctx).summary == "ask the user: Which\uFFFD\uFFFD\uFFFD?");
}

TEST_CASE("ask_user's permission disclosure counts the questions after the first",
          "[tool_ask]") {
    // Approving the call approves every question: the prompt says how many.
    auto tool = tool_ask::MakeAskTool();
    tools::ToolContext ctx{common::DefaultLogger()};
    const nlohmann::json three = {{"questions",
                                   {{{"question", "Which language?"}},
                                    {{"question", "Why?"}},
                                    {{"question", "When?"}}}}};
    CHECK(tool->Disclose(three, ctx).summary == "ask the user: Which language? (+2 more)");
    // ...and shows them: the operator approves what they have seen.
    CHECK(tool->Disclose(three, ctx).preview == "2. Why?\n3. When?");
}

TEST_CASE("ask_user reports unavailable, not an error, when no prompt broker is wired",
          "[tool_ask]") {
    auto tool = tool_ask::MakeAskTool();
    tools::ToolContext ctx = Context();
    const auto result = tool->execute(OneQuestion(), ctx);
    CHECK_FALSE(result.is_error);
    CHECK(result.content_text.find("not available") != std::string::npos);
    CHECK(result.display.at("outcome") == "unavailable");
}

TEST_CASE("the prompt is kind \"ask\" carrying the validated request", "[tool_ask]") {
    auto tool = tool_ask::MakeAskTool();
    std::optional<tools::PromptRequest> seen;
    tools::ToolContext ctx = ContextWithBroker([&seen](const tools::PromptRequest& request) {
        seen = request;
        return tools::PromptResult{};
    });
    tool->execute(OneQuestion(), ctx);
    REQUIRE(seen.has_value());
    CHECK(seen->kind == "ask");
    const auto& question = seen->payload.at("questions").at(0);
    CHECK(question.at("question") == "Which approach?");
    CHECK(question.at("header") == "Approach");
    CHECK(question.at("multiple") == false);
    CHECK(question.at("allow_other") == true);
    CHECK(question.at("options").at(1).at("label") == "patch");
    CHECK(question.at("options").at(1).at("description") == "");
}

TEST_CASE("each outcome reads differently to the model", "[tool_ask]") {
    auto tool = tool_ask::MakeAskTool();
    const auto run = [&tool](tools::PromptOutcome outcome) {
        tools::ToolContext ctx = ContextWithBroker(
            [outcome](const tools::PromptRequest&) { return tools::PromptResult{outcome, nullptr}; });
        return tool->execute(OneQuestion(), ctx);
    };
    const auto dismissed = run(tools::PromptOutcome::Dismissed);
    const auto timed_out = run(tools::PromptOutcome::TimedOut);
    const auto cancelled = run(tools::PromptOutcome::Cancelled);
    const auto unavailable = run(tools::PromptOutcome::Unavailable);
    for (const auto* result : {&dismissed, &timed_out, &cancelled, &unavailable}) {
        CHECK_FALSE(result->is_error);   // an error would invite a retry
    }
    CHECK(dismissed.content_text.find("dismissed") != std::string::npos);
    CHECK(timed_out.content_text.find("timeout") != std::string::npos);
    CHECK(timed_out.content_text.find("dismissed") == std::string::npos);
    CHECK(cancelled.content_text.find("cancelled") != std::string::npos);
    CHECK(unavailable.content_text.find("not available") != std::string::npos);
    CHECK(timed_out.display.at("outcome") == "timed_out");
}

TEST_CASE("ask_user enforces its input schema before asking anyone anything", "[tool_ask]") {
    auto tool = tool_ask::MakeAskTool();
    // No broker: validation errors must fire BEFORE the (absent) round-trip.
    tools::ToolContext ctx = Context();

    SECTION("missing questions") {
        const auto result = tool->execute(nlohmann::json{}, ctx);
        CHECK(result.is_error);
    }
    SECTION("empty questions") {
        const auto result = tool->execute(
            nlohmann::json{{"questions", nlohmann::json::array()}}, ctx);
        CHECK(result.is_error);
    }
    SECTION("too many questions") {
        nlohmann::json questions = nlohmann::json::array();
        for (int i = 0; i < 5; ++i) {
            questions.push_back(nlohmann::json{
                {"question", "q"}, {"options", nlohmann::json::array({nlohmann::json{{"label", "a"}}})}});
        }
        const auto result = tool->execute(nlohmann::json{{"questions", questions}}, ctx);
        CHECK(result.is_error);
        CHECK(result.content_text.find("at most 4") != std::string::npos);
    }
    SECTION("option without a label") {
        const nlohmann::json input = nlohmann::json{
            {"questions",
             nlohmann::json::array({nlohmann::json{
                 {"question", "q"},
                 {"options", nlohmann::json::array({nlohmann::json{
                                 {"description", "no label"}}})}}})}};
        const auto result = tool->execute(input, ctx);
        CHECK(result.is_error);
    }
    SECTION("an unknown or misplaced field is named, not dropped") {
        // Regression: `multiSelect` on a question, or `value` on an option,
        // was ignored and the question asked without it.
        nlohmann::json input = OneQuestion();
        input["questions"][0]["multiSelect"] = true;
        auto result = tool->execute(input, ctx);
        CHECK(result.is_error);
        CHECK(result.content_text.find("question has no field \"multiSelect\"") !=
              std::string::npos);
        input = OneQuestion();
        input["questions"][0]["options"][0]["value"] = "x";
        result = tool->execute(input, ctx);
        CHECK(result.is_error);
        CHECK(result.content_text.find("option has no field \"value\" (its fields: label, "
                                       "description)") != std::string::npos);
    }
    SECTION("duplicate option labels") {
        nlohmann::json input = OneQuestion();
        input["questions"][0]["options"][1]["label"] = "rewrite";
        const auto result = tool->execute(input, ctx);
        CHECK(result.is_error);
        CHECK(result.content_text.find("unique") != std::string::npos);
    }
    SECTION("a wrongly typed optional field is an error, not silently dropped") {
        nlohmann::json input = OneQuestion();
        SECTION("header") { input["questions"][0]["header"] = 7; }
        SECTION("description") { input["questions"][0]["options"][0]["description"] = false; }
        SECTION("multiple") { input["questions"][0]["multiple"] = "yes"; }
        SECTION("allow_other") { input["questions"][0]["allow_other"] = 1; }
        const auto result = tool->execute(input, ctx);
        CHECK(result.is_error);
    }
    SECTION("over-long strings") {
        nlohmann::json input = OneQuestion();
        SECTION("header") { input["questions"][0]["header"] = std::string(41, 'h'); }
        SECTION("question") { input["questions"][0]["question"] = std::string(1001, 'q'); }
        SECTION("label") { input["questions"][0]["options"][0]["label"] = std::string(201, 'l'); }
        SECTION("description") {
            input["questions"][0]["options"][0]["description"] = std::string(501, 'd');
        }
        const auto result = tool->execute(input, ctx);
        CHECK(result.is_error);
        CHECK(result.content_text.find("longer than") != std::string::npos);
    }
    SECTION("too many options") {
        nlohmann::json options = nlohmann::json::array();
        for (int i = 0; i < 6; ++i) options.push_back(nlohmann::json{{"label", "x"}});
        const nlohmann::json input = nlohmann::json{
            {"questions",
             nlohmann::json::array({nlohmann::json{{"question", "q"}, {"options", options}}})}};
        const auto result = tool->execute(input, ctx);
        CHECK(result.is_error);
        CHECK(result.content_text.find("at most 5") != std::string::npos);
    }
}

TEST_CASE("ask_user's length caps count characters, not bytes", "[tool_ask]") {
    // Regression: the caps were checked as bytes while the schema and the
    // error said characters, so a 15-character CJK header (45 bytes) was
    // refused as "longer than 40 characters".
    // Each cap is pinned at its exact boundary in a 3-byte character, so an
    // off-by-one or a byte count fails one side of it.
    auto tool = tool_ask::MakeAskTool();
    tools::ToolContext ctx = Context();
    const auto cjk = [](std::size_t n) {
        std::string text;
        for (std::size_t i = 0; i < n; ++i) text += "\xE6\xBC\xA2";  // U+6F22, 3 bytes
        return text;
    };

    struct Field {
        const char* name;
        std::size_t cap;
        void (*set)(nlohmann::json&, const std::string&);
    };
    const Field fields[] = {
        {"header", tool_ask::kMaxHeaderChars,
         [](nlohmann::json& in, const std::string& v) { in["questions"][0]["header"] = v; }},
        {"question", tool_ask::kMaxQuestionChars,
         [](nlohmann::json& in, const std::string& v) { in["questions"][0]["question"] = v; }},
        {"label", tool_ask::kMaxLabelChars,
         [](nlohmann::json& in, const std::string& v) {
             in["questions"][0]["options"][0]["label"] = v;
         }},
        {"description", tool_ask::kMaxDescriptionChars,
         [](nlohmann::json& in, const std::string& v) {
             in["questions"][0]["options"][0]["description"] = v;
         }},
    };
    for (const auto& field : fields) {
        INFO(field.name);
        nlohmann::json input = OneQuestion();
        field.set(input, cjk(field.cap));
        CHECK_FALSE(tool->execute(input, ctx).is_error);

        field.set(input, cjk(field.cap + 1));
        const auto refused = tool->execute(input, ctx);
        CHECK(refused.is_error);
        CHECK(refused.content_text.find("longer than " + std::to_string(field.cap) +
                                        " characters") != std::string::npos);
    }
}

TEST_CASE("ask_user formats selections and free text as prose", "[tool_ask]") {
    auto tool = tool_ask::MakeAskTool();

    SECTION("a selected label is echoed verbatim") {
        tools::ToolContext ctx = Answering({Slot({"patch"})});
        const auto result = tool->execute(OneQuestion(), ctx);
        CHECK_FALSE(result.is_error);
        CHECK(result.content_text == "1. Approach: the user selected: patch");
    }

    SECTION("free text reads as the user's answer") {
        tools::ToolContext ctx = Answering({Slot({}, "use a config flag")});
        const auto result = tool->execute(OneQuestion(), ctx);
        CHECK_FALSE(result.is_error);
        CHECK(result.content_text == "1. Approach: the user answered: \"use a config flag\"");
    }

    SECTION("a question left blank says so instead of inventing an answer") {
        nlohmann::json input = OneQuestion();
        input["questions"].push_back(input["questions"][0]);
        input["questions"][1]["header"] = "Scope";
        tools::ToolContext ctx = Answering({Slot({"patch"}), Slot({})});
        const auto result = tool->execute(input, ctx);
        CHECK_FALSE(result.is_error);
        CHECK(result.content_text ==
              "1. Approach: the user selected: patch\n2. Scope: the user did not answer");
    }

    SECTION("free text with a newline stays on one line") {
        tools::ToolContext ctx = Answering({Slot({}, "line one\nline two")});
        const auto result = tool->execute(OneQuestion(), ctx);
        CHECK(result.content_text == "1. Approach: the user answered: \"line one\\nline two\"");
    }

    SECTION("free text's DEL and C1 characters are escaped, not passed raw") {
        // JSON quoting escapes C0 only: U+009B is a one-character CSI.
        tools::ToolContext ctx = Answering({Slot({}, "a\u009b2Jb\x7f")});
        const auto result = tool->execute(OneQuestion(), ctx);
        CHECK(result.content_text ==
              "1. Approach: the user answered: \"a\\u009b2Jb\\u007f\"");
    }

    SECTION("a header or label with a control character stays on one line") {
        nlohmann::json input = OneQuestion();
        input["questions"][0]["header"] = "Appro\nach";
        input["questions"][0]["options"][1]["label"] = "pa\ntch";
        // The prompt showed it folded, so that is the label the user picks.
        tools::ToolContext ctx = Answering({Slot({"pa tch"})});
        const auto result = tool->execute(input, ctx);
        CHECK_FALSE(result.is_error);
        CHECK(result.content_text == "1. Appro ach: the user selected: pa tch");
    }

    SECTION("submitting with nothing picked anywhere reads as a dismissal") {
        tools::ToolContext ctx = Answering({Slot({})});
        const auto result = tool->execute(OneQuestion(), ctx);
        CHECK_FALSE(result.is_error);
        CHECK(result.content_text.find("dismissed") != std::string::npos);
    }

    SECTION("multi-select lists every label") {
        nlohmann::json input = OneQuestion();
        input["questions"][0]["multiple"] = true;
        tools::ToolContext ctx = Answering({Slot({"rewrite", "patch"})});
        const auto result = tool->execute(input, ctx);
        CHECK_FALSE(result.is_error);
        CHECK(result.content_text == "1. Approach: the user selected: rewrite, patch");
    }

    SECTION("a question without a header is named by its own text") {
        nlohmann::json input = OneQuestion();
        input["questions"][0].erase("header");
        tools::ToolContext ctx = Answering({Slot({"patch"})});
        const auto result = tool->execute(input, ctx);
        CHECK_FALSE(result.is_error);
        CHECK(result.content_text == "1. \"Which approach?\": the user selected: patch");
    }

    SECTION("a long headerless question is cut by characters, never mid-character") {
        // A byte cut landed inside a 3-byte character and the quoting turned
        // the dangling bytes into U+FFFD.
        std::string question, echoed;
        for (std::size_t i = 0; i < tool_ask::kMaxQuestionEchoChars + 10; ++i) {
            question += "\xE6\xBC\xA2";  // U+6F22, 3 bytes
            if (i < tool_ask::kMaxQuestionEchoChars) echoed += "\xE6\xBC\xA2";
        }
        nlohmann::json input = OneQuestion();
        input["questions"][0].erase("header");
        input["questions"][0]["question"] = question;
        tools::ToolContext ctx = Answering({Slot({"patch"})});
        const auto result = tool->execute(input, ctx);
        CHECK_FALSE(result.is_error);
        CHECK(result.content_text == "1. \"" + echoed + "...\": the user selected: patch");
    }
}

TEST_CASE("a dismissed ask is a plain result the model adapts to, not an error",
          "[tool_ask]") {
    auto tool = tool_ask::MakeAskTool();
    tools::ToolContext ctx = ContextWithBroker([](const tools::PromptRequest&) {
        return tools::PromptResult{tools::PromptOutcome::Dismissed, nullptr};
    });

    const auto result = tool->execute(OneQuestion(), ctx);
    CHECK_FALSE(result.is_error);
    CHECK(result.content_text.find("dismissed") != std::string::npos);
}

TEST_CASE("allow_other reaches the request; it defaults to true", "[tool_ask]") {
    auto tool = tool_ask::MakeAskTool();
    std::optional<bool> seen;
    tools::ToolContext ctx = ContextWithBroker([&seen](const tools::PromptRequest& request) {
        seen = request.payload.at("questions").at(0).at("allow_other").get<bool>();
        return tools::PromptResult{};
    });
    nlohmann::json input = OneQuestion();
    seen.reset();
    tool->execute(input, ctx);
    CHECK(seen == true);
    input["questions"][0]["allow_other"] = false;
    seen.reset();
    tool->execute(input, ctx);
    CHECK(seen == false);
}

TEST_CASE("the ask tool is allowed by default and never parallel-safe", "[tool_ask]") {
    auto tool = tool_ask::MakeAskTool();
    // Asking the operator a question is the operator's prompt already: a
    // permission prompt in front of it would only ask twice.
    const auto spec = tool_ask::MakePermissionSpec();
    REQUIRE(spec.tools.size() == 1);
    CHECK(spec.tools[0].tool == tool->spec().name);
    CHECK(spec.tools[0].mode == tools::PermissionMode::AlwaysAllow);
    CHECK_FALSE(tool->parallel_safe());
}

// nlohmann::json's brace-init constructor silently degrades a whole level to
// a JSON ARRAY the instant one "pair" in that level has more than 2
// elements -- an easy nested-brace mistake that produces a schema which
// reads fine in the source but is structurally invalid on the wire, with no
// compile error and nothing else in this file (which only ever exercises
// ParseQuestions on hand-built JSON, never the advertised schema) to catch
// it. Every object level the model actually sees is asserted here.
TEST_CASE("the advertised input schema is well-formed at every object level", "[tool_ask]") {
    auto tool = tool_ask::MakeAskTool();
    const auto& schema = tool->spec().definition.input_schema;

    REQUIRE(schema.is_object());
    CHECK(schema.at("type") == "object");
    CHECK(schema.at("required") == nlohmann::json::array({"questions"}));

    const auto& questions = schema.at("properties").at("questions");
    REQUIRE(questions.is_object());
    CHECK(questions.at("type") == "array");

    const auto& question_item = questions.at("items");
    REQUIRE(question_item.is_object());
    CHECK(question_item.at("type") == "object");
    CHECK(question_item.at("required") == nlohmann::json::array({"question", "options"}));
    REQUIRE(question_item.at("properties").is_object());
    CHECK(question_item.at("properties").contains("question"));
    CHECK(question_item.at("properties").contains("header"));
    CHECK(question_item.at("properties").contains("multiple"));
    CHECK(question_item.at("properties").contains("allow_other"));

    const auto& options = question_item.at("properties").at("options");
    REQUIRE(options.is_object());
    CHECK(options.at("type") == "array");

    const auto& option_item = options.at("items");
    REQUIRE(option_item.is_object());
    CHECK(option_item.at("type") == "object");
    CHECK(option_item.at("required") == nlohmann::json::array({"label"}));
    REQUIRE(option_item.at("properties").is_object());
    CHECK(option_item.at("properties").contains("label"));
    CHECK(option_item.at("properties").contains("description"));
}

// The answer arrives from a client, so the tool reads it fail-closed per slot:
// anything the question did not offer, or a shape its flags forbid, is "the
// user did not answer" -- never an invented label.
TEST_CASE("an answer slot the question does not allow is read as unanswered", "[tool_ask]") {
    auto tool = tool_ask::MakeAskTool();
    nlohmann::json input = OneQuestion();
    input["questions"].push_back(input["questions"][0]);
    input["questions"][1]["header"] = "Scope";

    nlohmann::json bad;
    SECTION("a label never offered") { bad = Slot({"maybe"}); }
    SECTION("two picks on a single-select question") { bad = Slot({"rewrite", "patch"}); }
    SECTION("free text mixed with a selection") { bad = Slot({"patch"}, "plus a note"); }
    SECTION("wrong JSON types") { bad = nlohmann::json{{"selected", "patch"}}; }
    SECTION("free text where allow_other is false") {
        input["questions"][1]["allow_other"] = false;
        bad = Slot({}, "neither");
    }
    SECTION("free text that is only whitespace") { bad = Slot({}, " \n\t "); }
    tools::ToolContext ctx = Answering({Slot({"patch"}), bad});
    const auto result = tool->execute(input, ctx);
    CHECK(result.content_text ==
          "1. Approach: the user selected: patch\n2. Scope: the user did not answer");
}

TEST_CASE("multi-select accepts several offered picks, not a repeated one", "[tool_ask]") {
    auto tool = tool_ask::MakeAskTool();
    nlohmann::json input = OneQuestion();
    input["questions"][0]["multiple"] = true;
    {
        tools::ToolContext ctx = Answering({Slot({"patch", "rewrite"})});
        CHECK(tool->execute(input, ctx).content_text ==
              "1. Approach: the user selected: patch, rewrite");
    }
    {
        tools::ToolContext ctx = Answering({Slot({"patch", "patch"})});
        CHECK(tool->execute(input, ctx).content_text.find("dismissed") != std::string::npos);
    }
}

TEST_CASE("a pasted multi-line answer reaches the model and the transcript byte for byte",
          "[tool_ask]") {
    // The ask modal's free text may be a pasted block: indentation, tabs,
    // blank and trailing lines, quotes and backslashes are all the answer.
    const std::string pasted =
        "  {\n\t\"path\": \"C:\\\\tmp\",\n\n  \"say\": \"\\\"hi\\\" ✓\"\n}\n\n";
    // As the client sends it (the reply's dump) and the broker reads it.
    const std::string answer_json =
        nlohmann::json{{"answers", nlohmann::json::array({Slot({}, pasted)})}}.dump(
            -1, ' ', false, nlohmann::json::error_handler_t::replace);
    tools::ToolContext ctx = ContextWithBroker([answer_json](const tools::PromptRequest&) {
        return tools::PromptResult{tools::PromptOutcome::Answered,
                                   nlohmann::json::parse(answer_json)};
    });
    auto tool = tool_ask::MakeAskTool();
    const auto result = tool->execute(OneQuestion(), ctx);
    REQUIRE_FALSE(result.is_error);
    CHECK(result.display.at("questions").at(0).at("other") == pasted);
    // The model's line quotes the answer: unquoted, it is the answer exactly.
    const std::string prefix = "1. Approach: the user answered: ";
    REQUIRE(result.content_text.rfind(prefix, 0) == 0);
    CHECK(result.content_text.find('\n') == std::string::npos);
    CHECK(nlohmann::json::parse(result.content_text.substr(prefix.size())) == pasted);
}

TEST_CASE("the display payload records every question and its answer", "[tool_ask]") {
    auto tool = tool_ask::MakeAskTool();
    tools::ToolContext ctx = Answering({Slot({}, "my own")});
    const auto result = tool->execute(OneQuestion(), ctx);
    REQUIRE(result.display.is_object());
    CHECK(result.display.at("kind") == "ask");
    CHECK(result.display.at("outcome") == "answered");
    const auto& question = result.display.at("questions").at(0);
    CHECK(question.at("header") == "Approach");
    CHECK(question.at("question") == "Which approach?");
    CHECK(question.at("other") == "my own");
    CHECK(question.at("selected").empty());
}

TEST_CASE("two labels that read the same on one line are not distinct options",
          "[tool_ask][regression]") {
    // Uniqueness was checked on the raw bytes, while the echoed answer folds
    // each control character to a space: "a\tb" and "a b" read alike.
    auto tool = tool_ask::MakeAskTool();
    tools::ToolContext ctx = Context();
    nlohmann::json input = OneQuestion();
    input["questions"][0]["options"] = nlohmann::json::array(
        {nlohmann::json{{"label", "a\tb"}}, nlohmann::json{{"label", "a b"}}});
    const auto result = tool->execute(input, ctx);
    CHECK(result.is_error);
    CHECK(result.content_text.find("must be unique") != std::string::npos);
    // ...quoting the label as it reads, not its raw bytes.
    CHECK(result.content_text.find("(\"a b\" repeats)") != std::string::npos);
    CHECK(result.content_text.find('\t') == std::string::npos);
}

TEST_CASE("ask_user refuses what would draw blank, and reads a null optional as absent",
          "[tool_ask][regression]") {
    auto tool = tool_ask::MakeAskTool();
    tools::ToolContext ctx = Context();
    SECTION("a whitespace or control-only label or question") {
        nlohmann::json input = OneQuestion();
        SECTION("label") { input["questions"][0]["options"][0]["label"] = " \t "; }
        SECTION("question") { input["questions"][0]["question"] = "\x1b  "; }
        CHECK(tool->execute(input, ctx).is_error);
    }
    SECTION("labels that differ only in surrounding spaces") {
        nlohmann::json input = OneQuestion();
        input["questions"][0]["options"][1]["label"] = "rewrite ";
        const auto result = tool->execute(input, ctx);
        CHECK(result.is_error);
        CHECK(result.content_text.find("must be unique") != std::string::npos);
    }
    SECTION("a cap is measured on the folded text") {
        // Stray continuation bytes count as no characters raw, and fold to
        // one U+FFFD each.
        nlohmann::json input = OneQuestion();
        input["questions"][0]["header"] = std::string(tool_ask::kMaxHeaderChars + 1, '\x80');
        const auto result = tool->execute(input, ctx);
        CHECK(result.is_error);
        CHECK(result.content_text.find("longer than") != std::string::npos);
    }
    SECTION("a blank header is no header: the question names the answer") {
        nlohmann::json input = OneQuestion();
        input["questions"][0]["header"] = " \t ";
        input["questions"][0]["options"][0]["description"] = "  ";
        auto answering = Answering({Slot({"rewrite"})});
        const auto result = tool->execute(input, answering);
        CHECK_FALSE(result.is_error);
        CHECK(result.content_text.find("1. \"Which approach?\": the user selected: rewrite") !=
              std::string::npos);
    }
    SECTION("null optionals") {
        nlohmann::json input = OneQuestion();
        input["questions"][0]["header"] = nullptr;
        input["questions"][0]["multiple"] = nullptr;
        input["questions"][0]["allow_other"] = nullptr;
        input["questions"][0]["options"][0]["description"] = nullptr;
        CHECK_FALSE(tool->execute(input, ctx).is_error);
    }
}

TEST_CASE("the prompt and the display record fold the control characters the model wrote",
          "[tool_ask][regression]") {
    // The modal and the transcript renderer draw them as they are: an ESC in
    // a header, question, label or description reached the operator's
    // terminal.
    auto tool = tool_ask::MakeAskTool();
    nlohmann::json input = OneQuestion();
    input["questions"][0]["header"] = "Ap\x1b[2Jproach";
    input["questions"][0]["question"] = "Which\x1b]0;x\x07 one?\nSecond line";
    input["questions"][0]["options"][0]["label"] = "re\x1bwrite";
    input["questions"][0]["options"][0]["description"] = "all\xc2\x9b" "2J of it\nfrom scratch";
    std::optional<tools::PromptRequest> seen;
    tools::ToolContext ctx = ContextWithBroker([&seen](const tools::PromptRequest& request) {
        seen = request;
        // The answer names the label as the prompt showed it.
        return tools::PromptResult{
            tools::PromptOutcome::Answered,
            nlohmann::json{{"answers", nlohmann::json::array({Slot({"re write"})})}}};
    });
    const auto result = tool->execute(input, ctx);
    REQUIRE(seen.has_value());
    const auto& shown = seen->payload.at("questions").at(0);
    CHECK(shown.at("header") == "Ap [2Jproach");
    CHECK(shown.at("question") == "Which ]0;x  one?\nSecond line");
    CHECK(shown.at("options").at(0).at("label") == "re write");
    CHECK(shown.at("options").at(0).at("description") == "all 2J of it\nfrom scratch");
    CHECK_FALSE(result.is_error);
    REQUIRE(result.display.is_object());
    const auto& question = result.display.at("questions").at(0);
    CHECK(question.at("header") == "Ap [2Jproach");
    CHECK(question.at("question") == "Which ]0;x  one?\nSecond line");
    CHECK(question.at("selected") == nlohmann::json::array({"re write"}));
}
