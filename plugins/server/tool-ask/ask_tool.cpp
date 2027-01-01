#include "ask_tool.hpp"

#include "ask_types.hpp"
#include "policy.hpp"
#include "minimal/agent/policy.hpp"
#include "minimal/common/utf8.hpp"

#include <algorithm>
#include <initializer_list>
#include <optional>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

namespace minimal::tool_ask {
namespace {


tools::ToolSpec MakeSpec() {
    tools::ToolSpec spec;
    spec.name = "ask_user";
    // The tool IS the prompt: its only effect is the question it raises, so
    // it must not itself sit behind a permission gate. ReadOnly is
    // pre-allowed for exactly this kind of self-describing tool (the skill
    // tool precedent).
    spec.definition.name = "ask_user";
    spec.definition.description =
        "Ask the user 1-4 multiple-choice questions and wait for their "
        "answers. Use when a decision is genuinely the user's to make -- "
        "ambiguous instructions, competing approaches, a destructive choice "
        "-- not for facts you can look up or choices you can reasonably "
        "make yourself. Each question offers 1-5 labeled options; unless "
        "allow_other is false, the user may type an answer instead. Returns "
        "one line per question, numbered and named by its header as written, "
        "control characters as spaces (or, without one, the start of the question "
        "in quotes): `N. <name>: "
        "the user selected: <label>, "
        "<label>`, `N. <name>: the user answered: \"<typed text>\"` or "
        "`N. <name>: the user did not answer`. If the user dismissed the "
        "questions, did not answer in time, or no user can answer here, the "
        "result says so and how to proceed.";
    // Built with explicit object() + operator[] assignment, not nested
    // brace-init lists: nlohmann::json's initializer_list constructor
    // silently degrades a whole level to a JSON ARRAY the instant one
    // "pair" in that level has more than 2 elements (an easy brace-nesting
    // mistake to make several levels deep), producing a schema that looks
    // right in the source but is structurally invalid on the wire -- with
    // no compile error or test failure to catch it.
    nlohmann::json option_schema = nlohmann::json::object();
    option_schema["type"] = "object";
    option_schema["properties"]["label"]["type"] = "string";
    option_schema["properties"]["label"]["description"] =
        "The choice: one short line, at most " + std::to_string(kMaxLabelChars) +
        " characters, unique within the question. Returned to you as written if picked, "
        "control characters as spaces.";
    option_schema["properties"]["description"]["type"] = "string";
    option_schema["properties"]["description"]["description"] =
        "One line, at most " + std::to_string(kMaxDescriptionChars) +
        " characters, on what choosing it means. May be empty.";
    option_schema["required"] = nlohmann::json::array({"label"});

    nlohmann::json question_schema = nlohmann::json::object();
    question_schema["type"] = "object";
    question_schema["properties"]["question"]["type"] = "string";
    question_schema["properties"]["question"]["description"] =
        "The question, one or two sentences, at most " + std::to_string(kMaxQuestionChars) +
        " characters, phrased so its answers are the options below.";
    question_schema["properties"]["header"]["type"] = "string";
    question_schema["properties"]["header"]["description"] =
        "Short one-line label for the question (1-6 words, at most " +
        std::to_string(kMaxHeaderChars) +
        " characters), shown as its title and naming it in the result.";
    question_schema["properties"]["options"]["type"] = "array";
    question_schema["properties"]["options"]["minItems"] = 1;
    question_schema["properties"]["options"]["maxItems"] = kMaxOptions;
    question_schema["properties"]["options"]["items"] = option_schema;
    question_schema["properties"]["multiple"]["type"] = "boolean";
    question_schema["properties"]["multiple"]["description"] =
        "true: several options may be selected. Default false.";
    question_schema["properties"]["allow_other"]["type"] = "boolean";
    question_schema["properties"]["allow_other"]["description"] =
        "true (default): the user may type an answer instead of picking options. false: "
        "the user can only pick from the options.";
    question_schema["required"] = nlohmann::json::array({"question", "options"});

    nlohmann::json schema = nlohmann::json::object();
    schema["type"] = "object";
    schema["properties"]["questions"]["type"] = "array";
    schema["properties"]["questions"]["minItems"] = 1;
    schema["properties"]["questions"]["maxItems"] = kMaxQuestions;
    schema["properties"]["questions"]["items"] = question_schema;
    schema["required"] = nlohmann::json::array({"questions"});
    schema["additionalProperties"] = false;
    spec.definition.input_schema = std::move(schema);
    return spec;
}

// Nothing to show once folded: empty, or only whitespace and control
// characters (which fold to spaces) -- a blank label the modal cannot draw.
bool BlankOnceFolded(const std::string& text) {
    return common::FoldControls(text).find_first_not_of(' ') == std::string::npos;
}

bool NonEmptyString(const nlohmann::json& value) {
    return value.is_string() && !BlankOnceFolded(value.get<std::string>());
}

// A label as the modal draws it, for the uniqueness test: folded, and
// without the surrounding spaces that do not show.
std::string_view Drawn(const std::string& folded) {
    const auto begin = folded.find_first_not_of(' ');
    if (begin == std::string::npos) return {};
    return std::string_view(folded).substr(begin, folded.find_last_not_of(' ') - begin + 1);
}

// Whether `text` is over a cap stated in characters: code points, not bytes.
bool LongerThan(const std::string& text, std::size_t max_chars) {
    return common::CountCodePoints(text) > max_chars;
}

// Reads an OPTIONAL string field, folded (one line unless `keep_newlines`):
// absent or null leaves `out` alone, and so does one with nothing visible (a
// blank header would be a blank title, not the question's); present but not
// a string, or longer than
// `max_chars` as folded -- the form shown, where each ill-formed byte is one
// U+FFFD -- is an error: a wrong type is never silently dropped.
std::optional<std::string> OptionalString(const nlohmann::json& object, const char* key,
                                          std::size_t max_chars, bool keep_newlines,
                                          std::string& out) {
    if (!object.contains(key) || object.at(key).is_null()) return std::nullopt;
    const auto& value = object.at(key);
    if (!value.is_string()) {
        return std::string("ask_user \"") + key + "\" must be a string";
    }
    std::string folded = common::FoldControls(value.get<std::string>(), keep_newlines);
    if (LongerThan(folded, max_chars)) {
        return std::string("ask_user \"") + key + "\" is longer than " +
               std::to_string(max_chars) + " characters";
    }
    if (folded.find_first_not_of(" \n") != std::string::npos) out = std::move(folded);
    return std::nullopt;
}

// Same for an optional boolean.
std::optional<std::string> OptionalBool(const nlohmann::json& object, const char* key,
                                        bool& out) {
    if (!object.contains(key) || object.at(key).is_null()) return std::nullopt;
    if (!object.at(key).is_boolean()) {
        return std::string("ask_user \"") + key + "\" must be a boolean";
    }
    out = object.at(key).get<bool>();
    return std::nullopt;
}

// Returns an error string on the first shape violation found, nullopt when
// the input parses. Limits are enforced HERE, not in the broker: a model
// that sends 40 questions gets a tool-result error it can adapt to, not a
// silently truncated prompt.
std::string OneLineOf(const std::string& text);

// The model's text is folded as it is parsed: everything downstream -- the
// prompt the client draws, the display record, the result and the answer
// keys -- reads the one form. A header and a label are one line; a question
// and a description keep their line breaks.
// A key the schema does not have, named with the ones it does: a misplaced
// or misspelled field (`multiSelect`, `label` on the question) would
// otherwise be dropped and the question asked without it. Checked here, not
// by additionalProperties on the nested schemas: the refusal names the
// field, and those keywords would cost every request their bytes.
std::optional<std::string> UnknownField(const nlohmann::json& object, const char* what,
                                        std::initializer_list<std::string_view> fields) {
    for (const auto& [key, unused] : object.items()) {
        if (std::find(fields.begin(), fields.end(), key) != fields.end()) continue;
        std::string list;
        for (const auto field : fields) list += (list.empty() ? "" : ", ") + std::string(field);
        return "ask_user " + std::string(what) + " has no field \"" + OneLineOf(key) +
               "\" (its fields: " + list + ")";
    }
    return std::nullopt;
}

std::optional<std::string> ParseQuestions(const nlohmann::json& input,
                                          AskRequest& request) {
    if (!input.is_object() || !input.contains("questions") || !input.at("questions").is_array()) {
        return std::string("ask_user requires \"questions\" as an array");
    }
    if (auto error = UnknownField(input, "input", {"questions"})) return error;
    const auto& questions = input.at("questions");
    if (questions.empty()) {
        return std::string("ask_user requires at least one question");
    }
    if (questions.size() > kMaxQuestions) {
        return "ask_user accepts at most " + std::to_string(kMaxQuestions) +
               " questions per call (got " + std::to_string(questions.size()) + ")";
    }
    for (const auto& item : questions) {
        if (!item.is_object() || !NonEmptyString(item.value("question", nlohmann::json{}))) {
            return std::string("each question requires a \"question\" string with visible text");
        }
        if (auto error = UnknownField(item, "question",
                                      {"question", "header", "options", "multiple", "allow_other"})) {
            return error;
        }
        AskQuestion question;
        question.question = common::FoldControls(item.at("question").get<std::string>(),
                                                 /*keep_newlines=*/true);
        if (LongerThan(question.question, kMaxQuestionChars)) {
            return "ask_user \"question\" is longer than " + std::to_string(kMaxQuestionChars) +
                   " characters";
        }
        if (auto error = OptionalString(item, "header", kMaxHeaderChars,
                                        /*keep_newlines=*/false, question.header)) {
            return error;
        }
        if (!item.contains("options") || !item.at("options").is_array() ||
            item.at("options").empty()) {
            return std::string("each question requires a non-empty \"options\" array");
        }
        if (item.at("options").size() > kMaxOptions) {
            return "each question accepts at most " + std::to_string(kMaxOptions) +
                   " options (got " + std::to_string(item.at("options").size()) + ")";
        }
        for (const auto& option : item.at("options")) {
            if (!option.is_object() || !NonEmptyString(option.value("label", nlohmann::json{}))) {
                return std::string("each option requires a \"label\" string with visible text");
            }
            if (auto error = UnknownField(option, "option", {"label", "description"})) {
                return error;
            }
            AskOption parsed;
            parsed.label = OneLineOf(option.at("label").get<std::string>());
            if (LongerThan(parsed.label, kMaxLabelChars)) {
                return "ask_user option \"label\" is longer than " +
                       std::to_string(kMaxLabelChars) + " characters";
            }
            // The label IS the answer key: two identical labels would make
            // the answer ambiguous -- compared as they are shown: folded,
            // surrounding spaces not counted.
            for (const auto& earlier : question.options) {
                if (Drawn(earlier.label) == Drawn(parsed.label)) {
                    return "ask_user option labels must be unique within a question (\"" +
                           parsed.label + "\" repeats)";
                }
            }
            if (auto error = OptionalString(option, "description", kMaxDescriptionChars,
                                            /*keep_newlines=*/true, parsed.description)) {
                return error;
            }
            question.options.push_back(std::move(parsed));
        }
        if (auto error = OptionalBool(item, "multiple", question.multiple)) return error;
        if (auto error = OptionalBool(item, "allow_other", question.allow_other)) return error;
        request.questions.push_back(std::move(question));
    }
    return std::nullopt;
}

// Model text in a one-line row (the tool row, the approval prompt, a result
// line): every control character -- C0, DEL and C1 (U+0080..U+009F: U+009B
// is a one-character CSI to some terminals) -- folds to a space; a newline
// would forge another row, an ESC drive the operator's terminal. Ill-formed
// UTF-8 becomes U+FFFD rather than passing as raw bytes -- an encoded
// surrogate or a value past U+10FFFF included, which decode to a code point
// with no encoding of its own.
std::string OneLineOf(const std::string& text) { return common::FoldControls(text); }

// `text` as a JSON string on one line. JSON escapes C0 but passes DEL and
// C1 (U+0080..U+009F: U+009B is a one-character CSI to some terminals) as
// they are; those are escaped too, so nothing the user or the model typed
// reaches a terminal raw. Text is kept, not folded: a typed answer's
// newlines are the user's.
std::string JsonQuoted(const std::string& text) {
    const std::string dumped =
        nlohmann::json(text).dump(-1, ' ', false, nlohmann::json::error_handler_t::replace);
    static constexpr char kHex[] = "0123456789abcdef";
    std::string out;
    out.reserve(dumped.size());
    std::size_t i = 0;
    while (i < dumped.size()) {
        const char32_t cp = common::Utf8Decode(dumped, i);
        // NOLINTNEXTLINE(readability-magic-numbers) -- DEL and C1 controls
        if (cp >= 0x7f && cp <= 0x9f) {
            out += "\\u00";
            out += kHex[(cp >> 4) & 0xf];  // NOLINT(readability-magic-numbers) -- a nibble
            out += kHex[cp & 0xf];         // NOLINT(readability-magic-numbers) -- a nibble
        } else if (!common::AppendUtf8(out, cp)) {
            (void)common::AppendUtf8(out, U'\uFFFD');
        }
    }
    return out;
}

// Prose result, one line per question. The 1-based index always leads, so
// duplicate or missing headers stay unambiguous; the header (or, without one,
// the start of the question) names it. The header and labels are the model's
// own strings, echoed as written but on one line (OneLineOf: a control
// character in either would break the one-line-per-question shape the
// description promises). The question and free text are JSON-quoted for the
// same reason (JsonQuoted).
std::string FormatAnswer(std::size_t index, const AskQuestion& question,
                         const AskSlot& slot) {
    std::string name = OneLineOf(question.header);
    if (name.empty()) {
        // Cut by characters, not bytes: a byte cut through a multi-byte
        // character left a dangling sequence the dump below turned into U+FFFD.
        name = common::CountCodePoints(question.question) > kMaxQuestionEchoChars
                   ? common::TruncateCodePoints(question.question, kMaxQuestionEchoChars) + "..."
                   : question.question;
        name = JsonQuoted(name);
    }
    name = std::to_string(index + 1) + ". " + name;
    if (!slot.other.empty()) {
        return name + ": the user answered: " + JsonQuoted(slot.other);
    }
    if (slot.selected.empty()) {
        return name + ": the user did not answer";
    }
    std::string joined;
    for (const auto& label : slot.selected) {
        if (!joined.empty()) joined += ", ";
        joined += OneLineOf(label);
    }
    return name + ": the user selected: " + joined;
}

constexpr const char* kDismissedText =
    "The user dismissed the questions without answering. Do not re-ask the same thing; "
    "proceed with a sensible default or explain what you need in your reply.";
constexpr const char* kTimedOutText =
    "No answer arrived before the unattended-prompt timeout: the user is probably away. "
    "Proceed with a sensible default and state the assumption you made in your reply.";
constexpr const char* kCancelledText = "The questions were cancelled along with the turn.";
constexpr const char* kUnavailableText =
    "ask_user is not available in this session (no interactive user can answer); decide "
    "without asking and state the assumption you made in your reply.";

const char* OutcomeName(tools::PromptOutcome outcome) {
    switch (outcome) {
        case tools::PromptOutcome::Answered: return "answered";
        case tools::PromptOutcome::Dismissed: return "dismissed";
        case tools::PromptOutcome::TimedOut: return "timed_out";
        case tools::PromptOutcome::Cancelled: return "cancelled";
        case tools::PromptOutcome::Unavailable: return "unavailable";
    }
    return "unavailable";
}

// The transcript's record of the exchange, for the client's "ask" display
// renderer: every question with what (if anything) the user answered. Never
// sent to the model -- content_text is what it reads.
nlohmann::json Display(const AskRequest& request, tools::PromptOutcome outcome,
                       const std::vector<AskSlot>& slots) {
    nlohmann::json questions = nlohmann::json::array();
    for (std::size_t i = 0; i < request.questions.size(); ++i) {
        nlohmann::json wire = nlohmann::json::object();
        wire["header"] = request.questions[i].header;
        wire["question"] = request.questions[i].question;
        wire["selected"] = i < slots.size() ? slots[i].selected : std::vector<std::string>{};
        wire["other"] = i < slots.size() ? slots[i].other : std::string{};
        questions.push_back(std::move(wire));
    }
    nlohmann::json display = nlohmann::json::object();
    display["kind"] = kPromptKind;
    display["outcome"] = OutcomeName(outcome);
    display["questions"] = std::move(questions);
    return display;
}

}  // namespace

class AskTool final : public tools::Tool {
public:
    AskTool() : spec_(MakeSpec()) {}

    const tools::ToolSpec& spec() const override { return spec_; }

    // One modal slot per session tab; two concurrent asks of one round would
    // overwrite each other's prompt client-side. Runs serialized on the
    // session worker like bash.
    bool parallel_safe() const override { return false; }

    tools::ToolResult execute(const nlohmann::json& input, tools::ToolContext& ctx) override {
        // Input shape first: a model that sends garbage gets the schema error
        // it can fix, whether or not this session can ask at all.
        AskRequest request;
        if (const auto error = ParseQuestions(input, request)) {
            return {true, *error};
        }

        tools::PromptResult reply;   // Unavailable unless a broker says otherwise
        if (ctx.prompt_user) reply = ctx.prompt_user({kPromptKind, ToPayload(request)});

        std::vector<AskSlot> slots;
        tools::PromptOutcome outcome = reply.outcome;
        if (outcome == tools::PromptOutcome::Answered) {
            slots = ReadAnswer(request, reply.answer);
            // Submitted with nothing picked anywhere: that is a dismissal,
            // not an answer, and the model should hear it the same way.
            const bool any = std::any_of(slots.begin(), slots.end(), [](const AskSlot& slot) {
                return !slot.selected.empty() || !slot.other.empty();
            });
            if (!any) outcome = tools::PromptOutcome::Dismissed;
        }

        tools::ToolResult result;
        switch (outcome) {
            case tools::PromptOutcome::Answered:
                for (std::size_t i = 0; i < request.questions.size(); ++i) {
                    if (!result.content_text.empty()) result.content_text += "\n";
                    result.content_text += FormatAnswer(i, request.questions[i], slots[i]);
                }
                break;
            case tools::PromptOutcome::Dismissed: result.content_text = kDismissedText; break;
            case tools::PromptOutcome::TimedOut: result.content_text = kTimedOutText; break;
            case tools::PromptOutcome::Cancelled: result.content_text = kCancelledText; break;
            case tools::PromptOutcome::Unavailable: result.content_text = kUnavailableText; break;
        }
        result.display = Display(request, outcome, slots);
        return result;
    }

    // The tool row's one-liner while the question waits: the first question,
    // and how many follow it.
    std::string Summary(const nlohmann::json& input) const override {
        const auto questions = input.find("questions");
        if (questions == input.end() || !questions->is_array() || questions->empty() ||
            !(*questions)[0].is_object()) {
            return {};
        }
        const auto question = (*questions)[0].find("question");
        if (question == (*questions)[0].end() || !question->is_string()) return {};
        std::string summary = OneLineOf(question->get<std::string>());
        if (questions->size() > 1) {
            summary += " (+" + std::to_string(questions->size() - 1) + " more)";
        }
        return summary;
    }

    // The question text is the disclosure: an operator who pins this tool to
    // Ask via per_tool_overrides should see what would be asked.
    tools::PermissionDisclosure Disclose(const nlohmann::json& input,
                                         const tools::ToolContext& ctx) const override {
        (void)ctx;
        tools::PermissionDisclosure disclosure;
        std::string first;
        std::size_t more = 0;
        if (input.is_object() && input.contains("questions") && input.at("questions").is_array() &&
            !input.at("questions").empty() && input.at("questions")[0].is_object()) {
            more = input.at("questions").size() - 1;
            // value() throws type_error on a non-string question: a gated
            // call would fail as "tool threw" instead of reaching execute's
            // own schema error.
            const auto& question = input.at("questions")[0];
            const auto it = question.find("question");
            if (it != question.end() && it->is_string()) first = it->get<std::string>();
        }
        first = OneLineOf(first);
        if (common::CountCodePoints(first) > agent::kPermissionPreviewChars) {
            first = common::TruncateCodePoints(first, agent::kPermissionPreviewChars) + "...";
        }
        // The count Summary adds: approving the first question approves
        // them all -- so the others are shown too, one line each.
        disclosure.summary = std::string("ask the user") + (first.empty() ? "" : ": " + first) +
                             (more > 0 ? " (+" + std::to_string(more) + " more)" : "");
        for (std::size_t i = 1; i <= more; ++i) {
            const auto& question = input.at("questions")[i];
            std::string text;
            if (question.is_object()) {
                const auto it = question.find("question");
                if (it != question.end() && it->is_string()) text = it->get<std::string>();
            }
            text = OneLineOf(text);
            if (common::CountCodePoints(text) > agent::kPermissionPreviewChars) {
                text = common::TruncateCodePoints(text, agent::kPermissionPreviewChars) + "...";
            }
            if (!disclosure.preview.empty()) disclosure.preview += '\n';
            disclosure.preview += std::to_string(i + 1) + ". " + text;
        }
        disclosure.complete = true;
        return disclosure;
    }

private:
    tools::ToolSpec spec_;
};

}  // namespace minimal::tool_ask

namespace minimal::tool_ask {

std::unique_ptr<tools::Tool> MakeAskTool() { return std::make_unique<AskTool>(); }

}  // namespace minimal::tool_ask
