#pragma once

// Text templates over JSON data, for plugins: a template compiled once and
// rendered against an nlohmann::json value. An SDK header. The syntax is
// Jinja's as inja 3.5 implements it (https://pantor.github.io/inja/):
//
//   {{ name }}  {{ item.field }}  {{ list.0 }}    a value (a string bare,
//                                                 anything else as JSON)
//   {% if x != "" %}...{% else if y %}...{% endif %}
//   {% for item in list %}...{% endfor %}          (loop.index, loop.is_last)
//   {% for key, value in object %}...{% endfor %}
//   {# a comment #}
//   {%- / -%} {{- / -}}                           strip the whitespace beside
//   length(x) join(list, ", ") upper(x) default(x, "y") exists("x") ...
//
// Truthiness is inja's: false, 0 and null are false, and so are an empty
// array and an empty object -- an empty STRING is true, so test it with
// `!= ""`. There are no line statements: a line starting "##" is text (a
// Markdown heading), not a statement.
//
// What a template cannot do, whatever its author writes:
//   - read a file or another template: {% include %} and {% extends %} are
//     refused at compile;
//   - read the environment or call anything beyond inja's built-in
//     functions, which only compute over the data: nothing else is
//     registered;
//   - re-evaluate a value: data is inserted as text, so a value holding
//     "{{ x }}" renders as those characters;
//   - produce unbounded output: Render stops at its cap.
//
// A variable the data does not define is an ERROR at render, not an empty
// string: a typo in a field name must not render as silence. Test for an
// optional one with exists("name") / existsIn(object, "key"), or default().
//
// Consumers: the compaction-structured plugin's summary template; the node
// plugin's input_template, which renders a node's input into its prompt; and
// commands-md's command bodies and `run:` entries (which --migrate-config
// compiles to check what it writes them as).

#include <cstddef>
#include <memory>
#include <stdexcept>
#include <string>
#include <string_view>

#include <nlohmann/json.hpp>

#include "minimal/common/template_policy.hpp"

namespace minimal::common {

// A template that did not compile or render. what() is "line:col: message"
// when the position is known (a syntax error, an undefined variable), else
// the message alone; line() and column() are 1-based, 0 when unknown.
class TemplateError : public std::runtime_error {
public:
    TemplateError(const std::string& message, std::size_t line, std::size_t column);
    std::size_t line() const { return line_; }
    std::size_t column() const { return column_; }

private:
    std::size_t line_;
    std::size_t column_;
};

class Template {
public:
    // The empty template: renders "".
    Template();

    // Compiles `source`. Throws TemplateError for a syntax error or a
    // refused statement (include, extends).
    static Template Compile(std::string_view source);

    // `data` rendered through the template. Throws TemplateError for an
    // undefined variable, a function given the wrong type, or output past
    // `max_bytes` (the render stops there). Thread-safe: a compiled template
    // is immutable.
    std::string Render(const nlohmann::json& data,
                       std::size_t max_bytes = kMaxTemplateOutputBytes) const;

    // The text it was compiled from.
    const std::string& source() const;

private:
    struct Compiled;
    explicit Template(std::shared_ptr<const Compiled> compiled);
    std::shared_ptr<const Compiled> compiled_;
};

}  // namespace minimal::common
