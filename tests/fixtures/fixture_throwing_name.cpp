// A plugin whose REQUIRED minimal_plugin_name throws. The identity symbols
// are plugin code like any hook: the loader must report this file's failure
// and go on with the next candidate, not let the throw escape LoadAll.
#include <stdexcept>

#include "minimal/plugins/plugin_abi.h"

extern "C" {
const char* minimal_plugin_abi_tag() { return minimal::common::AbiTag(); }
const char* minimal_plugin_name() { throw std::runtime_error("no name today"); }
const char* minimal_plugin_version() { return "1.0.0"; }
}
