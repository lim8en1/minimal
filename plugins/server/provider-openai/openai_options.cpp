#include "openai_options.hpp"

#include <algorithm>
#include <cctype>
#include <initializer_list>
#include <stdexcept>

namespace minimal::provider_openai {

namespace {

using nlohmann::json;

constexpr std::string_view kMaxTokensField = "max_tokens_field";
constexpr std::string_view kAppId = "app_id";

// OpenRouter app attribution (the openrouter dialect's "app_id": true). Every
// request on the entry -- chat and /models discovery alike -- carries the
// project's identity, so usage is credited to it on OpenRouter's app
// leaderboard: the same opt-in opencode bakes into its openrouter provider.
// HTTP-Referer is the app's identity (without it no app page exists);
// X-OpenRouter-Title names it and X-OpenRouter-Categories files it in the
// marketplace. An explicit "headers" entry of the same name wins (the file's
// native-keys-always-win rule), so an operator can rebrand or point the
// referer elsewhere without losing the rest.
//
// Categories: the terminal client is a cli-agent, and the harness is
// general-purpose rather than coding-only, so personal-agent. Two is
// OpenRouter's per-request cap, and it MERGES each request's categories into
// the app's set with no header to withdraw one -- every category sent here is
// permanent, so add one only deliberately.
constexpr const char* kAppAttributionTitle = "minimal";
// The project site, not the repository: the referer is the app's identity, and
// OpenRouter shows the referer site's favicon as the app's icon -- github.com's
// could never be the project's own.
constexpr const char* kAppAttributionReferer = "https://lim8en1.github.io/minimal/";
constexpr const char* kAppAttributionCategories = "cli-agent,personal-agent";

// HTTP header names are case-insensitive (RFC 9110 §5.1): an operator's
// "x-openrouter-title" must suppress the synthesized one, not ride beside it.
bool HeaderNameEquals(std::string_view a, std::string_view b) {
    return std::ranges::equal(a, b, [](unsigned char x, unsigned char y) {
        return std::tolower(x) == std::tolower(y);
    });
}

// Appends the attribution headers an explicit "headers" entry does not
// already cover. A synthesized header is suppressed by any of its names: the
// legacy X-Title still works on OpenRouter, so an operator who set it would
// otherwise send two competing titles.
void AppendAppAttribution(std::vector<std::pair<std::string, std::string>>& headers) {
    struct Synthesized {
        std::initializer_list<std::string_view> names;  // first is the one sent
        const char* value;
    };
    const Synthesized synthesized[] = {
        {{"HTTP-Referer"}, kAppAttributionReferer},
        {{"X-OpenRouter-Title", "X-Title"}, kAppAttributionTitle},
        {{"X-OpenRouter-Categories"}, kAppAttributionCategories},
    };
    for (const auto& header : synthesized) {
        const bool present = std::ranges::any_of(headers, [&](const auto& existing) {
            return std::ranges::any_of(header.names, [&](std::string_view name) {
                return HeaderNameEquals(existing.first, name);
            });
        });
        if (!present) headers.emplace_back(std::string(*header.names.begin()), header.value);
    }
}

bool AppIdOn(const llm::ProviderConfig& config) {
    if (config.dialect != kDialectOpenRouter || !config.options.is_object()) return false;
    const auto it = config.options.find(std::string(kAppId));
    return it != config.options.end() && it->is_boolean() && it->get<bool>();
}

[[noreturn]] void Reject(const std::string& where, const std::string& message) {
    throw std::runtime_error(where + ": " + message);
}

}  // namespace

void ValidateOpenAiEntry(const json& entry, const std::string& where) {
    if (!entry.is_object()) return;
    const auto backend = entry.find("backend");
    if (backend == entry.end() || *backend != "openai") return;

    std::string dialect;
    if (const auto it = entry.find("dialect"); it != entry.end() && it->is_string()) {
        dialect = it->get<std::string>();
        if (!dialect.empty() && dialect != kDialectOpenRouter && dialect != kDialectLiteLlm) {
            Reject(where, "dialect '" + dialect + "' is not one the openai backend knows "
                          "(available: " + std::string(kDialectLiteLlm) + ", " +
                          std::string(kDialectOpenRouter) + "; omit it for the plain protocol)");
        }
    }

    const auto options = entry.find("options");
    if (options == entry.end() || !options->is_object()) return;
    for (const auto& [key, value] : options->items()) {
        if (key.starts_with("//")) continue;  // a comment, as in every config file
        const std::string field = "options." + key;
        if (key == kMaxTokensField) {
            // Newer OpenAI models reject the legacy key; anything but these
            // two is a typo no backend understands.
            if (value != "max_tokens" && value != "max_completion_tokens") {
                Reject(where, field + ": must be \"max_tokens\" or \"max_completion_tokens\"");
            }
        } else if (key == kAppId) {
            if (dialect != kDialectOpenRouter) {
                Reject(where, field + ": is an option of the openrouter dialect; set "
                              "\"dialect\": \"openrouter\" to use it");
            }
            // "app_id" suggests a string; a typo'd value must fail HERE, not
            // surface as an unexplained missing header on the wire.
            if (!value.is_boolean()) Reject(where, field + ": must be a boolean");
        } else {
            std::string known = std::string(kMaxTokensField);
            if (dialect == kDialectOpenRouter) known += ", " + std::string(kAppId);
            Reject(where, field + ": unknown option (known for this entry: " + known + ")");
        }
    }
}

std::string MaxTokensField(const llm::ProviderConfig& config) {
    if (config.options.is_object()) {
        const auto it = config.options.find(std::string(kMaxTokensField));
        if (it != config.options.end() && it->is_string()) return it->get<std::string>();
    }
    return "max_tokens";
}

bool FetchesModelInfo(const llm::ProviderConfig& config) {
    return config.dialect == kDialectLiteLlm;
}

std::vector<std::pair<std::string, std::string>> EntryHeaders(const llm::ProviderConfig& config) {
    auto headers = config.headers;
    if (AppIdOn(config)) AppendAppAttribution(headers);
    return headers;
}

}  // namespace minimal::provider_openai
