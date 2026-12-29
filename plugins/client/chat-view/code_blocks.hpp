#pragma once

// The fenced code blocks of a markdown text, for chat.copy_code: what the
// block holds, as a reader would paste it -- no fences, the fence's own
// indentation taken off. Read from the source, not the render, so a block
// the pane wrapped or highlighted copies exactly as the model wrote it.

#include <string>
#include <string_view>
#include <vector>

namespace minimal::client::chat_view {

struct CodeBlock {
    std::string language;   // the info string's first word; "" when none
    // The lines between the fences, "\n"-joined; no newline after the last,
    // nor trailing blank lines (a paste into a shell must not run it).
    std::string code;
};

// CommonMark fences: three or more backticks or tildes; closed by a run of
// the same character at least as long with nothing after it, or by the end
// of the text. Unlike CommonMark, a fence may sit at any indentation (spaces
// or tabs): without
// parsing the list it is nested in (a reply's code under "2. Run:"), deeper
// is still a fence. So indented (four-space) code blocks are not taken --
// in a reply they are far more often a list's continuation than code.
std::vector<CodeBlock> FencedCodeBlocks(std::string_view markdown);

}  // namespace minimal::client::chat_view
