#pragma once

// chat-renderers -- how each kind of chat row and display payload looks: the
// user's and the assistant's messages (through the markdown engine),
// thinking, tool activity, attachments, system notes, switches, compactions;
// diffs, files, processes and markdown payloads. Every one is a FALLBACK
// registration: a plugin claiming one kind replaces just that one.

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

void RegisterMessageRenderers(plugins::MessageRendererRegistry& registry,
                              const plugins::MarkdownEngine& engine);

void RegisterDisplayRenderers(plugins::DisplayRendererRegistry& registry,
                              const plugins::MarkdownEngine& engine,
                              const CodeHighlighter& highlighter);

}  // namespace minimal::client::chat_renderers
