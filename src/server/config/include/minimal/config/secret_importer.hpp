#pragma once

// Secret importers: a credential file a service hands out (Brave's dashboard
// key export, say) turned into a stored secret by `/secret import <file>`.
//
// Core owns the contract and nothing else. The plugin that knows a format
// implements SecretImporter and Provides it through the ServiceRegistry as
// SecretImporterServiceName(Type()) -- "core.secret_import.<type>", "core"
// naming whose contract it is. /secret (commands-core) lists the importers
// with NamesWithPrefix(kSecretImporterServicePrefix), asks each to Detect the
// parsed file -- JSON as is, a dotenv file (KEY=VALUE lines) as a flat object
// of strings -- and stores what Import returns under the same rules as
// `/secret set`. Two plugins claiming one type collide like any other service
// name: fatal at startup, both named.

#include <stdexcept>
#include <string>
#include <string_view>
#include <vector>

#include <nlohmann/json.hpp>

namespace minimal::config {

inline constexpr std::string_view kSecretImporterServicePrefix = "core.secret_import.";

// What to store, and what the user still has to do with it. /secret stores
// nothing, and says the importer is at fault, when a field breaks its rule.
struct ImportedSecret {
    // Stored as secret:<name>: non-empty, no ':', whitespace or control
    // byte, and not starting with "//" (the store's comment key).
    std::string name;
    std::string value;                // non-empty; never shown
    // Each what config::ValidHostSpec accepts -- host, host:port, an IPv6
    // address (bare or [v6]) or [v6]:port; no '/', '@', '?', '#', whitespace
    // or control byte, and a port that is a port. Anything else refuses the
    // whole import. Empty = unrestricted.
    std::vector<std::string> hosts;
    // Lines shown after storing (commands to run, ...); shown to the user
    // like the error message, so none may quote `value`.
    std::vector<std::string> next_steps;
};

// Thrown by Import for a file it cannot import. The message is shown to the
// user as is, so it must never quote the secret. Any other exception is
// reported as the importer failing, its text withheld.
class SecretImportError : public std::runtime_error {
public:
    using std::runtime_error::runtime_error;
};

class SecretImporter {
public:
    virtual ~SecretImporter() = default;
    // The format's name ("brave"). Lowercase, no spaces. /secret never
    // calls this: what --type takes and what detection reports is the
    // service name's suffix, so Provide under SecretImporterServiceName(Type())
    // to keep the two the same.
    virtual std::string_view Type() const = 0;
    // Whether `document` is this importer's format. Strict enough that a file
    // of another format does not also match: two matches make the user pick.
    // Must not throw.
    virtual bool Detect(const nlohmann::json& document) const = 0;
    // The secret in `document`. Called without Detect under --type, so it
    // validates on its own and throws SecretImportError when the file is not
    // importable (missing fields, an expired key).
    virtual ImportedSecret Import(const nlohmann::json& document) const = 0;
};

inline std::string SecretImporterServiceName(std::string_view type) {
    return std::string(kSecretImporterServicePrefix) + std::string(type);
}

}  // namespace minimal::config
