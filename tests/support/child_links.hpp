#pragma once

// A child session's store links: a launched run that joins its launcher's
// unit, as core.child_sessions records one (SessionLinks::child). Tests that
// need a child row without starting a child session build it with this.

#include <string>

#include "minimal/session/session_database.hpp"

namespace minimal::testing {

inline session::SessionLinks ChildOf(const std::string& launcher) {
    session::SessionLinks links;
    links.origin = "subagent";
    links.launched_by_session_id = launcher;
    links.child = true;
    return links;
}

}  // namespace minimal::testing
