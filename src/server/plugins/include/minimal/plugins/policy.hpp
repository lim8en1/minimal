#pragma once

// plugins policy: every value here is a judgment call, not a fact or a
// derivation, and states why it is what it is. See ARCHITECTURE.md
// "Policy constants".

#include <chrono>
#include <cstddef>

#include "minimal/common/units.hpp"

namespace minimal::plugins {

// One PluginStorage value: the KV seam is a plugin's persistence, not scratch
// space, and a buggy plugin's one runaway blob must not balloon the host's
// database. A cap per value, not per plugin -- plugins are trusted code, and a
// total quota would guard against nothing they could not do anyway. Real
// state blobs are kilobytes.
inline constexpr std::size_t kMaxPluginStorageValueBytes = common::kMiB;

// Idle heartbeat on a plugin's push subscription (the checklist and cost
// hubs). Load-bearing: a client can only end a subscription from its payload
// callback, so an idle stream would pin the subscriber's teardown until the
// next real push; the heartbeat bounds that to a blink.
inline constexpr std::chrono::milliseconds kSubscriptionHeartbeat{500};

// A plugin's config check (minimal_plugin_check_config), all its probes
// together: room for a slow model listing or a cold local server, short
// enough that "checking..." never looks hung.
inline constexpr std::chrono::milliseconds kConfigCheckBudget = std::chrono::seconds(20);

// Every loaded plugin's config check at startup (ConfigCheckContext::startup:
// no probes), one after another, before the server serves: a check that
// answers from the config alone takes microseconds. The budget is the
// check's own to honour (context.cancelled, remaining()), as on a save: the
// host calls it inline and cannot cut it short, so a check that ignores the
// startup flag and blocks holds startup up.
inline constexpr std::chrono::milliseconds kStartupConfigCheckBudget = std::chrono::seconds(2);

// The peer's own error message a failed config probe quotes: a sentence or
// two says what the API objected to; past that it is a page nobody reads in
// /config, the startup report or the log.
inline constexpr std::size_t kMaxProbeErrorQuoteBytes = 512;

}  // namespace minimal::plugins
