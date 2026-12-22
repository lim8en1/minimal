#pragma once

// Tool references: how a tool's text names a tool the model calls.
//
// A description is written against the names tools DECLARE, but the model
// calls a tool by its surface name -- an operator's plugins.json alias can
// rename any tool, and an alias that resolved a collision leaves the original
// name with another tool. So text names a tool as a reference that core
// renders, never as a bare name:
//
//   {tool:<name>}            the tool declared as <name>: the declaring
//                            tool's own plugin's first, else the only one
//   {tool:<plugin>.<name>}   <plugin>'s tool <name> (the qualification
//                            plugins.json "aliases" keys use)
//
// Core renders the references in every definition a request offers
// (ToolRegistry::ResolveToolReferences) and, through ToolContext, in the
// result text a tool opts in. One that names no live tool, or names several,
// renders as the plain <name>: text about an optional companion is already
// worded conditionally ("if wait_tasks is among your tools").

#include <functional>
#include <string>
#include <string_view>

namespace minimal::tools {

inline constexpr std::string_view kToolReferenceOpen = "{tool:";

// Rewrites each well-formed reference in `text` to what `render` answers for
// it: `plugin` is empty when the reference is unqualified, `name` the
// declared tool name. A qualified reference splits at its LAST dot -- a tool
// name never holds one (providers reject it), a plugin name may. Anything
// else -- `{tool:}`, a character outside [A-Za-z0-9_.-], no closing brace --
// is not a reference and is copied through untouched.
std::string RewriteToolReferences(
    std::string_view text,
    const std::function<std::string(std::string_view plugin, std::string_view name)>& render);

// Every reference rendered as its plain declared name: what a reference
// means with no registry to resolve it against.
std::string PlainToolReferences(std::string_view text);

}  // namespace minimal::tools
