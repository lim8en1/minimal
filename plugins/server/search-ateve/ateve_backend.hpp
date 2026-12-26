#pragma once

#include <memory>

#include "minimal/ext/tools-web/search_backend.hpp"

namespace minimal::search_ateve {

// "tools-web.search.ateve": the Ateve Search API
// (https://docs.ateve.ai/api-reference/search.md).
//   request   POST <api_url> (https://api.ateve.ai/v1/search),
//             `Authorization: Bearer <key>`, `Content-Type: application/json`,
//             body {"query": <query>, "max_results": <n>} (n at most 100)
//   response  {"id", "created", "latency_ms", "query", "results": [{"title",
//             "url", "snippet", ...}]}; an empty "results" is no results
//   errors    {"id", "error": {"code", "message", "type", "param"}}, with
//             X-Request-Id on every response and Retry-After and
//             X-Ateve-Limit-Scope on a 429
inline constexpr const char* kBackendName = "ateve";

std::unique_ptr<tools_web::SearchBackend> MakeAteveBackend();

}  // namespace minimal::search_ateve
