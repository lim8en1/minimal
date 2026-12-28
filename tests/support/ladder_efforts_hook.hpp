#pragma once

// A backend's reading of a listed model's effort ladder, for fake backends:
// core reads no listing shape of its own (a dialect's EffortsHook does), so a
// test whose fake listing advertises a ladder injects this beside its
// discovery hook, as main.cpp injects the registry's. The ladder is the row's
// `"ladder"` array; a row without one, or with one that is not a list of
// strings, says nothing (nullopt).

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
        // Read like a real dialect reads a row: a "ladder" that is not a list
        // of words says nothing, rather than throwing out of the hook.
        const auto& ladder = metadata.at("ladder");
        if (!ladder.is_array()) return std::nullopt;
        std::vector<std::string> words;
        for (const auto& word : ladder) {
            if (!word.is_string()) return std::nullopt;
            words.push_back(word.get<std::string>());
        }
        return words;
    };
}

}  // namespace minimal::testing
