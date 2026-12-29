#pragma once

// skills policy: every value here is a judgment call, not a fact or a
// derivation, and states why it is what it is. See ARCHITECTURE.md
// "Policy constants".

#include <cstddef>

#include "minimal/common/units.hpp"

namespace minimal::skills {

// A skill's description is one line of the `skill` tool's listing, in every
// session that offers the tool. The Agent Skills format caps it at 1024
// characters; a longer one (a repository's, perhaps) is cut there rather
// than inlined whole into the cached tool description.
inline constexpr std::size_t kMaxSkillDescriptionBytes = common::kKiB;

// Project overlays the registry keeps scanned, one per session project root.
// Far more than the projects one server serves at once; past it the cache
// starts over (each root rescans once on its next lookup), so a long-running
// server that saw many roots does not keep every one's metadata for good.
inline constexpr std::size_t kMaxCachedOverlays = 64;

}  // namespace minimal::skills
