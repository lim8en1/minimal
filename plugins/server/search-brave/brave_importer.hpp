#pragma once

#include <memory>

#include "minimal/config/secret_importer.hpp"

namespace minimal::search_brave {

// The key file the Brave Search API dashboard downloads, for
// `/secret import` (core.secret_import.brave):
//   {"name": "...", "key": "BSA...", "key_id": "...",
//    "header": "X-Subscription-Token", "calls": {...},
//    "expires_at": ..., "created_at": ...,
//    "base_url": "https://api.search.brave.com/res/v1"}
// Stored as secret:brave, bound to base_url's host; the next steps are the
// `minimal plugin set tools-web ...` lines that select this backend.
inline constexpr const char* kImporterType = "brave";

std::unique_ptr<config::SecretImporter> MakeBraveImporter();

}  // namespace minimal::search_brave
