#pragma once

// A titled block of the system prompt that is not the preset's own body:
// context contributors' sections (AGENTS.md, memory, permissions), core's
// signal-channel instructions, preset prompt appendices (preloaded skills).
// Whoever supplies one gives its title, body and source; the framing is
// core's (RenderContextSection), so every block is bounded the same way.
//
// Why a frame at all: a body is often markdown with headings of its own (an
// AGENTS.md), so headings cannot mark where one block ends; and some chat
// templates splice the whole system prompt into the user's turn, where an
// unframed tail runs straight into the user's words.

#include <string>

namespace minimal::llm {

struct ContextSection {
    std::string title;  // the frame's `title`: what this block is
    std::string body;
    // Where the body comes from when it is not the supplier's own text -- a
    // file a project or user wrote (an AGENTS.md as a path relative to the
    // project root, a skill's SKILL.md). The frame's `source`.
    std::string source;
};

// `<context-section title=".." source="..">`, a newline, the body, a newline
// unless the body ends in one, `</context-section>`. An empty title or
// source omits that attribute. Attribute values are XML-escaped with control
// characters dropped. In the body, every `<context-section` and
// `</context-section`, in any letter case, has its `<` escaped: a body can
// neither close its frame early nor forge one, so the only live tags are the
// ones this function writes.
std::string RenderContextSection(const ContextSection& section);

}  // namespace minimal::llm
