#pragma once

// The node plugin's side of its exported contract
// (include/minimal/ext/node/contracts.hpp): Provided as node.contracts.

#include <memory>

#include "minimal/common/json_schema.hpp"
#include "minimal/ext/node/contracts.hpp"

namespace minimal::node {

std::unique_ptr<ContractService> MakeContractService(
    std::shared_ptr<common::SchemaCache> schemas);

}  // namespace minimal::node
