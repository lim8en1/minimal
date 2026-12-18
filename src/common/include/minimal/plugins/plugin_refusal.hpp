#pragma once

// A refusal, with the reason for the caller: thrown from a plugin method a
// caller reached by name -- a server PluginEndpoint's Call or Subscribe, a
// client PluginMethod's Call -- when the request cannot be served as asked:
// bad arguments, a session that is not running. The caller gets what() alone
// (`minimal plugin` prints it and exits 1), and nothing is logged: a refusal
// is an answer, not a plugin fault. Any other exception is a fault.
//
// Shared by both hosts, so one type means "refused" on either side of the
// channel. The destructor is defined out of line (plugin_refusal.cpp): its
// typeinfo then lives once, in the core library a plugin links, and a catch
// in core matches a throw from a plugin loaded RTLD_LOCAL.

#include <stdexcept>

namespace minimal::plugins {

class PluginRefusal : public std::runtime_error {
public:
    using std::runtime_error::runtime_error;
    ~PluginRefusal() override;
};

}  // namespace minimal::plugins
