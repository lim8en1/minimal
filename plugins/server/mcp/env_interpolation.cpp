#include "minimal/mcp/env_interpolation.hpp"

#include <cctype>

namespace minimal::mcp {
namespace {

bool IsIdentChar(char c, bool first) {
    if (c == '_' || std::isalpha(static_cast<unsigned char>(c))) return true;
    return !first && std::isdigit(static_cast<unsigned char>(c));
}

// An environment variable's conventional spelling, `[A-Z_][A-Z0-9_]*`: the
// one shape a diagnostic may repeat. Anything else after a `$` or inside
// `${...}` may be the secret itself written inline (`$sk_live_...`).
bool IsEnvName(std::string_view name) {
    if (name.empty()) return false;
    for (std::size_t i = 0; i < name.size(); ++i) {
        const auto c = static_cast<unsigned char>(name[i]);
        if (c != '_' && !std::isupper(c) && (i == 0 || !std::isdigit(c))) return false;
    }
    return true;
}

// Reports every `$NAME`-shaped run in `segment` (a plain-text stretch that
// contains no `${` marker) to `on_bare_var`. Bounded to the segment itself --
// a `$` at the very end of a segment with its identifier spilling into the
// next one (rare, and only possible right before a `${` marker starts) is not
// chased across the boundary; this is a diagnostic, not a parser.
void ScanBareVars(std::string_view segment, const BareVarWarning& on_bare_var) {
    if (!on_bare_var) return;
    for (std::size_t i = 0; i < segment.size(); ++i) {
        if (segment[i] != '$') continue;
        std::size_t start = i + 1;
        if (start >= segment.size() || !IsIdentChar(segment[start], /*first=*/true)) continue;
        std::size_t end = start + 1;
        while (end < segment.size() && IsIdentChar(segment[end], /*first=*/false)) ++end;
        const std::string_view name = segment.substr(start, end - start);
        if (IsEnvName(name)) on_bare_var(name);
        i = end - 1;
    }
}

}  // namespace

std::optional<std::string> InterpolateEnv(std::string_view raw, const EnvLookup& lookup,
                                          std::string* failed_marker,
                                          const BareVarWarning& on_bare_var) {
    // What the diagnostic may say: a variable's name, or which shape of
    // marker is wrong -- never the text after `${`, which for an unclosed
    // marker or a `${:-value}` is the secret the user wrote inline.
    auto fail = [failed_marker](std::string what) {
        if (failed_marker != nullptr) *failed_marker = std::move(what);
        return std::nullopt;
    };
    std::string out;
    out.reserve(raw.size());

    std::size_t pos = 0;
    while (pos < raw.size()) {
        const std::size_t marker = raw.find("${", pos);
        if (marker == std::string_view::npos) {
            const std::string_view tail = raw.substr(pos);
            ScanBareVars(tail, on_bare_var);
            out.append(tail);
            break;
        }
        const std::string_view literal = raw.substr(pos, marker - pos);
        ScanBareVars(literal, on_bare_var);
        out.append(literal);

        const std::size_t close = raw.find('}', marker + 2);
        if (close == std::string_view::npos) {
            return fail("has a '${' that never closes");  // never sent as-is
        }
        const std::string_view body = raw.substr(marker + 2, close - marker - 2);
        // Markers do not nest: a `{` inside one (`${A:-${B}}`, `${A:-{x}}`)
        // would be cut at its first `}`, leaving a stray brace or a raw
        // marker in the value.
        if (body.find('{') != std::string_view::npos) {
            return fail("has a '{' inside a '${...}' marker (markers do not nest)");
        }

        // `NAME:-default`: an unset NAME resolves to the literal default text
        // instead of failing. Only the FIRST `:-` splits -- a default value
        // containing `:-` itself is taken verbatim, never re-split.
        std::string_view name = body;
        std::optional<std::string_view> fallback;
        if (const std::size_t sep = body.find(":-"); sep != std::string_view::npos) {
            name = body.substr(0, sep);
            fallback = body.substr(sep + 2);
        }
        if (name.empty()) {
            // ${} or ${:-x} -- a typo, not an empty substitution
            return fail("has a '${...}' marker with no variable name");
        }
        const std::optional<std::string> value = lookup(name);
        if (!value) {
            if (fallback) {
                out.append(*fallback);
                pos = close + 1;
                continue;
            }
            // Unset variable: the caller surfaces which one -- by name only
            // when it is spelled like one.
            if (!IsEnvName(name)) {
                return fail("has a '${...}' marker whose name is not an environment variable "
                            "name");
            }
            return fail("references an unset variable '" + std::string(name) + "'");
        }
        out.append(*value);
        pos = close + 1;
    }
    return out;
}

}  // namespace minimal::mcp
