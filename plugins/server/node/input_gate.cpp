#include "input_gate.hpp"

#include <string>

#include "node_config.hpp"

#include "minimal/agent/agent_preset.hpp"

namespace minimal::node {
namespace {

class InputGate final : public agent::TurnGate {
public:
    std::optional<std::string> Check(const agent::TurnGateRequest& request) override {
        // The contract the preset bound: its input schema compiled then.
        const NodeState* state = NodeStateOf(request.preset_state);
        if (state == nullptr || !state->input_schema) return std::nullopt;
        // `minimal run --resume <id> "continue"`: the node's input was checked
        // when its task started; a follow-up steers that task, it is not a
        // new input.
        if (request.continues_session) return std::nullopt;

        nlohmann::json input;
        try {
            input = nlohmann::json::parse(request.prompt);
        } catch (const nlohmann::json::parse_error& error) {
            // Where it broke: a caller fixing a long document needs the spot.
            return "input is not JSON (syntax error at byte " + std::to_string(error.byte) +
                   "); this agent takes a JSON document matching its input schema";
        } catch (const nlohmann::json::exception&) {
            // Valid syntax the parser cannot hold: a number past a double.
            return "input is not usable JSON (a number out of range); this agent takes a JSON "
                   "document matching its input schema";
        }
        const auto violations = state->input_schema->Validate(input);
        if (!violations.empty()) {
            return "input does not match the agent's input schema:\n" +
                   common::FormatViolations(violations);
        }
        return std::nullopt;
    }
};

}  // namespace

std::shared_ptr<agent::TurnGate> MakeInputGate() { return std::make_shared<InputGate>(); }

}  // namespace minimal::node
