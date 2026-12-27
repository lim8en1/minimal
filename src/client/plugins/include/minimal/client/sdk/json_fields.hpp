#pragma once

// Typed reads of a JSON object's members that never throw, for payloads a
// plugin parses from another process (a server endpoint's PluginCall answer).
// json::value() throws type_error on a member of the wrong type -- out of the
// worker that parsed it, past whatever cleanup came after the parse (a
// view's "in flight" mark, left set for good). Here an absent member, one of
// another type, or an integer out of T's range answers `fallback`.

#include <cstdint>
#include <limits>
#include <string>
#include <string_view>
#include <type_traits>

#include <nlohmann/json.hpp>

namespace minimal::client {

template <typename T>
T FieldOr(const nlohmann::json& object, std::string_view key, T fallback) {
    if (!object.is_object()) return fallback;
    const auto it = object.find(key);
    if (it == object.end()) return fallback;
    if constexpr (std::is_same_v<T, std::string>) {
        return it->is_string() ? it->template get<std::string>() : fallback;
    } else if constexpr (std::is_same_v<T, bool>) {
        return it->is_boolean() ? it->template get<bool>() : fallback;
    } else if constexpr (std::is_integral_v<T>) {
        if (it->is_number_unsigned()) {
            const auto value = it->template get<std::uint64_t>();
            return value <= static_cast<std::uint64_t>(std::numeric_limits<T>::max())
                       ? static_cast<T>(value)
                       : fallback;
        }
        if (it->is_number_integer()) {
            const auto value = it->template get<std::int64_t>();
            return value >= static_cast<std::int64_t>(std::numeric_limits<T>::min()) &&
                           value <= static_cast<std::int64_t>(std::numeric_limits<T>::max())
                       ? static_cast<T>(value)
                       : fallback;
        }
        return fallback;
    } else {
        static_assert(std::is_floating_point_v<T>, "FieldOr reads strings, bools and numbers");
        return it->is_number() ? it->template get<T>() : fallback;
    }
}

// The string overload callers write with a literal fallback.
inline std::string FieldOr(const nlohmann::json& object, std::string_view key,
                           const char* fallback) {
    return FieldOr<std::string>(object, key, std::string(fallback));
}

}  // namespace minimal::client
