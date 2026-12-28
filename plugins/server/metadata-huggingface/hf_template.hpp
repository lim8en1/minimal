#pragma once

// What a model's chat template says about reasoning, read without running
// it. Pure: no I/O.
//
// The template is Jinja. Only its code -- {% statements %} and
// {{ expressions }} -- is read, never its text, {# comments #} or
// {% raw %} sections, and only these shapes count:
//
//   enable_thinking            read as a variable (not set, nor bound by a
//                              for loop or macro): the template switches
//                              thinking off when the caller says
//                              (thinking_toggle). llama.cpp sets it for
//                              every request.
//   reasoning_effort == 'low'  the effort values the template tells apart --
//   'low' != reasoning_effort  compared with ==, !=, `in [...]` or `not in
//                              [...]`, also after `| default('...')` -- and its
//   reasoning_effort in [...]  default (`set reasoning_effort = '...'`,
//                              `reasoning_effort | default('...')`, also with
//                              `, true`) beside them, kept when they are effort
//                              words and in that vocabulary's order (efforts).
//                              A template that only interpolates the value
//                              (gpt-oss's "Reasoning: " + reasoning_effort)
//                              names no values: no ladder, never a guessed one.
//   reasoning_effort in name   membership in a list or dict set once to a
//                              literal (`set name = ['low', 'high']`, `set
//                              name = {'low': 8, 'high': 256}`: its keys),
//                              never changed after (no second set, no
//                              append/update): the values it holds. A dict
//                              with a key that is not a string literal, or a
//                              name set twice, says nothing.
//   effort == 'low'            a name set once to the variable (`set effort =
//                              reasoning_effort | default('high')`), or to
//                              such a name, and bound nowhere else (no second
//                              set, loop, macro parameter): read as the
//                              variable.
//
// A comparison counts only when nothing around it binds tighter -- the
// compared value is not concatenated, filtered or sliced ('x' ~
// reasoning_effort == 'low', name | reject(...)).
//   reasoning_content          read: the template renders an assistant
//                              turn's reasoning (renders_reasoning).
//   tool_calls                 read: the template renders tool calls
//                              (renders_tool_calls).
//
// An attribute of the same name (message.reasoning_effort) is not the
// variable. Anything else is not understood, which says nothing.

#include <optional>
#include <string>
#include <string_view>
#include <vector>

#include <nlohmann/json.hpp>

namespace minimal::metadata_huggingface {

struct TemplateFacts {
    bool thinking_toggle = false;
    std::vector<std::string> efforts;  // lowest first
    bool renders_reasoning = false;
    bool renders_tool_calls = false;

    bool operator==(const TemplateFacts&) const = default;
};

TemplateFacts AnalyzeChatTemplate(std::string_view chat_template);

// The chat template a repository's model info carries
// (GET /api/models/<repo>?expand[]=config): `config.chat_template_jinja` (the
// repository's chat_template.jinja), else `config.tokenizer_config.
// chat_template` -- a string, or a list of named templates, of which the
// one named "default". nullopt: the repository has none.
std::optional<std::string> ChatTemplateOf(const nlohmann::json& model_info);

// The chat template Hugging Face extracted from a GGUF repository's model
// file (GET /api/models/<repo>?expand[]=gguf): `gguf.chat_template`.
// nullopt: none.
std::optional<std::string> GgufChatTemplateOf(const nlohmann::json& model_info);

}  // namespace minimal::metadata_huggingface
