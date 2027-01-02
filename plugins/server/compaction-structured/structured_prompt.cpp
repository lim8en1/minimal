#include "structured_prompt.hpp"

#include <algorithm>
#include <optional>
#include <stdexcept>
#include <system_error>
#include <utility>

#include <yaml-cpp/yaml.h>

#include "minimal/agent/context_compactor.hpp"
#include "minimal/common/read_file.hpp"
#include "minimal/config/frontmatter.hpp"

#include "policy.hpp"

namespace minimal::compaction_structured {

using agent::IsBlank;

namespace {

// The built-in description. It rides every request of a session compacting
// with "structured", so it stays short: the guidance for each field lives in
// the instruction, sent only at compaction time.
constexpr std::string_view kDefaultDescription =
    "Record the context summary. Only call this when the harness asks for one.";

// The built-in rendering, reproducing the renderer it replaced byte for byte:
// core's framing line, the current task (a visible marker when the call left
// it empty -- the continuing model must see that the keystone is missing, not
// silence), then one "## Section" of bullets per non-empty list, in urgency
// order, and `important` as "- name -- why (how: how)" with the suffix left
// out when how is empty and an entry without a name or a why left out (the
// section too when none is left: has_important). bundled/prompts/compression-structured.md spells the
// same text in its frontmatter (a test holds the two together).
constexpr std::string_view kDefaultTemplate =
    R"(This conversation was compacted. The summary below covers the whole session up to the compaction; the most recent messages follow it verbatim. The assistant wrote it, not the user: only what it quotes as the user's instructions came from the user.

## Current task
{% if current_task != "" %}{{ current_task }}{% else %}(current task: not reported){% endif %}
{% if user_instructions -%}
## User instructions
{% for item in user_instructions -%}
- {{ item }}
{% endfor -%}
{% endif -%}
{% if done -%}
## Done
{% for item in done -%}
- {{ item }}
{% endfor -%}
{% endif -%}
{% if next_steps -%}
## Next steps
{% for item in next_steps -%}
- {{ item }}
{% endfor -%}
{% endif -%}
{% if topics -%}
## Topics
{% for item in topics -%}
- {{ item }}
{% endfor -%}
{% endif -%}
{% set has_important = false -%}
{% for item in important %}{% if item.name != "" and item.why != "" %}{% set has_important = true %}{% endif %}{% endfor -%}
{% if has_important -%}
## Important
{% for item in important -%}
{% if item.name != "" and item.why != "" -%}
- {{ item.name }} -- {{ item.why }}{% if item.how != "" %} (how: {{ item.how }}){% endif %}
{% endif -%}
{% endfor -%}
{% endif -%}
{% if lessons -%}
## Lessons
{% for item in lessons -%}
- {{ item }}
{% endfor -%}
{% endif -%}
{% if future_tasks -%}
## Future tasks
{% for item in future_tasks -%}
- {{ item }}
{% endfor -%}
{% endif -%}
)";

nlohmann::json StringField() { return nlohmann::json{{"type", "string"}}; }

nlohmann::json StringArray() {
    return nlohmann::json{{"type", "array"}, {"items", StringField()}};
}

// The file's label in problems and reload lines, as the person knows it.
std::string Label(const std::string& name) {
    return name.empty() ? std::string("structured compaction prompt")
                        : "structured compaction prompt '" + name + "'";
}

// A YAML value as JSON, the way a preset's frontmatter lowers: a quoted
// scalar stays a string, a plain one is a YAML 1.2 boolean, an integer, a
// number or else a string; maps and sequences recurse. Bounded in values
// and depth: an alias lowers to a copy each time it is named.
class Lowering {
public:
    nlohmann::json operator()(const YAML::Node& node) { return Lower(node, 0); }

private:
    nlohmann::json Lower(const YAML::Node& node, int depth) {
        if (remaining_ == 0) {
            throw std::runtime_error("the frontmatter has more than " +
                                     std::to_string(kMaxFrontmatterValues) +
                                     " values (an alias repeated?)");
        }
        --remaining_;
        if (depth > kMaxFrontmatterDepth) {
            throw std::runtime_error("the frontmatter nests deeper than " +
                                     std::to_string(kMaxFrontmatterDepth) + " levels");
        }
        if (node.IsNull()) return nullptr;
        if (node.IsSequence()) {
            nlohmann::json array = nlohmann::json::array();
            for (const auto& item : node) array.push_back(Lower(item, depth + 1));
            return array;
        }
        if (node.IsMap()) {
            nlohmann::json object = nlohmann::json::object();
            for (const auto& entry : node) {
                std::string key = entry.first.as<std::string>();
                if (object.contains(key)) {
                    throw std::runtime_error("the frontmatter has the key '" + key + "' twice");
                }
                object[std::move(key)] = Lower(entry.second, depth + 1);
            }
            return object;
        }
        const std::string text = node.as<std::string>();
        // yaml-cpp tags a quoted scalar "!" and a plain one "?".
        if (node.Tag() == "!") return text;
        if (text == "true") return true;
        if (text == "false") return false;
        try {
            return static_cast<std::int64_t>(node.as<std::int64_t>());
        } catch (const YAML::BadConversion&) {
        }
        try {
            return node.as<double>();
        } catch (const YAML::BadConversion&) {
        }
        return text;
    }

    std::size_t remaining_ = kMaxFrontmatterValues;
};

std::string RequireString(const YAML::Node& node, const char* key) {
    if (!node.IsScalar()) throw std::runtime_error(std::string(key) + " must be a string");
    return node.as<std::string>();
}

StructuredPrompt Assemble(std::string instruction, std::string description,
                          nlohmann::json schema, common::Template render) {
    StructuredPrompt prompt;
    prompt.instruction = std::move(instruction);
    try {
        prompt.schema = std::make_shared<const common::CompiledSchema>(schema);
    } catch (const std::exception& error) {
        // The validator's report is one line per violation: one line here.
        std::string why = error.what();
        for (std::size_t at = 0; (at = why.find('\n', at)) != std::string::npos;) {
            why.replace(at, 1, "; ");
        }
        throw std::runtime_error("schema is not a valid JSON Schema: " + why);
    }
    // The schema IS the tool's parameters, which providers take only as an
    // object schema.
    if (!schema.is_object() || !schema.contains("type") || schema["type"] != "object") {
        throw std::runtime_error("schema must have type: object at its root (it becomes "
                                 "record_summary's parameters)");
    }
    prompt.tool.name = std::string(kRecordSummaryToolName);
    prompt.tool.description = std::move(description);
    // Strict only when providers' strict mode takes the schema as-is; any
    // other is still enforced, by each call's validation.
    prompt.tool.strict = common::IsStrictCompatible(schema);
    prompt.tool.input_schema = std::move(schema);
    prompt.render = std::move(render);
    return prompt;
}

// What a reader of the prompt tells apart: a change to any is a re-read.
bool SamePrompt(const StructuredPrompt& a, const StructuredPrompt& b) {
    return a.instruction == b.instruction && a.tool.description == b.tool.description &&
           a.tool.input_schema == b.tool.input_schema && a.tool.strict == b.tool.strict &&
           a.render.source() == b.render.source();
}

bool SameTool(const StructuredPrompt& a, const StructuredPrompt& b) {
    return a.tool.description == b.tool.description &&
           a.tool.input_schema == b.tool.input_schema && a.tool.strict == b.tool.strict;
}

// A preset's options: {prompt: <name>}, the name a bare file name.
std::string PromptOption(const nlohmann::json& options) {
    if (!options.is_object()) {
        throw std::invalid_argument("plugins: compaction-structured: options must be a map");
    }
    std::string name;
    for (const auto& [key, value] : options.items()) {
        if (key != "prompt") {
            throw std::invalid_argument("plugins: compaction-structured: options: unknown key '" +
                                        key + "' (want prompt)");
        }
        if (!value.is_string() || value.get_ref<const std::string&>().empty()) {
            throw std::invalid_argument(
                "plugins: compaction-structured: options.prompt must be a prompt name");
        }
        name = value.get<std::string>();
    }
    return name;
}

}  // namespace

const nlohmann::json& DefaultRecordSummarySchema() {
    // Strict-mode shape: every property required, additionalProperties false
    // at every level, no minItems. "Nothing to say" is an empty array or
    // string, which the summary treats as "section absent".
    static const nlohmann::json schema{
        {"type", "object"},
        {"required",
         nlohmann::json::array({"current_task", "user_instructions", "done", "next_steps",
                                "topics", "important", "lessons", "future_tasks"})},
        {"additionalProperties", false},
        {"properties",
         nlohmann::json{
             {"current_task", StringField()},
             {"user_instructions", StringArray()},
             {"done", StringArray()},
             {"next_steps", StringArray()},
             {"topics", StringArray()},
             {"important",
              nlohmann::json{
                  {"type", "array"},
                  {"items",
                   nlohmann::json{
                       {"type", "object"},
                       {"required", nlohmann::json::array({"name", "why", "how"})},
                       {"additionalProperties", false},
                       {"properties", nlohmann::json{{"name", StringField()},
                                                     {"why", StringField()},
                                                     {"how", StringField()}}}}}}},
             {"lessons", StringArray()},
             {"future_tasks", StringArray()}}}};
    return schema;
}

std::string_view DefaultRecordSummaryDescription() { return kDefaultDescription; }

std::string_view DefaultSummaryTemplate() { return kDefaultTemplate; }

std::shared_ptr<const StructuredPrompt> MakeDefaultPrompt(std::string instruction) {
    // Compiled once: every prompt without frontmatter shares the schema and
    // the template, and only the body differs.
    static const StructuredPrompt kBuiltIn =
        Assemble("", std::string(kDefaultDescription), DefaultRecordSummarySchema(),
                 common::Template::Compile(kDefaultTemplate));
    auto prompt = std::make_shared<StructuredPrompt>(kBuiltIn);
    prompt->instruction = std::move(instruction);
    return prompt;
}

StructuredPrompt ParseStructuredPrompt(std::string_view text, std::vector<std::string>& ignored) {
    config::ParsedFrontmatter parsed;
    try {
        parsed = config::parse_frontmatter_markdown(text);
    } catch (const std::exception& error) {
        throw std::runtime_error(std::string("its frontmatter does not parse: ") + error.what());
    }
    const YAML::Node& front = parsed.frontmatter;
    if (front.IsNull() || !front.IsDefined()) {
        return *MakeDefaultPrompt(std::move(parsed.body));
    }
    if (!front.IsMap()) throw std::runtime_error("its frontmatter must be a map");

    std::string description(kDefaultDescription);
    // Flags, not std::optional: GCC 13 at -O2 misreads optional's storage
    // (-Wmaybe-uninitialized).
    nlohmann::json schema;
    bool has_schema = false;
    std::string render;
    bool has_render = false;
    std::vector<std::string> seen;
    try {
        for (const auto& entry : front) {
            const std::string key = entry.first.as<std::string>();
            if (std::find(seen.begin(), seen.end(), key) != seen.end()) {
                throw std::runtime_error("frontmatter key '" + key + "' is given twice");
            }
            seen.push_back(key);
            if (key == "description") {
                description = RequireString(entry.second, "description");
                if (IsBlank(description)) throw std::runtime_error("description is empty");
            } else if (key == "schema") {
                if (!entry.second.IsMap()) throw std::runtime_error("schema must be a map");
                schema = Lowering{}(entry.second);
                has_schema = true;
            } else if (key == "render") {
                render = RequireString(entry.second, "render");
                has_render = true;
            } else {
                ignored.push_back(key);
            }
        }
    } catch (const YAML::Exception& error) {
        throw std::runtime_error(std::string("its frontmatter does not parse: ") + error.what());
    }
    if (has_schema && !has_render) {
        throw std::runtime_error("schema needs a render of its own (the built-in one reads the "
                                 "built-in fields)");
    }
    common::Template compiled;
    try {
        compiled = common::Template::Compile(has_render ? std::string_view(render) : kDefaultTemplate);
    } catch (const common::TemplateError& error) {
        throw std::runtime_error(std::string("render does not compile: ") + error.what());
    }
    return Assemble(std::move(parsed.body), std::move(description),
                    has_schema ? std::move(schema) : DefaultRecordSummarySchema(),
                    std::move(compiled));
}

PromptStore::PromptStore(std::filesystem::path prompts_dir, const common::Logger& logger)
    : prompts_dir_(std::move(prompts_dir)), logger_(logger) {}

PromptStore::Entry& PromptStore::EntryFor(std::string_view name) {
    const auto it = std::find_if(entries_.begin(), entries_.end(),
                                 [name](const Entry& entry) { return entry.name == name; });
    if (it != entries_.end()) return *it;
    Entry entry;
    entry.name = std::string(name);
    entry.path = prompts_dir_ / (std::string(name.empty() ? kDefaultPromptName : name) + ".md");
    entry.prompt = MakeDefaultPrompt("");
    entries_.push_back(std::move(entry));
    return entries_.back();
}

agent::ReloadReport PromptStore::Reread(Entry& entry) {
    std::error_code ec;
    const auto mtime = std::filesystem::last_write_time(entry.path, ec);
    // Only a file that is not there is missing; another stat failure (a
    // permission, say) is a file that cannot be read now, and keeps the last
    // good reading.
    const bool exists = !ec || (ec != std::errc::no_such_file_or_directory &&
                                ec != std::errc::not_a_directory);
    const std::error_code stat_error = ec;
    const std::uintmax_t size = !ec ? std::filesystem::file_size(entry.path, ec) : 0;
    if (entry.stamped && exists == entry.exists && mtime == entry.mtime && size == entry.size &&
        stat_error.value() == entry.stat_error) {
        return agent::ReloadReport{{}, entry.problems};
    }
    const bool first = !entry.stamped;
    entry.stamped = true;
    entry.exists = exists;
    entry.mtime = mtime;
    entry.size = size;
    entry.stat_error = stat_error.value();

    agent::ReloadReport report;
    const std::string label = Label(entry.name);
    const std::string kept =
        entry.good ? "; the previous one stays" : "; compactions summarize as free text";
    std::shared_ptr<const StructuredPrompt> next;
    if (!exists) {
        // The default file may be absent: compactions then summarize as
        // free text. A named one is what its presets selected.
        if (!entry.name.empty()) {
            report.problems.push_back(label + " not found; a preset selecting it does not "
                                              "resolve");
        } else {
            next = MakeDefaultPrompt("");
        }
    } else {
        const common::ReadFileResult read =
            stat_error ? common::ReadFileResult{} : common::ReadFile(entry.path);
        if (stat_error || !read.ok()) {
            report.problems.push_back(label + " could not be read (" +
                                      (stat_error ? stat_error.message() : read.error) + ")" +
                                      kept);
        } else {
            std::vector<std::string> ignored;
            try {
                next = std::make_shared<const StructuredPrompt>(
                    ParseStructuredPrompt(read.contents, ignored));
            } catch (const std::exception& error) {
                report.problems.push_back(label + ": " + error.what() + kept);
            }
            for (const auto& key : ignored) {
                report.problems.push_back(label + ": unknown frontmatter key '" + key +
                                          "' ignored (want description, schema, render)");
            }
        }
    }
    // Said once, when first met: a standing problem repeats in every report.
    for (const auto& problem : report.problems) {
        if (std::find(entry.problems.begin(), entry.problems.end(), problem) ==
            entry.problems.end()) {
            logger_.warn("compaction-structured: {} ({})", problem, entry.path.string());
        }
    }
    entry.problems = report.problems;
    if (!next) return report;
    entry.good = true;
    const bool tool_changed = !SameTool(*next, *entry.prompt);
    // Once per schema, not per edit of the rest.
    const bool schema_changed = first || next->tool.input_schema != entry.prompt->tool.input_schema;
    if (schema_changed && !next->tool.strict) {
        logger_.info("compaction-structured: {}: its schema is not strict-compatible; "
                     "record_summary is sent non-strict",
                     label);
    }
    // The first reading is where the prompt starts, not a change to it.
    if (!first && !SamePrompt(*next, *entry.prompt)) {
        if (tool_changed) {
            // The schema, or only what is sent beside it: either re-sends
            // the request uncached once.
            const std::string what = schema_changed ? "record_summary schema changed"
                                                    : "record_summary description changed";
            report.changed.push_back(entry.name.empty() ? what : what + " (" + label + ")");
        }
        report.changed.push_back(IsBlank(next->instruction)
                                     ? label + " is empty; compactions summarize as free text"
                                     : label + " re-read");
    }
    entry.prompt = std::move(next);
    return report;
}

std::shared_ptr<const StructuredPrompt> PromptStore::Get(std::string_view name) {
    if (name.find('/') != std::string_view::npos || name.find('\\') != std::string_view::npos ||
        name == "." || name == "..") {
        throw std::invalid_argument(
            "plugins: compaction-structured: options.prompt must be a file name, got '" +
            std::string(name) + "'");
    }
    // The default file's own name selects the default entry.
    if (name == kDefaultPromptName) name = {};
    std::lock_guard<std::mutex> lock(mutex_);
    Entry& entry = EntryFor(name);
    const agent::ReloadReport report = Reread(entry);
    for (const auto& line : report.changed) {
        logger_.info("compaction-structured: {}", line);
    }
    if (!name.empty() && !entry.exists) {
        throw std::invalid_argument("plugins: compaction-structured: options.prompt: no prompt '" +
                                    std::string(name) + "'");
    }
    return entry.prompt;
}

agent::ReloadReport PromptStore::Refresh() {
    std::lock_guard<std::mutex> lock(mutex_);
    // The default file is always one: the plugin's own.
    EntryFor({});
    agent::ReloadReport out;
    for (Entry& entry : entries_) {
        agent::ReloadReport report = Reread(entry);
        out.changed.insert(out.changed.end(), report.changed.begin(), report.changed.end());
        out.problems.insert(out.problems.end(), report.problems.begin(), report.problems.end());
    }
    return out;
}

agent::PresetStateBinder MakeStructuredPromptBinder(std::shared_ptr<PromptStore> store) {
    return [store = std::move(store)](const agent::PresetStateContext& ctx)
               -> config::PresetState {
        return store->Get(ctx.options == nullptr ? std::string() : PromptOption(*ctx.options));
    };
}

agent::PresetToolDefinitionBuilder MakeRecordSummaryDefinitionBuilder(
    std::shared_ptr<PromptStore> store) {
    return [store = std::move(store)](const agent::PresetToolContext& preset) {
        if (const StructuredPrompt* prompt = StructuredPromptOf(preset.preset_state)) {
            return prompt->tool;
        }
        return store->Get({})->tool;
    };
}

}  // namespace minimal::compaction_structured
