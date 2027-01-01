#include "openai_options.hpp"

#include <algorithm>
#include <exception>
#include <stdexcept>
#include <string_view>

#include "minimal/common/logger.hpp"
#include "openai_model_catalog.hpp"

namespace minimal::provider_openai {

namespace {

using nlohmann::json;

// The options the plugin itself reads, whatever the dialect.
constexpr std::string_view kMaxTokensField = "max_tokens_field";
constexpr std::string_view kReasoningReplay = "reasoning_replay";

[[noreturn]] void Reject(const std::string& where, const std::string& message) {
    throw std::runtime_error(where + ": " + message);
}

bool Owns(const Dialect& dialect, const std::string& key) {
    const auto keys = dialect.OptionKeys();
    return std::find(keys.begin(), keys.end(), key) != keys.end();
}

// The message for an option nobody on this entry owns. When a loaded
// dialect owns it, the fix is selecting that dialect, so it says so.
std::string UnknownOption(const plugins::ServiceRegistry* services, const Dialect& selected,
                          const std::string& key) {
    std::vector<std::string> owners;
    for (const auto& name : AvailableDialects(services)) {
        const Dialect* other = FindDialect(services, name);
        if (other != nullptr && other != &selected && Owns(*other, key)) owners.push_back(name);
    }
    if (owners.size() == 1) {
        return "options." + key + ": is an option of the " + owners[0] + " dialect; set "
               "\"dialect\": \"" + owners[0] + "\" to use it";
    }
    if (!owners.empty()) {
        std::string named;
        for (const auto& owner : owners) named += (named.empty() ? "" : ", ") + owner;
        return "options." + key + ": is an option of the " + named + " dialects; set "
               "\"dialect\" to the one this entry speaks";
    }
    std::string known = std::string(kMaxTokensField) + ", " + std::string(kReasoningReplay);
    for (const auto& own : selected.OptionKeys()) known += ", " + own;
    return "options." + key + ": unknown option (known for this entry: " + known + ")";
}

// The plain protocol's /models rows carry no window or cap; a dialect reads
// them from its platform's listing. Without one, discovered models get a
// window only from metadata enrichment or the entry's own default, and
// compaction never fires on the rest -- by design, but silent, so it is said
// once at startup. An entry that sets context_window_tokens has its answer.
void WarnDiscoveryWithoutDialect(const json& entry, const std::string& where) {
    const auto discover = entry.find("discover");
    if (discover == entry.end() || !discover->is_boolean() || !discover->get<bool>()) return;
    if (entry.contains("context_window_tokens")) return;
    common::DefaultLogger().warn(
        "{}: \"discover\": true with no \"dialect\": the plain protocol's model listing carries "
        "no context window or output cap, so a discovered model has one only if metadata "
        "enrichment knows it, and compaction never fires on the others; set \"dialect\" to the "
        "platform behind the endpoint (llamacpp, vllm, litellm, ...) or a provider-level "
        "\"context_window_tokens\"",
        where);
}

// The parameters keys the openrouter dialect consumes. Before the dialect
// split every openai entry consumed them, so a config written then may still
// carry them on a plain entry. They pass through now (a gateway may want
// them), but that change is said once per entry, naming each key.
bool OpenRouterKey(std::string_view key, const json& value) {
    return key == "cache_control" || key == "cache_ttl" ||
           (key == "session_id" && value.is_boolean());
}

// Collects, into `keys`, the openrouter-dialect keys in a `parameters` object
// that `dialect` does not consume.
void CollectSentAsIs(const json* parameters, const Dialect& dialect, std::vector<std::string>& keys) {
    if (parameters == nullptr || !parameters->is_object()) return;
    for (const auto& [key, value] : parameters->items()) {
        if (!OpenRouterKey(key, value) || dialect.ConsumesParameter(key, value)) continue;
        if (std::find(keys.begin(), keys.end(), key) == keys.end()) keys.push_back(key);
    }
}

// `parameters` of a node and of each of its object-form variants.
void CollectFromNode(const json& node, const Dialect& dialect, std::vector<std::string>& keys) {
    if (!node.is_object()) return;
    if (const auto it = node.find("parameters"); it != node.end()) CollectSentAsIs(&*it, dialect, keys);
    const auto variants = node.find("variants");
    if (variants == node.end() || !variants->is_object()) return;
    for (const auto& variant : *variants) {
        if (variant.is_object() && variant.contains("parameters")) {
            CollectSentAsIs(&variant.at("parameters"), dialect, keys);
        }
    }
}

void WarnOpenRouterParameters(const json& entry, const std::string& where, const Dialect& dialect) {
    std::vector<std::string> keys;
    CollectFromNode(entry, dialect, keys);
    if (const auto models = entry.find("models"); models != entry.end() && models->is_object()) {
        for (const auto& model : *models) CollectFromNode(model, dialect, keys);
    }
    if (keys.empty()) return;
    std::string named;
    for (const auto& key : keys) named += (named.empty() ? "" : ", ") + key;
    common::DefaultLogger().warn(
        "{}: parameters {} {} of the openrouter dialect, which this entry does not select; "
        "sent as-is as top-level body fields",
        where, named, keys.size() == 1 ? "is a key" : "are keys");
}

}  // namespace

void StampDialect(json& entry) {
    if (!entry.is_object() || entry.value("backend", json()) != "openai") return;
    const auto models = entry.find("models");
    if (models == entry.end() || !models->is_object()) return;
    const auto dialect = entry.find("dialect");
    const bool named = dialect != entry.end() && dialect->is_string() &&
                       !dialect->get_ref<const std::string&>().empty();
    const std::string key(kDialectMetadataKey);
    for (auto& [name, model] : models->items()) {
        if (!model.is_object()) continue;
        // The host's stamp, never the operator's (ParseModelList's rule): one
        // written into an entry without a dialect is dropped, or the variant
        // params would read a dialect's ladder the requests never speak.
        if (!named) {
            if (const auto metadata = model.find("metadata");
                metadata != model.end() && metadata->is_object()) {
                metadata->erase(key);
            }
            continue;
        }
        json& metadata = model["metadata"];
        if (metadata.is_null()) metadata = json::object();
        if (!metadata.is_object()) continue;
        metadata[key] = *dialect;
    }
}

void ValidateOpenAiEntry(const json& entry, const std::string& where,
                         const plugins::ServiceRegistry* services) {
    if (!entry.is_object()) return;
    const auto backend = entry.find("backend");
    if (backend == entry.end() || *backend != "openai") return;

    std::string name;
    if (const auto it = entry.find("dialect"); it != entry.end()) {
        // Not a non-empty string: core's own parse names it, and an option
        // error here would only point at the wrong fix.
        if (!it->is_string() || it->get_ref<const std::string&>().empty()) return;
        name = it->get<std::string>();
    }
    const Dialect* dialect = FindDialect(services, name);
    if (dialect == nullptr) {
        common::DefaultLogger().warn("{}: {}; it fails when used, and its options are not checked",
                                     where, MissingDialectMessage(services, name));
    } else {
        if (name.empty()) WarnDiscoveryWithoutDialect(entry, where);
        WarnOpenRouterParameters(entry, where, *dialect);
    }

    const auto options = entry.find("options");
    json owned = json::object();
    if (options == entry.end() || !options->is_object()) {
        // No options at all: the selected dialect still rules on that (one
        // with a required option refuses its absence). A non-object is
        // core's to name.
        if (options != entry.end() || dialect == nullptr) return;
        try {
            dialect->ValidateOptions(owned);
        } catch (const std::exception& error) {
            Reject(where, error.what());
        }
        return;
    }
    for (const auto& [key, value] : options->items()) {
        if (key.starts_with("//")) continue;  // a comment, as in every config file
        if (key == kMaxTokensField) {
            // Newer OpenAI models reject the legacy key; anything but these
            // two is a typo no backend understands.
            if (value != "max_tokens" && value != "max_completion_tokens") {
                Reject(where, "options." + key + ": must be \"max_tokens\" or "
                              "\"max_completion_tokens\"");
            }
        } else if (key == kReasoningReplay) {
            if (!value.is_boolean()) Reject(where, "options." + key + ": must be a boolean");
        } else if (dialect == nullptr) {
            continue;  // the missing dialect's, perhaps: left to the use-time error
        } else if (Owns(*dialect, key)) {
            owned[key] = value;
        } else {
            Reject(where, UnknownOption(services, *dialect, key));
        }
    }
    if (dialect == nullptr) return;
    try {
        dialect->ValidateOptions(owned);
    } catch (const std::exception& error) {
        Reject(where, error.what());
    }
}

std::string MaxTokensField(const llm::ProviderConfig& config) {
    if (config.options.is_object()) {
        const auto it = config.options.find(std::string(kMaxTokensField));
        if (it != config.options.end() && it->is_string()) return it->get<std::string>();
    }
    return "max_tokens";
}

bool ReplaysReasoning(const llm::ProviderConfig& config) {
    if (!config.options.is_object()) return true;
    const auto it = config.options.find(std::string(kReasoningReplay));
    return it == config.options.end() || !it->is_boolean() || it->get<bool>();
}

std::vector<std::pair<std::string, std::string>> EntryHeaders(const llm::ProviderConfig& config,
                                                              const Dialect& dialect) {
    auto headers = config.headers;
    try {
        dialect.ExtraHeaders(config, headers);
    } catch (const llm::LlmError&) {
        throw;
    } catch (const std::exception& error) {
        throw llm::LlmError(llm::LlmErrorCategory::RequestError,
                            "failed to build request headers: " + std::string(error.what()));
    }
    return headers;
}

}  // namespace minimal::provider_openai
