#pragma once

// peek policy: judgment calls, each saying why. See ARCHITECTURE.md
// "Policy constants".

#include <chrono>

namespace minimal::peek {

// A watch on an idle session checks this often whether its subscriber is
// still there: a `minimal plugin subscribe` that was Ctrl-C'd stops holding
// its thread and broadcaster queue within this, and nothing polls faster
// than the server's own subscription cancel check.
inline constexpr std::chrono::milliseconds kIdleCheck{500};

}  // namespace minimal::peek
