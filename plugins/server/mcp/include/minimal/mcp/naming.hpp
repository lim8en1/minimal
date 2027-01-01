#pragma once

#include <string>
#include <string_view>

namespace minimal::mcp {

// MCP tools surface to the model as `mcp__<server>__<tool>` -- the namespacing
// that keeps them collision-free with built-ins and across servers (the
// manager reserves kMcpPrefix in the ToolRegistry), and how McpServerOf()
// recovers the owning server for the MCP permission model.
inline constexpr std::string_view kMcpPrefix = "mcp__";
inline constexpr std::string_view kMcpSeparator = "__";

// True when `server_name` can take part in that mangling unambiguously:
// non-empty, no `__` (it would make the wire name ambiguous against the
// separator), no trailing `_` (server "a_" + tool "x" would parse, at the
// first `__`, as server "a" + tool "_x"), no whitespace or control
// characters (spaces would read as two words in the model-facing name;
// controls would corrupt logging).
bool IsValidMcpServerName(std::string_view server_name);

// The same rule, less the trailing `_` (the tool segment ends the name), for
// tool names reported by a remote server. Unlike server names,
// these cannot be fixed in config -- a remote tool whose name contains `__`
// is skipped at registration rather than mangling the namespace.
bool IsValidMcpToolName(std::string_view tool_name);

// True when the namespaced name `mcp__<server>__<tool>` is one every provider
// accepts as a tool name: ASCII letters, digits, '_' and '-', at most 64
// characters (kMaxToolNameBytes in the plugin's policy.hpp). A name outside
// that set fails the provider request -- every tool's turn, not just this
// one -- so it is refused, never rewritten: a rewrite ("a.b" -> "a_b") could
// collide with a sibling the server already has, and the remote side knows
// the tool only by its own name. Takes the name McpToolName built, not the
// remote's own name, and checks only what providers accept: the tool name
// must pass IsValidMcpToolName as well.
bool IsProviderSafeToolName(std::string_view namespaced_name);

// True when `server_name` leaves room for a provider-safe tool name: non-empty,
// the same character set, and at most 56 characters, so `mcp__<server>__` plus
// a one-character tool name fits in 64. A server failing it could publish no
// tool at all. Not a replacement for IsValidMcpServerName ("a__b" passes this
// one): check both, as McpServerNameProblem does.
bool IsProviderSafeServerName(std::string_view server_name);

// Why `server_name` cannot name an MCP server, or empty when it can: the
// IsValidMcpServerName rule, then the IsProviderSafeServerName one. Worded to
// follow "MCP server name '<name>' ", so the startup config check and the
// connect refusal report a bad name in the same words.
std::string McpServerNameProblem(std::string_view server_name);

// Preconditions: both names valid. Not checked here -- the caller validates
// first and decides its own failure mode (config error vs. skipped tool).
std::string McpToolName(std::string_view server_name, std::string_view tool_name);

// The ToolRegistry group one server's tools are published under:
// "mcp__<server>__" (ToolRegistry::ReplaceGroupTools). Precondition: valid.
std::string McpGroup(std::string_view server_name);

// Inverse of McpToolName: recovers the server segment from a wire name, or
// empty if `tool_name` is not one of ours (missing prefix, or no separator
// after it). Used by the MCP permission model.
std::string McpServerOf(std::string_view tool_name);

}  // namespace minimal::mcp
