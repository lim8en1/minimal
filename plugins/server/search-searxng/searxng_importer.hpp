#pragma once

#include <memory>

#include "minimal/config/secret_importer.hpp"

namespace minimal::search_searxng {

// The env-style file a SearXNG's credentials are kept in, for
// `/secret import` (core.secret_import.searxng). SearXNG has no keys of its
// own: what guards an instance is a reverse proxy's basic auth or bearer
// token, so the file is (dotenv, read by /secret into a flat object):
//   SEARXNG_URL=https://searx.example.com
//   SEARXNG_USER=...        with SEARXNG_PASSWORD: basic auth, or
//   SEARXNG_TOKEN=...       bearer auth (both forms: refused as ambiguous)
// Stored as secret:searxng (`user:password`, or the token), bound to the
// URL's host[:port]; the next steps are the `minimal plugin set tools-web
// ...` lines that select this backend with the matching search.options.auth.
inline constexpr const char* kImporterType = "searxng";

std::unique_ptr<config::SecretImporter> MakeSearxngImporter();

}  // namespace minimal::search_searxng
