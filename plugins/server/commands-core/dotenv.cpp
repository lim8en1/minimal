#include "dotenv.hpp"

#include <string>

#include "minimal/common/utf8.hpp"

namespace minimal::commands_core {
namespace {

constexpr std::string_view kExport = "export";

bool IsBlank(char c) { return c == ' ' || c == '\t'; }

std::string_view TrimLeft(std::string_view text) {
    while (!text.empty() && IsBlank(text.front())) text.remove_prefix(1);
    return text;
}

std::string_view TrimRight(std::string_view text) {
    while (!text.empty() && IsBlank(text.back())) text.remove_suffix(1);
    return text;
}

// ASCII by hand: <cctype> follows the locale, under which a byte >= 0x80
// may count as a letter and end up in a stored secret's name.
bool KeyStart(char c) { return (c >= 'A' && c <= 'Z') || (c >= 'a' && c <= 'z') || c == '_'; }
bool KeyChar(char c) { return KeyStart(c) || (c >= '0' && c <= '9'); }

// The value after `=`, or nullopt with `reason` saying why it is not one.
// `reason` never quotes the value.
std::optional<std::string> ParseValue(std::string_view raw, std::string& reason) {
    const std::string_view text = TrimLeft(raw);
    if (text.empty()) return std::string();
    const char quote = text.front();
    if (quote == '\'' || quote == '"') {
        std::string value;
        std::size_t i = 1;
        bool closed = false;
        while (i < text.size()) {
            const char c = text[i];
            if (c == quote) {
                closed = true;
                ++i;
                break;
            }
            // Escapes in double quotes only; single quotes are literal.
            if (quote == '"' && c == '\\' && i + 1 < text.size()) {
                const char next = text[i + 1];
                if (next == '"' || next == '\\') {
                    value += next;
                } else if (next == 'n') {
                    value += '\n';
                } else {
                    value += c;
                    value += next;
                }
                i += 2;
                continue;
            }
            value += c;
            ++i;
        }
        if (!closed) {
            reason = quote == '"' ? "the double quote is not closed" : "the single quote is not closed";
            return std::nullopt;
        }
        const std::string_view tail = TrimLeft(text.substr(i));
        if (!tail.empty() && tail.front() != '#') {
            reason = "text follows the closing quote";
            return std::nullopt;
        }
        return value;
    }
    // Unquoted: a `#` after whitespace starts a comment; one inside the
    // value (`a#b`) does not.
    std::string_view value = raw;
    for (std::size_t i = 1; i < raw.size(); ++i) {
        if (raw[i] == '#' && IsBlank(raw[i - 1])) {
            value = raw.substr(0, i);
            break;
        }
    }
    return std::string(TrimRight(TrimLeft(value)));
}

}  // namespace

std::optional<nlohmann::json> ParseDotenv(std::string_view text, std::string& error) {
    if (text.starts_with(common::kUtf8Bom)) text.remove_prefix(common::kUtf8Bom.size());
    nlohmann::json out = nlohmann::json::object();
    std::size_t number = 0;
    std::size_t at = 0;
    while (at <= text.size()) {
        const std::size_t end = text.find('\n', at);
        std::string_view line =
            text.substr(at, end == std::string_view::npos ? std::string_view::npos : end - at);
        at = end == std::string_view::npos ? text.size() + 1 : end + 1;
        ++number;
        // Only a CR before a newline is a CRLF; one ending the file is not.
        if (end != std::string_view::npos && !line.empty() && line.back() == '\r') {
            line.remove_suffix(1);
        }
        const std::string where = "line " + std::to_string(number);
        // A CR that ends no CRLF: CR-only line endings, which would fold every
        // line after it into one value.
        if (line.find('\r') != std::string_view::npos) {
            error = where + " holds a carriage return that is not a CRLF line ending";
            return std::nullopt;
        }
        line = TrimLeft(line);
        if (line.empty() || line.front() == '#') continue;
        if (line.starts_with(kExport) && line.size() > kExport.size() &&
            IsBlank(line[kExport.size()])) {
            line = TrimLeft(line.substr(kExport.size()));
        }
        std::size_t key_end = 0;
        if (!line.empty() && KeyStart(line.front())) {
            key_end = 1;
            while (key_end < line.size() && KeyChar(line[key_end])) ++key_end;
        }
        // Not KEY=VALUE: the line itself is never quoted -- a bare key
        // pasted alone is exactly what it would show.
        if (key_end == 0 || key_end >= line.size() || line[key_end] != '=') {
            error = where + " is not KEY=VALUE";
            return std::nullopt;
        }
        const std::string key(line.substr(0, key_end));
        std::string reason;
        auto value = ParseValue(line.substr(key_end + 1), reason);
        if (!value) {
            error = where + " (" + key + "): " + reason;
            return std::nullopt;
        }
        // Stored as a JSON string, which must be UTF-8 to be written back.
        if (common::ScrubUtf8(*value) != *value) {
            error = where + " (" + key + "): the value is not UTF-8";
            return std::nullopt;
        }
        out[key] = std::move(*value);  // a repeated key: the last one wins
    }
    return out;
}

}  // namespace minimal::commands_core
