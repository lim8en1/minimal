#pragma once

// Resolving a providers.json entry's "dialect" to the object that implements
// it (minimal/ext/provider-openai/dialect.hpp). An empty name is the built-in
// generic dialect -- the plain protocol, every hook at its default. Any other
// name is a plugin's, looked up in the ServiceRegistry under
// "provider-openai.dialect.<name>" when an entry is used, never while plugins
// load: a dialect plugin may load after this one.

#include <string>
#include <string_view>
#include <vector>

#include "minimal/ext/provider-openai/dialect.hpp"
#include "minimal/plugins/service_registry.hpp"

namespace minimal::provider_openai {

using Dialect = ext::provider_openai::Dialect;

// The plain protocol: what an entry without a "dialect" speaks.
const Dialect& GenericDialect();

// The dialect `name` selects: the generic one for "", else the loaded
// plugin's, else nullptr. A null registry has no plugin dialects.
const Dialect* FindDialect(const plugins::ServiceRegistry* services, std::string_view name);

// The loaded dialects' names ("litellm", "openrouter"), sorted.
std::vector<std::string> AvailableDialects(const plugins::ServiceRegistry* services);

// "dialect 'Y' is not provided by any loaded plugin (available: ...)".
std::string MissingDialectMessage(const plugins::ServiceRegistry* services, std::string_view name);

// FindDialect, or throws std::runtime_error with MissingDialectMessage: the
// provider factory and the model catalog, when an entry naming a dialect no
// loaded plugin provides is used.
const Dialect& ResolveDialect(const plugins::ServiceRegistry* services, std::string_view name);

}  // namespace minimal::provider_openai
