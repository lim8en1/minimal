#pragma once

// The structured prompt: prompts/<name>.md as this plugin reads it. Its body
// is the summarizer's instruction; its frontmatter, all optional, holds
//
//   description  record_summary's tool description
//   schema       record_summary's input schema (JSON Schema, draft-7)
//   render       the summary text: a template (common::Template) over the
//                call's input
//
// and whatever it leaves out is the built-in's: today's eight-field schema,
// its description and its rendering -- so a file with no frontmatter (an
// edited copy of an older default) works unchanged. A schema of its own
// needs a render of its own: the built-in template reads the built-in
// fields.
//
// PromptStore keeps each file's last good reading; the preset state binder
// hands every preset the prompt its options select, frozen with the preset
// at its resolve (a session start, /reload, /agent), so the session declares
// record_summary from it and its compactions validate and render with it.

#include <cstdint>
#include <filesystem>
#include <memory>
#include <mutex>
#include <string>
#include <string_view>
#include <vector>

#include <nlohmann/json.hpp>

#include "minimal/agent/preset_extensions.hpp"
#include "minimal/agent/reload_registry.hpp"
#include "minimal/common/json_schema.hpp"
#include "minimal/common/logger.hpp"
#include "minimal/common/template.hpp"
#include "minimal/llm/types.hpp"

namespace minimal::compaction_structured {

inline constexpr std::string_view kPluginName = "compaction-structured";

// The structured summary tool. The agent loop puts its definition on EVERY
// main request of a session compacting with "structured" (so the summarizer
// request, which reuses that request's tools, keeps the prompt cache) and
// answers a stray call outside compaction with a no-op error result instead
// of executing anything.
inline constexpr std::string_view kRecordSummaryToolName = "record_summary";

// prompts/<this>.md is the prompt a preset without options gets.
inline constexpr std::string_view kDefaultPromptName = "compression-structured";

struct StructuredPrompt {
    // The body: the summarizer's instruction. Blank: compactions summarize
    // as free text (the session still declares the tool).
    std::string instruction;
    // record_summary as the session declares it: the description, the
    // schema, and strict when the schema passes common::IsStrictCompatible.
    llm::ToolDefinition tool;
    // tool.input_schema, compiled: each call is validated against it.
    std::shared_ptr<const common::CompiledSchema> schema;
    // The summary text, rendered from the call's input.
    common::Template render;
};

// The built-in's three parts, as the bundled file's frontmatter spells them.
const nlohmann::json& DefaultRecordSummarySchema();
std::string_view DefaultRecordSummaryDescription();
std::string_view DefaultSummaryTemplate();

// The built-in with `instruction` as its body.
std::shared_ptr<const StructuredPrompt> MakeDefaultPrompt(std::string instruction);

// A prompt file's text read into its prompt. Throws std::runtime_error naming
// what is wrong: a frontmatter block that does not parse, a key of the wrong
// type, a schema that does not compile or whose root is not an object, a
// template that does not compile, a schema without a render, a key given
// twice. `ignored`
// collects the frontmatter keys it does not know (left out, not refused).
StructuredPrompt ParseStructuredPrompt(std::string_view text, std::vector<std::string>& ignored);

// Every prompt file a preset selected so far, each as last read. Thread-safe:
// resolves run concurrently, and so do refreshes.
class PromptStore {
public:
    explicit PromptStore(std::filesystem::path prompts_dir,
                         const common::Logger& logger = common::DefaultLogger());

    // The prompt `name` selects ("" is the default file), as its file is
    // now: re-read when its stamp (existence, mtime, size) moved. A file that
    // does not read keeps the prompt last read from it -- the built-in with
    // no instruction if none ever did, and for a missing default file.
    // Throws std::invalid_argument for a name that is not a bare file name,
    // or whose file does not exist: the preset naming it does not resolve.
    // A re-read logs what changed and what it could not load.
    std::shared_ptr<const StructuredPrompt> Get(std::string_view name);

    // Every file read so far, re-read when its stamp moved: what changed
    // ("record_summary schema changed") and the standing problems, for
    // /reload's answer (agent::ReloadRegistry).
    agent::ReloadReport Refresh();

private:
    struct Entry {
        std::string name;  // "" for the default file
        std::filesystem::path path;
        bool stamped = false;
        bool exists = false;
        std::filesystem::file_time_type mtime{};
        std::uintmax_t size = 0;
        int stat_error = 0;  // the stat's errno-style code, 0 when it succeeded
        // The last good reading; the built-in with no instruction before one.
        std::shared_ptr<const StructuredPrompt> prompt;
        bool good = false;  // a reading succeeded (a missing default file is one)
        std::vector<std::string> problems;
    };

    Entry& EntryFor(std::string_view name);
    // Re-reads the entry when its stamp moved; what changed, and the
    // problems now standing.
    agent::ReloadReport Reread(Entry& entry);

    std::filesystem::path prompts_dir_;
    const common::Logger& logger_;
    std::mutex mutex_;
    std::vector<Entry> entries_;
};

// The preset state binder: `plugins: {compaction-structured: {options:
// {prompt: <name>}}}` selects prompts/<name>.md, no options the default file.
// The state is the preset's std::shared_ptr<const StructuredPrompt>.
agent::PresetStateBinder MakeStructuredPromptBinder(std::shared_ptr<PromptStore> store);

// The prompt a preset bound (its PresetToolContext / CompactionRequest
// preset_state), or null.
inline const StructuredPrompt* StructuredPromptOf(const void* preset_state) {
    return static_cast<const StructuredPrompt*>(preset_state);
}

// record_summary as a preset declares it: the tool of the prompt it bound,
// or -- bound none -- of `store`'s default prompt, the one the strategy then
// summarizes with.
agent::PresetToolDefinitionBuilder MakeRecordSummaryDefinitionBuilder(
    std::shared_ptr<PromptStore> store);

}  // namespace minimal::compaction_structured
