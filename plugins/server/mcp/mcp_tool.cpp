#include "minimal/mcp/mcp_tool.hpp"

#include <chrono>

#include "minimal/mcp/naming.hpp"
#include "minimal/common/units.hpp"
#include "minimal/common/utf8.hpp"
#include "policy.hpp"

namespace minimal::mcp {

namespace {

tools::ToolResult ErrorResult(const std::string& message) {
    tools::ToolResult result;
    result.is_error = true;
    result.content_text = message;
    return result;
}

std::string_view PlaceholderFor(std::string_view content_type) {
    if (content_type == "image") return "[image content omitted]";
    if (content_type == "audio") return "[audio content omitted]";
    if (content_type == "resource") return "[embedded resource content omitted]";
    return "[unsupported content type omitted]";
}

}  // namespace

tools::ToolResult McpResultToToolResult(const nlohmann::json& call_result) {
    if (!call_result.is_object()) {
        return ErrorResult("MCP server returned a non-object tool result");
    }

    tools::ToolResult result;
    // Checked, not value(): "isError" of the wrong type is server-authored
    // protocol abuse. A non-boolean degrades to false -- the content is
    // rendered as text either way, so no throw and no lost signal channel.
    const bool is_error =
        call_result.contains("isError") && call_result.at("isError").is_boolean() &&
        call_result.at("isError").get<bool>();
    result.is_error = is_error;

    if (!call_result.contains("content") || !call_result.at("content").is_array()) {
        if (is_error) {
            result.content_text = "MCP tool failed (server returned no error detail)";
        } else {
            // A successful call with no content: legal per the protocol
            // (void-style tools). Render as empty text, not as an error.
            result.content_text = "";
        }
        return result;
    }

    // Capped here, at the source, like mcp_connection.cpp's own error-message
    // cap: a misbehaving or malicious MCP server can return success content
    // bounded only by the connection's per-message cap (kMaxStdioLineBytes /
    // kMaxHttpResponseBytes) -- an unbounded log/context line from a remote
    // we do not control, same reasoning as the error path. The agent loop's
    // configurable max_tool_result_bytes ceiling (CapToolResult) still runs
    // afterward and is the real model-facing bound; this just keeps a
    // hostile response from forcing a huge transient allocation/copy before
    // that ceiling ever gets a chance to apply.
    std::string text;
    bool truncated = false;
    for (const auto& item : call_result.at("content")) {
        // At the cap with items still to come: they are dropped, and the
        // marker below must say so even though the text is not over the cap.
        if (text.size() >= kMaxToolResultText) {
            truncated = true;
            break;
        }
        if (!item.is_object() || !item.contains("type") || !item.at("type").is_string()) {
            text += "[malformed content item omitted]";
            continue;
        }
        const std::string type = item.at("type").get<std::string>();
        if (type == "text") {
            // A known type with a bad payload is malformed, not unsupported.
            if (item.contains("text") && item.at("text").is_string()) {
                text += item.at("text").get<std::string>();
            } else {
                text += "[malformed content item omitted]";
            }
        } else {
            text += PlaceholderFor(type);
        }
    }
    if (text.size() > kMaxToolResultText) {
        text = common::TruncateUtf8Bytes(text, kMaxToolResultText);
        truncated = true;
    }
    // The agent's own result cap may spill this text to a file afterwards;
    // the marker travels with it, so the file does not pass for the whole
    // result either.
    static_assert(kMaxToolResultText % common::kMiB == 0, "the marker states the cap in MiB");
    if (truncated) {
        text += "\n[MCP result truncated at " + std::to_string(kMaxToolResultText / common::kMiB) +
                " MiB; the rest was discarded]";
    }
    result.content_text = std::move(text);
    return result;
}

McpTool::McpTool(std::string server_name, llm::ToolDefinition definition,
                 std::shared_ptr<McpInvoker> invoker)
    : server_name_(std::move(server_name)),
      bare_name_(definition.name),
      invoker_(std::move(invoker)) {
    // bare_name_ is what CallTool() sends to the remote server, which does not
    // know about our namespace. The spec -- what the model sees and invokes --
    // carries the namespaced form, and the one copy of the definition: a
    // second, schema included, would be held for the process lifetime.
    spec_.name = McpToolName(server_name_, bare_name_);
    spec_.definition = std::move(definition);
    spec_.definition.name = spec_.name;
}

tools::ToolResult McpTool::execute(const nlohmann::json& input, tools::ToolContext& ctx) {
    auto invoker = invoker_;  // alive even if the manager already re-registered us
    if (!invoker) {
        // The manager's own wording for a server that is down (HandleInvoker).
        return ErrorResult("MCP server '" + server_name_ +
                           "' is not available -- use another tool, or tell the user");
    }

    const auto started = std::chrono::steady_clock::now();
    const McpCallOutcome outcome = invoker->CallTool(bare_name_, input, ctx.cancel_token);
    const auto duration = std::chrono::duration_cast<std::chrono::milliseconds>(
        std::chrono::steady_clock::now() - started);

    // One audit line per invocation, like bash's. Arguments are NOT logged:
    // they are model-generated and can carry anything; only the shape matters.
    ctx.logger.info("mcp tool '{}' on server '{}': {} ({} ms)",
                    spec_.name, server_name_, outcome.ok ? "ok" : outcome.error,
                    duration.count());

    if (!outcome.ok) {
        return ErrorResult("MCP tool '" + spec_.name + "' failed: " + outcome.error);
    }
    return McpResultToToolResult(outcome.result);
}

}  // namespace minimal::mcp
