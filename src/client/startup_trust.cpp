#include "minimal/client/startup_trust.hpp"

#include <nlohmann/json.hpp>

namespace minimal::client {

std::optional<TrustQuestion> TrustQuestionFrom(std::string_view status_json) {
    const auto status = nlohmann::json::parse(status_json, nullptr, /*allow_exceptions=*/false);
    if (!status.is_object()) return std::nullopt;
    if (status.value("mode", "") != "trusted") return std::nullopt;
    if (status.value("decision", "") != "undecided") return std::nullopt;
    const std::string root = status.value("root", "");
    if (root.empty()) return std::nullopt;
    TrustQuestion question;
    question.root = root;
    question.title = "Trust " + root + "?";
    question.detail =
        "Trusted, its own agents, skills, commands and saved memory load in every session "
        "under this directory (found now: " +
        status.value("found", std::string("nothing")) +
        "). Repository content can steer the model; trust only code you would run.\n"
        "yes: trust it. no: don't, and don't ask again. quit: exit without deciding.\n"
        "Change it later with /trust-directory or /untrust-directory.";
    return question;
}

}  // namespace minimal::client
