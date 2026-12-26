#pragma once

// The openai backend's providers.json "dialect" and "options": which values
// this plugin accepts, checked when the entry is parsed, and what they change
// on the wire.
//
// The plain protocol owns one option, "max_tokens_field". The two platform
// dialects are still built in here: "openrouter" (option "app_id", the
// app-attribution headers) and "litellm" (the /model/info enrichment). An
// option belongs to the plugin or to one dialect, and a key nobody owns is a
// parse error -- strict, like every other config key -- so an option of a
// dialect the entry did not select is refused too.

#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include <nlohmann/json.hpp>

#include "minimal/config/provider_config_extensions.hpp"
#include "minimal/llm/provider.hpp"

namespace minimal::provider_openai {

inline constexpr std::string_view kDialectOpenRouter = "openrouter";
inline constexpr std::string_view kDialectLiteLlm = "litellm";

// Throws std::runtime_error naming `where` ("provider 'x'") when an openai
// entry selects a dialect this plugin does not know, or its options carry a
// key neither the plugin nor the selected dialect owns, or a value of the
// wrong shape. Entries of other backends, and shapes core itself rejects (a
// non-string dialect, non-object options), pass untouched: core's parse
// names those.
void ValidateOpenAiEntry(const nlohmann::json& entry, const std::string& where);

// ValidateOpenAiEntry as a providers.json translator that rewrites nothing.
// Translators run in plugin load order and each sees the one before's output;
// opencode-compat's, which turns an opencode-shaped entry into core's shape,
// loads first (bundled plugins load sorted by name).
class OpenAiEntryValidator final : public config::ProviderEntryTranslator {
public:
    void Translate(nlohmann::json& entry, const std::string& where) const override {
        ValidateOpenAiEntry(entry, where);
    }
};

// The JSON body key the output cap is sent under: options.max_tokens_field,
// else "max_tokens".
std::string MaxTokensField(const llm::ProviderConfig& config);

// Whether model discovery also fetches <url>/model/info: the litellm dialect.
bool FetchesModelInfo(const llm::ProviderConfig& config);

// The headers every request on the entry carries, chat and discovery alike:
// the entry's own "headers", then -- for the openrouter dialect with
// options.app_id -- OpenRouter's app-attribution headers that no own header
// already covers.
std::vector<std::pair<std::string, std::string>> EntryHeaders(const llm::ProviderConfig& config);

}  // namespace minimal::provider_openai
