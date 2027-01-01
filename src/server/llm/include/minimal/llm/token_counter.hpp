#pragma once

// Token counting: how many input tokens a request -- or a piece of one --
// costs a model. Core owns only this interface, the registry and the use of
// the figures (the agent loop's context meter: the compaction trigger, the
// output-cap clamp, the room left for tool results). Every counter is a
// plugin's: the bytes-per-token guess (tokens-estimate) as much as a
// backend's own count. Config picks one per model (providers.json
// "token_counter") with a default for every model that names none
// (settings.json tokens.counter); core treats every counter the same.
//
// A counter is stateless and pure: it is asked about content, not told about
// a session. Whatever a session does with the figures -- caching, anchoring
// them to what the backend reported -- is core's.

#include <chrono>
#include <cstdint>
#include <functional>
#include <memory>
#include <optional>
#include <span>
#include <string>
#include <string_view>

#include <nlohmann/json.hpp>

#include "minimal/llm/message.hpp"
#include "minimal/llm/provider_config.hpp"
#include "minimal/llm/types.hpp"
#include "minimal/plugins/attributed_registry.hpp"

namespace minimal::llm {

// What a count can be taken over.
enum class CountBasis {
    // Any span is countable and counts sum (closely enough): a message on its
    // own, the system prompt and tools on their own. Cheap and local -- core
    // asks freely, per message, and caches.
    Additive,
    // Only a whole, valid request is countable: the count is the backend's
    // own and costs a call. Core asks sparingly, at decisions.
    WholeRequest,
};

// One count: the model it is for (its backend kind and its entry's
// connection) and the content. Everything is borrowed for the call.
struct TokenCountInput {
    std::string_view backend;          // providers.json "backend" of the model's entry
    const ProviderConfig& connection;  // model_name is the wire model id
    // The request's parameters (ChatRequest::parameters): what a backend
    // renders beside the content -- a thinking setting, template switches.
    const nlohmann::json& parameters;
    const std::optional<std::string>& system;
    std::span<const ToolDefinition> tools;
    std::span<const Message> messages;
    // The session's cancel, and the point past which core stops waiting and
    // moves to the next counter. A counter that calls out passes both to its
    // transport; one that returns after the deadline is not used.
    std::function<bool()> should_abort;
    std::chrono::steady_clock::time_point deadline;
};

class TokenCounter {
public:
    virtual ~TokenCounter() = default;

    virtual CountBasis Basis() const = 0;

    // The input tokens of this content. nullopt: this counter cannot count it
    // (not its backend, no way to ask) and core moves to the next counter in
    // the chain; a throw is a failure, logged, and the chain moves on too.
    // Called on a session worker, concurrently across sessions.
    virtual std::optional<std::int64_t> Count(const TokenCountInput& input) const = 0;

    // A reason this counter cannot serve a model of `backend` reached through
    // `connection` (the startup check prints it beside the model), or nullopt
    // when it can. Only what the counter knows without a call. Asked once for
    // a providers.json entry -- its connection, with model_name empty -- and
    // once for each model naming a counter of its own, with its wire id.
    virtual std::optional<std::string> CheckModel(std::string_view backend,
                                                  const ProviderConfig& connection) const {
        (void)backend;
        (void)connection;
        return std::nullopt;
    }
};

// Counter name -> counter. First registration of a name wins; a collision is
// recorded naming both plugins (AttributedRegistry).
class TokenCounterRegistry : public plugins::AttributedRegistry<std::shared_ptr<TokenCounter>> {
public:
    // False for a null counter or a name already taken.
    bool Register(std::string name, std::shared_ptr<TokenCounter> counter);

    // nullptr when no loaded plugin registered `name`.
    std::shared_ptr<TokenCounter> Find(std::string_view name) const;
};

}  // namespace minimal::llm
