#pragma once

// Where a session sits in its unit of work (a tab's root session and the
// sessions under it, or a run group's members and theirs), for the surfaces
// that say so: the chat's breadcrumb (ChatFrame::breadcrumb), the status
// bar (TabStatus::member_path) and a prompt's origin (PromptView::origin).

#include <string>
#include <vector>

namespace minimal::client::plugins {

// One step of a path through a unit: a member and its label.
struct MemberCrumb {
    std::string session_id;
    std::string title;   // its name, else its task's title; "" until known
};

// The unit's root first, the member it leads to last.
using MemberPath = std::vector<MemberCrumb>;

}  // namespace minimal::client::plugins
