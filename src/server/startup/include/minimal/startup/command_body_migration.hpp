#pragma once

// `--migrate-config`'s steps for commands-md files, whose bodies and `run:`
// entries are templates (common/template.hpp) now: what was written in the
// placeholder syntax before is rewritten as the template that renders the
// same prompt, or passes the same argv.
//
// The body:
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
// byte.
//
// A body whose only old-looking placeholders sit inside template tags
// (`{{args}}`) and which compiles is a template already: left alone, so a
// second run changes nothing.
//
// The sources (TemplateCommandSources): a `run:` entry's placeholders as in
// the body (no {x|json}: an entry never had it), where the entry saw only
// the sources before its own. An entry naming an optional argument was left
// out when one was not given; now an entry that renders to "" is left out,
// so it becomes {% if o != "" %}...{% endif %} (an entry of {o} alone
// already renders nothing then). A `sh: "<script>"` becomes
//   run: ["/bin/sh", "-c", "<script>", "--", "{{ a }}", ...]
// with each placeholder in the script a "$N" reference written for the
// quoting it sits in (as the old plugin's shell variable references were:
// "$1" bare, $1 inside "..." and an unquoted heredoc body, '"$1"' inside
// '...'), read by the same frozen scan, and its values after "--" ($0). What
// the new rules cannot keep is noted per file: an empty value that passed an
// empty argument is left out now (in a script, moving the values after it);
// an optional a script names ran nothing when not given, and now runs with
// it empty; a placeholder in a quoted heredoc refused the script, and is its
// text now; a script reading its own positional parameters reads them in a
// new order. Sources with no `sh:` and no placeholder outside template
// tags are left alone, so a second run changes nothing; among sources that
// have one, an entry written as a template already (it compiles, holds an
// expression or a statement and no placeholder) keeps its tags. The
// frontmatter is edited in its text, so its comments stay.

#include <optional>
#include <string>
#include <vector>

namespace minimal::startup {

// `text` (a whole command file) with its body rewritten as a template;
// nullopt when there is nothing to rewrite. Throws, naming `file`, when the
// frontmatter does not parse or the rewrite would not compile.
std::optional<std::string> TemplateCommandBody(const std::string& text, const std::string& file);

// `text` (a whole command file) with its sources rewritten as `run:` argv
// templates; nullopt when there is nothing to rewrite. What the rewrite
// changes about how the command runs goes to `notes`, and so does a
// frontmatter comment lost where the text edit could not be made (the
// original is at `original_at`). Throws, naming `file`, when the
// frontmatter does not parse or a rewritten entry would not compile.
std::optional<std::string> TemplateCommandSources(const std::string& text, const std::string& file,
                                                  const std::string& original_at,
                                                  std::vector<std::string>& notes);

// A note per thing in `text`, as it now stands, that keeps the command from
// loading and that only its author can fix: a declared name a template
// cannot read (reserved, or not a template name -- the rewrite keeps it), a
// `run:` entry or a body that does not compile. Reported, never rewritten;
// `suffix` follows each note. Throws when the frontmatter does not parse.
void NoteCommandFile(const std::string& text, const std::string& file, const std::string& suffix,
                     std::vector<std::string>& notes);

}  // namespace minimal::startup
