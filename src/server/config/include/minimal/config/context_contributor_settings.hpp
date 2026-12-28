#pragma once

// Split out of settings_config.hpp: the SDK's context_contributor.hpp needs
// this struct, not the whole settings model.

#include <algorithm>
#include <cstdint>
#include <optional>
#include <string>
#include <vector>

#include "minimal/config/context_policy.hpp"

namespace minimal::config {

struct ContextContributorSettings {
    // Plugin names whose contributed sections are skipped -- the operator's off
    // switch that does not require disabling the whole plugin.
    std::vector<std::string> disabled;
    // Per-section body cap in bytes. 0 = uncapped.
    std::int64_t max_bytes_per_section = kDefaultContextSectionMaxBytes;
};

// A preset's `context_contributors: {enable: [...]} | {disable: [...]}` --
// which plugins' sections ITS sessions get. It only narrows: the operator's
// `disabled` above still applies, so a preset cannot bring back a section the
// operator switched off. `enable` is closed (exactly these, [] = none), so a
// plugin installed later never joins a preset that listed what it wants;
// `disable` is the default set minus these. Setting both is a load error.
struct ContextContributorSelection {
    std::optional<std::vector<std::string>> enable;
    std::vector<std::string> disable;

    bool Allows(const std::string& plugin) const {
        const auto named = [&](const std::vector<std::string>& names) {
            return std::find(names.begin(), names.end(), plugin) != names.end();
        };
        if (enable) return named(*enable);
        return !named(disable);
    }
};

}  // namespace minimal::config
