#pragma once

namespace minimal::common {

// Identifies the toolchain this binary was built with.
//
// Plugins are source-compatible, not binary-compatible: they are rebuilt with the
// harness. This tag is therefore a "you forgot to rebuild" guard, not a stable-ABI
// promise. Both plugin loaders (server and client) compare their own tag against
// the one a candidate plugin reports and refuse to load on mismatch.
//
// The HOST's tag: a plugin calling this resolves to the host's copy at load
// time and always matches. A plugin reports its own with
// MINIMAL_PLUGIN_ABI_SYMBOLS / MINIMAL_CLIENT_PLUGIN_ABI_SYMBOLS instead.
const char* AbiTag();

const char* Version();

}  // namespace minimal::common
