#include "litellm_dialect.hpp"

#include <limits>
#include <stdexcept>
#include <utility>

#include "minimal/common/logger.hpp"
#include "minimal/llm/json_depth.hpp"

namespace minimal::openai_litellm {

namespace {

using nlohmann::json;

// A positive integer field of `node` within T's range, or nullopt: a
// non-positive or fractional value is a misparse or a hostile entry, and
// storing it would make compaction fire every turn or cap every request at
// nothing.
template <typename T>
std::optional<T> PositiveField(const json& node, const char* field) {
    if (!node.is_object() || !node.contains(field) || !node.at(field).is_number_integer()) {
        return std::nullopt;
    }
    const std::int64_t value = node.at(field).get<std::int64_t>();
    if (value <= 0 || value > std::numeric_limits<T>::max()) return std::nullopt;
    return static_cast<T>(value);
}

// A flag of the /model/info row: nullopt when absent or not a boolean.
std::optional<bool> Flag(const json& info, const std::string& name) {
    const auto it = info.find(name);
    if (it == info.end() || !it->is_boolean()) return std::nullopt;
    return it->get<bool>();
}

}  // namespace

std::map<std::string, json> ParseModelInfo(const std::string& body) {
    // The body is a remote's (up to the catalog cap), and nesting that deep
    // overflows the parser's stack.
    if (!llm::JsonDepthWithinLimit(body)) {
        throw std::runtime_error("model info: response exceeds the JSON nesting limit");
    }
    json doc;
    try {
        doc = json::parse(body);
    } catch (const json::exception&) {
        throw std::runtime_error("model info: response is not valid JSON");
    }
    if (!doc.is_object() || !doc.contains("data") || !doc.at("data").is_array()) {
        throw std::runtime_error("model info: expected an object with a \"data\" array");
    }

    std::map<std::string, json> out;
    for (auto& entry : doc.at("data")) {
        if (!entry.is_object()) continue;
        // Same rule as the listing's id-less row: a row that cannot be
        // matched to a listed id is skipped, not fatal.
        if (!entry.contains("model_name") || !entry.at("model_name").is_string() ||
            entry.at("model_name").get<std::string>().empty()) {
            continue;
        }
        if (!entry.contains("model_info") || !entry.at("model_info").is_object()) continue;
        // MOVED, not copied: a gateway's info body runs to megabytes. A
        // repeated name is one alias over several deployments of the same
        // model; the first row stands rather than a merge that would have to
        // invent which deployment's flags win.
        out.emplace(entry.at("model_name").get<std::string>(), std::move(entry.at("model_info")));
    }
    return out;
}

std::size_t MergeModelInfo(std::vector<llm::DiscoveredModel>& models, std::map<std::string, json> info) {
    const LiteLlmDialect dialect;
    std::size_t enriched = 0;
    for (auto& model : models) {
        const auto it = info.find(model.id);
        if (it == info.end()) continue;  // the listing's row stands alone
        // The listing's numbers stand; where it left a gap, /model/info's
        // fill it (the same spellings) -- else compaction stayed off for a
        // model whose window had been fetched.
        if (!model.context_window_tokens) model.context_window_tokens = dialect.ContextWindow(it->second);
        if (!model.max_tokens) model.max_tokens = dialect.OutputCap(it->second);
        model.metadata["model_info"] = std::move(it->second);
        ++enriched;
    }
    return enriched;
}

std::optional<std::int64_t> LiteLlmDialect::ContextWindow(const json& row) const {
    // The input limit, which is what compaction measures.
    return PositiveField<std::int64_t>(row, "max_input_tokens");
}

std::optional<int> LiteLlmDialect::OutputCap(const json& row) const {
    return PositiveField<int>(row, "max_output_tokens");
}

void LiteLlmDialect::EnrichCatalog(const llm::ProviderConfig& config,
                                   std::vector<llm::DiscoveredModel>& models,
                                   const ext::provider_openai::CatalogFetch& fetch) const {
    // The endpoint is a bonus; its absence must not read as "the backend
    // serves nothing". Degrades, but says so: a failing route (a 401 on it,
    // a wrong base path) would otherwise leave no @effort variants and no
    // trace why.
    try {
        MergeModelInfo(models, ParseModelInfo(fetch("model/info")));
    } catch (const std::exception& error) {
        common::DefaultLogger().warn("openai-litellm: {}model/info failed: {} -- listing without it",
                                     config.base_url.empty() ? "" : config.base_url + "/",
                                     error.what());
    }
}

std::optional<std::vector<std::string>> LiteLlmDialect::EffortLadder(const json& metadata) const {
    if (!metadata.is_object() || !metadata.contains("model_info") ||
        !metadata.at("model_info").is_object()) {
        return std::nullopt;  // not ours: core's catalog shapes
    }
    const json& info = metadata.at("model_info");
    // Only a definite answer is the proxy's: true is a ladder, false is none.
    // Absent or null says nothing -- LiteLLM leaves it null for models it has
    // no data on -- so core's cross-provider reader (models.dev, OpenRouter)
    // still gets to answer; an empty ladder here would have silenced it.
    const std::optional<bool> reasons = Flag(info, "supports_reasoning");
    if (!reasons) return std::nullopt;
    std::vector<std::string> out;
    if (!*reasons) return out;
    // In ladder order; the bool is whether the proxy maps the rung for any
    // reasoning model (the standard three) or only where a flag says so.
    static const std::pair<const char*, bool> kLadder[] = {
        {"none", false}, {"minimal", false}, {"low", true},  {"medium", true},
        {"high", true},  {"xhigh", false},   {"max", false},
    };
    for (const auto& [word, standard] : kLadder) {
        if (Flag(info, std::string("supports_") + word + "_reasoning_effort").value_or(standard)) {
            out.push_back(word);
        }
    }
    return out;
}

}  // namespace minimal::openai_litellm
