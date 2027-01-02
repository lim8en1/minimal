#pragma once

// `--migrate-config`'s step for commands-md's bodies, which are templates
// (common/template.hpp) now: a body in the placeholder syntax they had before
// is rewritten as the template that renders the same prompt.
//
//   {args}                  -> {{ args }}
//   {N}                     -> {{ positional.<N-1> }}, or
//                              {{ default(positional.<N-1>, "") }} past the
//                              required arguments (an unsupplied one was empty)
//   {name}                  -> {{ name }}           (an argument or a source)
//   {output:src.field}      -> {{ output.src.field }}
//   {x|json}                -> {{ json.x }}, {{ json.positional.<N-1> }},
//                              {{ json.output.src.field }}
//
// Only what the old body filled in is rewritten: a {token} naming nothing
// stayed literal there and is plain text in a template too. A literal '{'
// that would now open a tag ("{{", "{%", "{#", or one just before a
// placeholder) is written as {{ "{" }}. The frontmatter is kept byte for
// byte: a source's `run:` and `sh:` keep their {name}, which is not a
// template.
//
// A body whose only old-looking placeholders sit inside template tags
// (`{{args}}`) and which compiles is a template already: left alone, so a
// second run changes nothing.

#include <optional>
#include <string>
#include <vector>

namespace minimal::startup {

// `text` (a whole command file) with its body rewritten as a template;
// nullopt when there is nothing to rewrite. Throws, naming `file`, when the
// frontmatter does not parse or the rewrite would not compile.
std::optional<std::string> TemplateCommandBody(const std::string& text, const std::string& file);

// A note per thing in `text`, as it now stands, that keeps the command from
// loading and that only its author can fix: a declared name a template
// cannot read (reserved, or not a template name -- the rewrite keeps it), and
// a body that does not compile. Reported, never rewritten; `suffix` follows
// each note. Throws when the frontmatter does not parse.
void NoteCommandBody(const std::string& text, const std::string& file, const std::string& suffix,
                     std::vector<std::string>& notes);

}  // namespace minimal::startup
