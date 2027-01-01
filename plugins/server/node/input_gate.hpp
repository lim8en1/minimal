#pragma once

// The node's input contract: a turn gate that rejects a prompt which is not
// JSON, or does not satisfy the input_schema in the preset's node options,
// before anything runs (StopReason::Rejected; headless exit 65).

#include <memory>

#include "minimal/agent/turn_gate.hpp"

namespace minimal::node {

std::shared_ptr<agent::TurnGate> MakeInputGate();

}  // namespace minimal::node
