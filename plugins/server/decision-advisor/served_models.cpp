#include "served_models.hpp"

#include <algorithm>

#include "minimal/plugins/config_check.hpp"
#include "policy.hpp"

namespace minimal::decision_advisor {

std::optional<std::vector<std::string>> ListOpenAiModels(const std::string& base_url,
                                                         const std::string& bearer,
                                                         std::chrono::milliseconds timeout,
                                                         const std::function<bool()>& cancelled,
                                                         std::string& problem) {
    std::string base = base_url;
    while (!base.empty() && base.back() == '/') base.pop_back();
    const plugins::ProbeResult probe = plugins::ProbeHttp(
        base + "/models", bearer.empty() ? "" : "Bearer " + bearer, timeout, cancelled);
    if (!probe.ok) {
        problem = probe.problem;
        return std::nullopt;
    }
    const auto data = probe.body.is_object() ? probe.body.find("data") : probe.body.end();
    if (!probe.body.is_object() || data == probe.body.end() || !data->is_array()) {
        problem = "answered, but not with a model list ({\"data\": [...]}) -- not an "
                  "OpenAI-shaped API?";
        return std::nullopt;
    }
    std::vector<std::string> ids;
    for (const auto& model : *data) {
        if (model.is_object() && model.contains("id") && model.at("id").is_string()) {
            ids.push_back(model.at("id").get<std::string>());
        }
    }
    return ids;
}

std::string ModelsBaseOf(const std::string& endpoint) {
    std::string base = endpoint;
    while (!base.empty() && base.back() == '/') base.pop_back();
    const auto scheme = base.find("://");
    const auto path = base.find('/', scheme == std::string::npos ? 0 : scheme + 3);
    if (path == std::string::npos) return base;   // authority only: the server root
    return base.substr(0, base.rfind('/'));
}

std::optional<std::string> ModelNotServed(const std::string& model,
                                          const std::vector<std::string>& served) {
    if (std::find(served.begin(), served.end(), model) != served.end()) return std::nullopt;
    if (served.empty()) return "not served here (it lists no models)";
    std::string list;
    for (std::size_t i = 0; i < served.size() && i < kServedModelsShown; ++i) {
        list += (list.empty() ? "" : ", ") + served[i];
    }
    if (served.size() > kServedModelsShown) {
        list += ", … (" + std::to_string(served.size()) + " in all)";
    }
    return "not served here (it serves: " + list + ")";
}

}  // namespace minimal::decision_advisor
