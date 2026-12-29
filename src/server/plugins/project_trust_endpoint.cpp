#include "minimal/plugins/project_trust_endpoint.hpp"

#include <filesystem>

#include <nlohmann/json.hpp>

namespace minimal::plugins {

namespace {

const char* ModeName(config::ProjectLocalMode mode) {
    switch (mode) {
        case config::ProjectLocalMode::kAll: return "all";
        case config::ProjectLocalMode::kNone: return "none";
        case config::ProjectLocalMode::kTrusted: return "trusted";
    }
    return "trusted";
}

const char* DecisionName(config::TrustDecision decision) {
    switch (decision) {
        case config::TrustDecision::kTrusted: return "trusted";
        case config::TrustDecision::kDeclined: return "declined";
        case config::TrustDecision::kUndecided: return "undecided";
    }
    return "undecided";
}

std::string Error(const std::string& message) { return nlohmann::json{{"error", message}}.dump(); }

}  // namespace

std::string ProjectTrustEndpoint::Call(const std::string& method, const std::string& json_payload) {
    const auto payload = nlohmann::json::parse(json_payload, nullptr, /*allow_exceptions=*/false);
    if (!payload.is_object()) return Error("payload must be a JSON object");
    // The client's directory, as CreateSession would get it: only an absolute
    // path names one (a relative one would resolve against the server's cwd).
    std::filesystem::path project_root;
    if (const auto it = payload.find("project_root"); it != payload.end() && it->is_string()) {
        project_root = it->get<std::string>();
    }
    if (!project_root.is_absolute()) project_root.clear();
    const std::filesystem::path root = config::ProjectTrust::RootFor(project_root);

    if (method == "status") {
        return nlohmann::json{{"mode", ModeName(trust_.mode())},
                              {"root", root.string()},
                              {"decision", DecisionName(trust_.Decision(root))},
                              // What THIS directory would load: its own dirs up to the
                              // root, as a session there walks them -- the root's alone
                              // missed content nearer the directory.
                              {"found", root.empty() ? "nothing"
                                                     : trust_.Inspect(project_root).Describe()}}
            .dump();
    }
    if (method == "decide") {
        const auto it = payload.find("trust");
        if (it == payload.end() || !it->is_boolean()) return Error("decide needs \"trust\": true or false");
        if (trust_.mode() != config::ProjectLocalMode::kTrusted) {
            return Error(std::string("project_local.mode is \"") + ModeName(trust_.mode()) +
                         "\": there is nothing to decide");
        }
        if (root.empty()) return Error("no project directory");
        // A directory that is there: an answer recorded for a path nothing
        // has created yet would hold for whatever is created there later.
        std::error_code ec;
        if (!std::filesystem::is_directory(project_root, ec)) {
            return Error("not a directory: " + project_root.string());
        }
        std::string error;
        const bool ok = it->get<bool>() ? trust_.Trust(root, error) : trust_.Decline(root, error);
        if (!ok) return Error("could not record the answer: " + error);
        return nlohmann::json{{"root", root.string()},
                              {"decision", DecisionName(trust_.Decision(root))}}
            .dump();
    }
    return Error("unknown method: " + method);
}

}  // namespace minimal::plugins
