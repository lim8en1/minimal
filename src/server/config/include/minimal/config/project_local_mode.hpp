#pragma once

// Split out of settings_config.hpp: the SDK's project_trust.hpp needs this
// enum, not the whole settings model.

namespace minimal::config {

// Whether the project's own content -- its .minimal/ agents/, skills/ and
// commands/ directories (found by walking up from the session's project root
// to its git root), its AGENTS.md / CLAUDE.md and its saved memory entries --
// is loaded. It is content a cloned repository ships, so by default it loads
// only for directories the operator has trusted (`/trust-directory`). A
// plugin that loads such content asks ProjectTrustQuery::Allows, which
// answers by this mode.
enum class ProjectLocalMode {
    kTrusted,  // load for trusted directories only (the default)
    kAll,      // load for every project (the behaviour before the trust gate)
    kNone,     // never load project-local content
};

}  // namespace minimal::config
