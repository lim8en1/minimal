#include "openai_options.hpp"

#include <algorithm>
#include <exception>
#include <stdexcept>
#include <string_view>

#include "minimal/common/logger.hpp"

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
    for (const auto& name : AvailableDialects(services)) {
        const Dialect* other = FindDialect(services, name);
        if (other != nullptr && other != &selected && Owns(*other, key)) {
            return "options." + key + ": is an option of the " + name + " dialect; set "
                   "\"dialect\": \"" + name + "\" to use it";
        }
    }
    std::string known = std::string(kMaxTokensField) + ", " + std::string(kReasoningReplay);
    for (const auto& own : selected.OptionKeys()) known += ", " + own;
    return "options." + key + ": unknown option (known for this entry: " + known + ")";
}

}  // namespace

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
    dialect.ExtraHeaders(config, headers);
    return headers;
}

}  // namespace minimal::provider_openai
