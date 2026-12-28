#pragma once

// The node plugin's side of its exported contract
// (include/minimal/ext/node/contracts.hpp): Provided as node.contracts.

#include <memory>

#include "minimal/ext/node/contracts.hpp"
#include "schema_cache.hpp"

namespace minimal::node {

std::unique_ptr<ContractService> MakeContractService(std::shared_ptr<SchemaCache> schemas);

}  // namespace minimal::node
