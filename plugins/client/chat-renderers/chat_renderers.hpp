#pragma once

// chat-renderers -- how each kind of chat row and display payload looks: the
// user's and the assistant's messages (through the markdown engine),
// thinking, tool activity, attachments, system notes, switches, compactions;
// diffs, files, processes and markdown payloads. Every one is a FALLBACK
// registration: a plugin claiming one kind replaces just that one.

#include <string>
#include <string_view>

#include <ftxui/dom/elements.hpp>

#include "minimal/client/sdk/render.hpp"
#include "minimal/client/sdk/registries.hpp"
#include "minimal/client/sdk/highlighter.hpp"

namespace minimal::client::chat_renderers {

namespace plugins = minimal::client::plugins;

// One preformatted line (code, a diff line, a command) in `color`
// (Color::Default: the surrounding one): the SDK's WrappedLine, which
// continues a line wider than the row behind a muted marker -- never
// clipped, never re-spaced.
ftxui::Element Folded(std::string line, ftxui::Color color, const Theme& theme);

// Verbatim text (tool output) a line per row, each Folded: paragraph()
// collapsed runs of spaces, which garbled column-aligned output (`ls -l`,
// `docker ps`).
ftxui::Element Preformatted(std::string_view text, const Theme& theme);

// An expanded tool row's input summary or multi-line command: at most
// kToolSummaryExpandedLines lines and kToolSummaryExpandedBytes bytes, then
// "…" for a byte cut and "… +N lines" for the lines left out.
std::string CapExpandedSummary(std::string_view summary);

// The tail of a tool's output shown on its row: trailing line ends dropped,
// then at most kToolResultBodyPreviewBytes, starting on a line boundary when
// the window holds one. `cut` is set when anything before it was left out.
std::string_view ResultTail(std::string_view body, bool& cut);

void RegisterMessageRenderers(plugins::MessageRendererRegistry& registry,
                              const plugins::MarkdownEngine& engine);

void RegisterDisplayRenderers(plugins::DisplayRendererRegistry& registry,
                              const plugins::MarkdownEngine& engine,
                              const CodeHighlighter& highlighter);

}  // namespace minimal::client::chat_renderers
