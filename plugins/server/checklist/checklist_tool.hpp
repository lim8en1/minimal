#pragma once

// The checklist tools: the model's task scratchpad for multi-step work.
//
// Three tools, one operation each, over the same per-session list:
// checklist_set replaces it, checklist_update changes one item (id, status
// and text, all required), checklist_view reads it. One tool with an `op`
// field let a model send an update's fields to a set and the reverse, and
// the schema could require none of them.
//
// Allowed by default (permission.hpp): the tools reach no filesystem, no
// process, no network -- they write this plugin's own storage namespace, and
// gating "the model updated its todo list" would only train the operator to
// click through.

#include <memory>
#include <vector>

#include "checklist_hub.hpp"
#include "checklist_store.hpp"
#include "minimal/tools/tool.hpp"

namespace minimal::checklist {

inline constexpr char kSetToolName[] = "checklist_set";
inline constexpr char kUpdateToolName[] = "checklist_update";
inline constexpr char kViewToolName[] = "checklist_view";

// checklist_set, checklist_update and checklist_view, in that order. `hub` is
// borrowed and may be null (tests, or a host that never registers the
// session-observer seam): every successful write then simply pushes nothing.
std::vector<std::unique_ptr<tools::Tool>> MakeChecklistTools(
    const std::shared_ptr<ChecklistStore>& store, ChecklistHub* hub = nullptr);

}  // namespace minimal::checklist
