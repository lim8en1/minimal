#pragma once

// Named secrets: one place an operator keeps credentials, one reference syntax
// every config field that carries a key accepts, one resolver.
//
//   "env:NAME"     an environment variable (fixed for the process)
//   "secret:NAME"  the operator's store, <data dir>/secrets.json
//   anything else  a literal key, except "word:..." (a typo'd scheme is
//                  refused, never sent)
//
// There is no implicit lookup: a config entry gets a stored secret only by
// naming it. The store keeps names, not provider names -- an embedding
// endpoint's key is a secret like any other, with no providers.json entry.
//
// secrets.json:
//   {"anthropic":  {"value": "sk-...", "hosts": ["api.anthropic.com"]},
//    "embeddings": {"value": "..."}}
// `hosts` (optional) binds where the secret may be sent: host or host:port,
// matched against the destination URL. Without it the explicit reference is
// the consent.
//
// Stored secrets are read at use time (SecretHandle::Get), so /secret set
// reaches the next request with no restart. The file is tiny and replaced by
// atomic rename, so each use reads it whole.

#include <filesystem>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

#include "minimal/common/secret_handle.hpp"

namespace minimal::config {

inline constexpr const char* kSecretsServiceName = "core.secrets";

struct SecretEntry {
    std::string value;
    std::vector<std::string> hosts;  // empty = unrestricted
};

// <data dir>/secrets.json -- the file /secret writes and the resolver reads.
std::filesystem::path SecretStorePath();

// The store's document parsed into entries. Strict: a malformed document or
// any malformed entry throws std::runtime_error naming it -- the file is
// written by /secret set, so a bad entry is damage, not a typo to skip.
std::vector<std::pair<std::string, SecretEntry>> ParseSecretStore(const std::string& contents);

// A value the user gave (a file's, a command's) in a message: control
// characters and non-ASCII as \xNN, and at most kMaxQuotedConfigValueBytes
// of it -- the value is the user's, but the message goes to a log and a
// terminal.
std::string QuotedForMessage(std::string_view value);

// Whether `spec` is a host an entry may be bound to: "host", "host:port",
// "[v6]", "[v6]:port" or a bare v6 address -- no scheme, path or whitespace, and a port that is
// a number. What /secret set accepts and ParseSecretStore requires.
bool ValidHostSpec(const std::string& spec);

// Whether `url`'s host (and port, when the entry names one) matches one of
// `hosts`. An empty list matches everything; a malformed spec matches
// nothing.
bool HostAllowed(const std::vector<std::string>& hosts, const std::string& url);

// Binds config references to SecretHandles. Provided to plugins as
// kSecretsServiceName; providers.json gets it directly.
class SecretResolver {
public:
    // The operator's store (SecretStorePath), resolved at the first secret:
    // Bind -- an env: or literal key, or no key at all, never needs a data dir.
    SecretResolver() = default;
    explicit SecretResolver(std::filesystem::path store_path);

    // `ref` as configured; `destination_url` is where the value will be sent
    // ("" when the consumer has no URL to check). Throws std::runtime_error
    // for a reference that can never resolve: malformed syntax. An unset env
    // variable and a stored secret that is absent right now both bind fine
    // and fail at Get, naming what fixes them -- so validating a config never
    // depends on the validating process's environment (the offline CLI). An
    // empty `ref` binds the unconfigured handle.
    common::SecretHandle Bind(const std::string& ref, const std::string& destination_url) const;

private:
    std::optional<std::filesystem::path> store_path_;  // nullopt: SecretStorePath() at Bind
};

}  // namespace minimal::config
