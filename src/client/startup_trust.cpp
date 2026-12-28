#include "minimal/client/startup_trust.hpp"

#include <nlohmann/json.hpp>

namespace minimal::client {
namespace {

// The string field, or `fallback` when absent or not a string. Not
// json::value(): that throws type_error on a present field of another type,
// and the answer is a plugin's -- a wrong-typed field is an unparseable
// answer (nullopt), never an exception out of the TUI's startup.
std::string StringField(const nlohmann::json& object, const char* key,
                        std::string fallback = {}) {
    const auto it = object.find(key);
    return it != object.end() && it->is_string() ? it->get<std::string>() : std::move(fallback);
}

}  // namespace

std::optional<TrustQuestion> TrustQuestionFrom(std::string_view status_json) {
    const auto status = nlohmann::json::parse(status_json, nullptr, /*allow_exceptions=*/false);
    if (!status.is_object()) return std::nullopt;
    if (StringField(status, "mode") != "trusted") return std::nullopt;
    if (StringField(status, "decision") != "undecided") return std::nullopt;
    const std::string root = StringField(status, "root");
    if (root.empty()) return std::nullopt;
    TrustQuestion question;
    question.root = root;
    question.title = "Trust " + root + "?";
    // Generic on purpose: what a project can carry is the plugins' to say
    // (the "found" list), and the commands that change the answer later are
    // a plugin's too -- core names neither.
    question.detail =
        "Trusted, the project content it carries loads in every session under this "
        "directory (found now: " +
        StringField(status, "found", "nothing") +
        "). Repository content can steer the model; trust only code you would run.\n"
        "yes: trust it. no: don't, and don't ask again. quit: exit without deciding.\n"
        "The answer is remembered; it can be changed later.";
    return question;
}

}  // namespace minimal::client
