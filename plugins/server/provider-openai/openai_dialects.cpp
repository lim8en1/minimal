#include "openai_dialects.hpp"

#include <stdexcept>

namespace minimal::provider_openai {

namespace {

// Every hook at the contract's default: nothing beyond the plain protocol.
class PlainProtocol final : public Dialect {};

}  // namespace

const Dialect& GenericDialect() {
    static const PlainProtocol dialect;
    return dialect;
}

const Dialect* FindDialect(const plugins::ServiceRegistry* services, std::string_view name) {
    if (name.empty()) return &GenericDialect();
    if (services == nullptr) return nullptr;
    // The provider's contract: whatever is Provided under this name is a
    // Dialect (docs/PLUGINS.md, "Extending another plugin").
    return static_cast<const Dialect*>(
        services->Find(ext::provider_openai::DialectServiceName(name)));
}

std::vector<std::string> AvailableDialects(const plugins::ServiceRegistry* services) {
    std::vector<std::string> names;
    if (services == nullptr) return names;
    const std::string_view prefix = ext::provider_openai::kDialectServicePrefix;
    for (auto& name : services->NamesWithPrefix(prefix)) names.push_back(name.substr(prefix.size()));
    return names;
}

std::string MissingDialectMessage(const plugins::ServiceRegistry* services, std::string_view name) {
    std::string available;
    for (const auto& dialect : AvailableDialects(services)) {
        if (!available.empty()) available += ", ";
        available += dialect;
    }
    if (available.empty()) available = "none";
    return "dialect '" + std::string(name) + "' is not provided by any loaded plugin (available: " +
           available + "; omit \"dialect\" for the plain protocol)";
}

const Dialect& ResolveDialect(const plugins::ServiceRegistry* services, std::string_view name) {
    if (const Dialect* dialect = FindDialect(services, name)) return *dialect;
    throw std::runtime_error(MissingDialectMessage(services, name));
}

}  // namespace minimal::provider_openai
