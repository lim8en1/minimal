#include "opencode_providers.hpp"

#include <stdexcept>
#include <string_view>

#include "minimal/common/logger.hpp"

namespace minimal::opencode_compat {

namespace {

// opencode substitutes "{env:NAME}" and "{file:path}" anywhere in its config.
// A whole-value "{env:NAME}" is core's "env:NAME"; any other use of either
// form is refused -- sent verbatim it would go out as the key itself.
std::string TranslateOpencodeKey(const std::string& key, const std::string& where) {
    constexpr std::string_view kEnvOpen = "{env:";
    if (key.size() > kEnvOpen.size() + 1 && key.rfind(kEnvOpen, 0) == 0 && key.back() == '}' &&
        key.find('}') == key.size() - 1) {
        return "env:" + key.substr(kEnvOpen.size(), key.size() - kEnvOpen.size() - 1);
    }
    if (key.find("{env:") != std::string::npos || key.find("{file:") != std::string::npos) {
        throw std::runtime_error("providers.json: " + where +
                                 " options.apiKey uses an opencode substitution this harness "
                                 "does not expand; only a whole-value {env:NAME} is translated "
                                 "(otherwise use \"api_key\": \"secret:NAME\")");
    }
    return key;
}

}  // namespace

// opencode's provider block, mapped onto core's:
//   options.baseURL -> url        (only when url absent; the entry-level
//          options are read only on an opencode-shaped entry, see below)
//   options.apiKey  -> api_key    (only when api_key is absent; a whole-value
//          "{env:NAME}" becomes "env:NAME")
//   options.headers -> headers (core then normalizes either header shape)
//   models.<id>.limit.context  -> context_window_tokens
//   models.<id>.limit.output   -> max_tokens
//   models.<id>.options -> parameters  (opencode's AI SDK spreads a model's
//          `options` into the request body; `parameters` is minimal's verbatim
//          passthrough. Keys already present in a native `parameters` object
//          win, same precedence rule as the provider-level fields above.)
//   models.<id>.name -> dropped (the picker shows the ref id; no display name)
//   npm -> consumed: the AI-SDK package selector maps to a backend kind, and
//          the one package that names a wire shape (@ai-sdk/openai-compatible)
//          is exactly what backend "openai" already speaks.
nlohmann::json TranslateOpencodeProvider(const nlohmann::json& provider, const std::string& where) {
    if (!provider.is_object()) return provider;
    nlohmann::json out = provider;
    // Core has an entry-level "options" too: the backend's own, which core
    // carries unread. The block is opencode's only on an opencode-shaped
    // entry -- one naming an AI-SDK package, or with no core "url" (opencode
    // spells it options.baseURL). A core entry always has a url and no npm.
    const bool opencode_shaped = out.contains("npm") || !out.contains("url");

    if (out.contains("npm") && out.at("npm").is_string()) {
        const std::string npm = out.at("npm").get<std::string>();
        if (!out.contains("backend")) {
            if (npm == "@ai-sdk/openai-compatible") {
                out["backend"] = "openai";
            } else {
                minimal::common::DefaultLogger().warn(
                    "providers.json: {} names npm '{}' with no backend; add \"backend\" "
                    "(the npm package does not select the wire shape here)",
                    where, npm);
            }
        }
        out.erase("npm");
    }

    if (opencode_shaped && out.contains("options") && out.at("options").is_object()) {
        const auto& options = out.at("options");
        if (options.contains("baseURL") && options.at("baseURL").is_string() &&
            !out.contains("url")) {
            out["url"] = options.at("baseURL");
        }
        if (options.contains("apiKey") && options.at("apiKey").is_string() &&
            !out.contains("api_key")) {
            out["api_key"] = TranslateOpencodeKey(options.at("apiKey").get<std::string>(), where);
        }
        if (options.contains("headers") && options.at("headers").is_object() &&
            !out.contains("headers")) {
            out["headers"] = options.at("headers");
        }
        out.erase("options");
    }

    if (out.contains("models") && out.at("models").is_object()) {
        nlohmann::json models = nlohmann::json::object();
        for (const auto& [id, model] : out.at("models").items()) {
            // Not a model object (a typo, a stray list): left as written, so
            // core's own validation names it.
            if (!model.is_object()) {
                models[id] = model;
                continue;
            }
            nlohmann::json normalized = model;
            if (normalized.contains("limit") && normalized.at("limit").is_object()) {
                const auto& limit = normalized.at("limit");
                if (limit.contains("context") && limit.at("context").is_number_integer() &&
                    !normalized.contains("context_window_tokens")) {
                    normalized["context_window_tokens"] = limit.at("context");
                }
                if (limit.contains("output") && limit.at("output").is_number_integer() &&
                    !normalized.contains("max_tokens")) {
                    normalized["max_tokens"] = limit.at("output");
                }
                normalized.erase("limit");
            }
            if (normalized.contains("options")) {
                // opencode spreads a model's `options` into the request body
                // (the AI SDK does the spreading); minimal's equivalent is
                // `parameters`, which the provider builders emit verbatim
                // before the structural fields. Fold the object over with
                // native `parameters` keys winning per-key -- the same
                // "native keys always win" rule the provider-level fields
                // follow. Anything else (a string, an array) is dropped with
                // a trace: a silent ignore turns "unusual but working" into
                // an unexplained routing/sampling failure at request time.
                if (normalized.at("options").is_object()) {
                    nlohmann::json folded = normalized.at("options");
                    if (normalized.contains("parameters") &&
                        normalized.at("parameters").is_object()) {
                        for (const auto& [key, value] : normalized.at("parameters").items()) {
                            folded[key] = value;
                        }
                    }
                    normalized["parameters"] = std::move(folded);
                } else {
                    minimal::common::DefaultLogger().warn(
                        "providers.json: {} model '{}' field \"options\" must be an object and "
                        "was dropped",
                        where, id);
                }
                normalized.erase("options");
            }
            normalized.erase("name");
            models[id] = std::move(normalized);
        }
        out["models"] = std::move(models);
    }
    out.erase("name");  // opencode's display name; core parses entries strictly
    return out;
}


std::optional<std::string> LookupOpencodeKey(const nlohmann::json& auth_doc,
                                             const std::string& provider_name) {
    if (!auth_doc.is_object() || !auth_doc.contains(provider_name)) return std::nullopt;
    const auto& entry = auth_doc.at(provider_name);
    if (!entry.is_object()) return std::nullopt;
    for (const char* key : {"key", "api_key"}) {
        if (entry.contains(key) && entry.at(key).is_string() &&
            !entry.at(key).get<std::string>().empty()) {
            return entry.at(key).get<std::string>();
        }
    }
    return std::nullopt;
}

}  // namespace minimal::opencode_compat
