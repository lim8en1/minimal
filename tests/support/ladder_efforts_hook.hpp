#pragma once

// A backend's reading of a listed model's effort ladder, for fake backends:
// core reads no listing shape of its own (a dialect's EffortsHook does), so a
// test whose fake listing advertises a ladder injects this beside its
// discovery hook, as main.cpp injects the registry's. The ladder is the row's
// `"ladder"` array; a row without one says nothing (nullopt).

#include <optional>
#include <string>
#include <vector>

#include <nlohmann/json.hpp>

#include "minimal/config/providers_types.hpp"

namespace minimal::testing {

inline config::EffortsHook LadderEffortsHook() {
    return [](const std::string&,
              const nlohmann::json& metadata) -> std::optional<std::vector<std::string>> {
        if (!metadata.is_object() || !metadata.contains("ladder")) return std::nullopt;
        return metadata.at("ladder").get<std::vector<std::string>>();
    };
}

}  // namespace minimal::testing
