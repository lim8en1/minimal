#pragma once

#include <stdexcept>
#include <string>

namespace minimal::agent {

// A preset or model reference the CALLER passed that names nothing this
// server can run: an unknown, malformed or disabled preset, or a model
// override that resolves to no model. Distinct from a resolution that fails
// on configuration -- a preset file that does not parse, a default model or a
// preset's own `model:` that resolves to nothing, a provider kind no plugin
// registers -- which stays a plain runtime_error. A launch reports this one as
// the request's own error when the request named it, so `minimal run --agent
// typo` is a usage error, not "no server" (session_launch.cpp).
//
// The message reaches the client verbatim, so it names the preset or model.
// The launch recovers the kind by type: code between a throw and the launch
// must let it propagate as it is, never rewrap it in another exception.
class UnknownSelection : public std::runtime_error {
public:
    enum class Kind { kAgentPreset, kModel };

    UnknownSelection(Kind kind, const std::string& message)
        : std::runtime_error(message), kind_(kind) {}

    Kind kind() const { return kind_; }

private:
    Kind kind_;
};

}  // namespace minimal::agent
