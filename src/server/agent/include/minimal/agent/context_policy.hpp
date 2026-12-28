#pragma once

// agent context-tail policy: every value here is a judgment call, not a fact or
// a derivation, and states why it is what it is. See ARCHITECTURE.md "Policy
// constants". Apart from policy.hpp because context_contributor.hpp, which
// every contributing plugin includes, defaults to them.

namespace minimal::agent {

// Sort keys, ascending. Core's signal-channel instructions sit ahead of the
// plugin default; the gaps leave room on both sides for a plugin that needs
// to land before or after either.
inline constexpr int kDefaultContextPriority = 100;
inline constexpr int kSignalContextPriority = 50;

}  // namespace minimal::agent
