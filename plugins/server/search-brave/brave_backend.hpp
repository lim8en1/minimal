#pragma once

#include <memory>

#include "minimal/ext/tools-web/search_backend.hpp"

namespace minimal::search_brave {

// "tools-web.search.brave": the Brave Search API's web search
// (https://api-dashboard.search.brave.com/api-reference/web/search/get).
//   request   GET <api_url>?q=<query>&count=<n> (n at most 20, the API's
//             ceiling); `X-Subscription-Token: <key>`, `Accept:
//             application/json`
//   response  {"web": {"results": [{"title", "url", "description"}, ...]}};
//             no "web" section is no results
//   errors    {"type": "ErrorResponse", "error": {"id", "status", "code",
//             "detail", "meta"}}, under an error status or a 2xx; the message
//             names the status, error.code and error.id (the occurrence's id:
//             Brave documents no request-id response header), never detail
inline constexpr const char* kBackendName = "brave";

std::unique_ptr<tools_web::SearchBackend> MakeBraveBackend();

}  // namespace minimal::search_brave
