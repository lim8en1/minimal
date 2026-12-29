#pragma once

// Where a session sits in its unit of work (a tab's root session and the
// sessions under it, or a run group's members and theirs), for the surfaces
// that say so: the chat's breadcrumb (ChatFrame::breadcrumb), the status
// bar (TabStatus::member_path) and a prompt's origin (PromptView::origin).

#include <string>
#include <string_view>
#include <vector>

namespace minimal::client::plugins {

// What every surface calls a session that has no name yet -- its tab, and a
// path's first crumb (the unit's top, which the tab is named after): one
// fallback, so a unit is not two names, a placeholder on the tab and its id
// in the breadcrumb and status bar, until its title lands. A member below
// the top is the surface's own call -- the start of its id where members
// sit side by side (two unnamed ones stay apart), the tab bar's "run" for a
// popped-out one.
inline constexpr std::string_view kUnnamedSessionLabel = "new session";

// One step of a path through a unit: a member and its label.
struct MemberCrumb {
    std::string session_id;
    std::string title;   // its name, else its task's title; "" until known
};



// The unit's root first, the member it leads to last.
using MemberPath = std::vector<MemberCrumb>;

}  // namespace minimal::client::plugins
