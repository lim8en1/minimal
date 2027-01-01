#pragma once

// The openai backend's providers.json "dialect" and "options": which values
// an entry may hold, checked when the entry is parsed, and the headers they
// put on the wire.
//
// The plain protocol owns two options, "max_tokens_field" and
// "reasoning_replay". A dialect plugin owns the keys its OptionKeys() names
// and checks their values; a key nobody owns is a parse error -- strict, like every other config key -- so an
// option of a dialect the entry did not select is refused too.
//
// A dialect no loaded plugin provides is NOT a parse error: the plugin may be
// disabled on purpose, and the entry may never be used. It is a warning
// naming what is loaded, and an error when the entry is used (the provider
// factory, the model catalog). Its options cannot be checked without it, so
// they are left to that error too.
//
// Two more warnings, each time the entry is parsed (startup, and a re-read
// on a plugin disable), say what an entry gets silently:
// "discover": true with no dialect and no context_window_tokens (the plain
// listing carries no window, so compaction may never fire), and a
// "parameters" key the openrouter dialect consumes (cache_control, cache_ttl,
// a boolean session_id) on an entry whose dialect does not -- it goes on the
// wire as-is.

#include <string>
#include <utility>
#include <vector>

#include <nlohmann/json.hpp>

#include "minimal/config/provider_config_extensions.hpp"
#include "minimal/llm/provider.hpp"
#include "minimal/plugins/service_registry.hpp"
#include "openai_dialects.hpp"

namespace minimal::provider_openai {

// Throws std::runtime_error naming `where` ("provider 'x'") when an openai
// entry's options carry a key neither the plugin nor the selected dialect
// owns, or a value of the wrong shape. Entries of other backends, and shapes
// core itself rejects (a non-string or empty dialect, non-object options),
// pass untouched: core's parse names those. `services` is where the dialects are
// looked up (null: none are loaded).
void ValidateOpenAiEntry(const nlohmann::json& entry, const std::string& where,
                         const plugins::ServiceRegistry* services);

// Names an openai entry's dialect in each of its static models' metadata
// (kDialectMetadataKey), as a listing does for the models it lists: the
// variant params see only a model's metadata, and a static model's rungs
// are the dialect's to spell too (llama.cpp's @none). An entry without a
// dialect has the key dropped from its models' metadata instead (it is the
// host's stamp, never the operator's); any other backend's entry is left
// alone, and a model whose metadata is not an object is core's to reject
// (with a dialect, a null one is stamped as an empty one).
void StampDialect(nlohmann::json& entry);

// ValidateOpenAiEntry and StampDialect as a providers.json translator.
// Translators run in plugin load order and each sees the one before's
// output. They run once every plugin has loaded, so every dialect that will
// ever be there is. What they write is parsed, never saved.
class OpenAiEntryValidator final : public config::ProviderEntryTranslator {
public:
    explicit OpenAiEntryValidator(const plugins::ServiceRegistry* services) : services_(services) {}

    void Translate(nlohmann::json& entry, const std::string& where) const override {
        ValidateOpenAiEntry(entry, where, services_);
        StampDialect(entry);
    }

private:
    const plugins::ServiceRegistry* services_;
};

// The JSON body key the output cap is sent under: options.max_tokens_field,
// else "max_tokens".
std::string MaxTokensField(const llm::ProviderConfig& config);

// Whether the entry sends earlier reasoning back to the model that wrote it:
// options.reasoning_replay, default true (openai_request.hpp).
bool ReplaysReasoning(const llm::ProviderConfig& config);

// The headers every request on the entry carries, chat and discovery alike:
// the entry's own "headers", then whatever the dialect adds. A dialect hook
// that throws is a request that cannot be built: an llm::LlmError
// (RequestError), on both paths.
std::vector<std::pair<std::string, std::string>> EntryHeaders(const llm::ProviderConfig& config,
                                                              const Dialect& dialect);

}  // namespace minimal::provider_openai
