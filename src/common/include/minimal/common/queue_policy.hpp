#pragma once

// common/ queue policy: every value here is a judgment call, not a fact or a
// derivation, and states why it is what it is. See ARCHITECTURE.md "Policy
// constants". Apart from policy.hpp because SDK headers default a bound to them
// (event_queue, session_observer_registry).

#include <cstddef>

namespace minimal::common {

// EventQueue's default bound: catches a runaway producer, not a tuning knob.
// Far above any backlog a healthy consumer leaves, finite so a stalled one
// blocks its producer instead of growing without limit.
inline constexpr std::size_t kDefaultEventQueueMaxSize = 65536;

// A SerialExecutor's queue for notification-style tasks (session observers,
// async hook actions). Each task holds a copy of its payload, so EventQueue's
// stream-sized default would reserve tens of MB for a backlog that means "the
// consumer stopped" long before it fills; a few hundred pending is already
// pathological.
inline constexpr std::size_t kDefaultNotificationQueueCapacity = 1024;

}  // namespace minimal::common
