#pragma once

// commands-core policy: every value here is a judgment call, not a fact or a
// derivation, and states why it is what it is. See ARCHITECTURE.md
// "Policy constants".

#include <cstddef>

#include "minimal/common/units.hpp"

namespace minimal::commands_core {

// The largest file /secret import reads. A credential export is a few hundred
// bytes of JSON; anything near this is not one, and the file is read whole
// on the RPC thread.
inline constexpr std::size_t kMaxSecretImportBytes = 64 * common::kKiB;

// The shortest imported secret value /secret import looks for in the
// importer's next steps. Shorter values turn up in ordinary command words by
// chance ("json", "basic", "searxng") and would refuse a valid key; a key
// this long that a next step contains whole was quoted, not matched by luck.
inline constexpr std::size_t kMinQuotedSecretCheckBytes = 8;

}  // namespace minimal::commands_core
