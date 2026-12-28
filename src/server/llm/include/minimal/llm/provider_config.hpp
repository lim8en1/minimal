#pragma once

// One resolved providers.json connection, as a provider is constructed with
// it and a preset carries it. Apart from provider.hpp so a preset header does
// not pull in the provider interface and the whole chat model behind it.

#include <chrono>
#include <string>
#include <utility>
#include <vector>

#include <nlohmann/json.hpp>

#include "minimal/common/net_policy.hpp"
#include "minimal/common/secret_handle.hpp"
#include "minimal/llm/timeout_policy.hpp"

namespace minimal::llm {

struct ProviderConfig {
    std::string base_url;
    // Read per request (Get), so a secret stored with /secret set reaches the
    // next request. Unconfigured for a keyless server.
    common::SecretHandle api_key;
    std::string model_name;
    // Extra HTTP headers from providers.json ("headers": {"X-Thing": "value"}).
    // The bundled chat providers
    // append these after their own required headers; a header duplicating one
    // the provider already sets (Content-Type, the auth header) is the
    // operator's to avoid.
    std::vector<std::pair<std::string, std::string>> headers;
    // The platform the backend talks to, for a backend that speaks one wire
    // protocol to many ("openrouter", "litellm" for the openai backend).
    // Empty is the plain protocol. providers.json's "dialect"; core never
    // reads it -- the backend plugin resolves and validates it.
    std::string dialect;
    // The entry's backend-specific options (providers.json's "options"), an
    // object core carries without reading. A backend plugin that owns
    // options validates the keys at parse time (its ProviderEntryTranslator)
    // and reads them per request -- for provider-openai a key it and its
    // dialect do not own is an error. A backend that owns none (anthropic)
    // registers no check, and the object is unread.
    nlohmann::json options = nlohmann::json::object();
    std::chrono::milliseconds connect_timeout = common::kDefaultConnectTimeout;
    std::chrono::milliseconds request_timeout = kDefaultRequestTimeout;
    std::chrono::milliseconds stream_idle_timeout = kDefaultStreamIdleTimeout;
    // Longest wait for the FIRST response byte once the request is fully sent.
    // Longer than the idle timeout because a local backend prefilling a
    // 300k-1M token prompt legitimately says nothing for minutes; a cancel
    // still lands within about a second (ChatRequest::should_abort). 0 = use
    // stream_idle_timeout.
    std::chrono::milliseconds first_byte_timeout = kDefaultFirstByteTimeout;
};

}  // namespace minimal::llm
