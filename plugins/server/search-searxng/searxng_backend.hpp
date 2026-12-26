#pragma once

#include <memory>

#include "minimal/ext/tools-web/search_backend.hpp"

namespace minimal::search_searxng {

// "tools-web.search.searxng": SearXNG's JSON API, and any API of its shape.
//   request   GET <api_url>?q=<query>&count=<n> (`&q=` when api_url has a
//             query string); the key as `Authorization: Bearer <key>`, or
//             -- options.auth "basic" -- `user:password` as HTTP Basic
//   response  {"results": [{"title", "url", "snippet"|"content"}, ...],
//              "unresponsive_engines": [[engine, reason], ...]}
inline constexpr const char* kBackendName = "searxng";

std::unique_ptr<tools_web::SearchBackend> MakeSearxngBackend();

}  // namespace minimal::search_searxng
