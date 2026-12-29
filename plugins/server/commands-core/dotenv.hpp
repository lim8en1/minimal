#pragma once

// The dotenv reading of a credential file for /secret import: a service (or
// the operator) keeping `KEY=VALUE` lines instead of a JSON export. Parsed
// into the flat JSON object of strings an importer's Detect/Import reads, so
// the importer contract stays JSON-only.

#include <optional>
#include <string>
#include <string_view>

#include <nlohmann/json.hpp>

namespace minimal::commands_core {

// `text` as dotenv, or nullopt with `error` saying why. The rules:
//   - a line is KEY=VALUE, KEY [A-Za-z_][A-Za-z0-9_]*, with an optional
//     leading `export `; blank lines and `#` comments are skipped; CRLF and a
//     leading UTF-8 BOM are tolerated, a carriage return anywhere else is not;
//   - a value in single quotes is taken literally; in double quotes,
//     \" \\ and \n are unescaped (any other backslash stays as written); only
//     whitespace or a `#` comment (no blank needed) may follow the closing
//     quote;
//   - an unquoted value loses an inline ` #` comment and the whitespace
//     around it;
//   - a repeated KEY: the last one wins.
// Any other line fails the whole file. `error` names at most the line number
// and the key -- never a value, nor the text of a line that is not KEY=VALUE
// (in a credential file, that text may be the secret).
std::optional<nlohmann::json> ParseDotenv(std::string_view text, std::string& error);

}  // namespace minimal::commands_core
