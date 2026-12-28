#pragma once

// AgentPreset, for headers that name it only by reference, by pointer or in a
// pure-virtual signature (preset_extensions, command_context, turn_gate) --
// so a preset field edit does not recompile every TU behind them. A TU that
// builds, copies or reads a preset includes agent_preset.hpp.

namespace minimal::agent {

struct AgentPreset;
struct ResponseFormat;  // agent_preset.hpp: a builder returns one by value

}  // namespace minimal::agent
