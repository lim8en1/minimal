// compaction-structured -- the "structured" compaction strategy: the
// summarizer's output is a record_summary tool call, validated against a
// schema and rendered through a template into the summary text.
//
//   register_compaction_strategies  "structured" (core's cut selection, this
//                                   summarizer, record_summary as its request
//                                   tool -- core keeps it on every request of
//                                   a session compacting with it, for the
//                                   prompt cache, and answers stray calls)
//   register_preset_extensions      the preset state binder (options.prompt
//                                   selects the prompt file) and
//                                   record_summary's per-preset definition
//   register_reloadables            the prompt files, re-read at each session
//                                   start and /reload
//
// The prompt is <config dir>/prompts/compression-structured.md, or the
// prompts/<name>.md a preset's options select (structured_prompt.hpp): its
// body the instruction, its frontmatter the tool's description, schema and
// the summary template. Missing or blank, the strategy summarizes as free
// text. Disabled, settings or a preset naming "structured" warns at startup
// and falls back to "summarize".

#include <memory>
#include <string>

#include "minimal/agent/compaction_strategy.hpp"
#include "minimal/agent/context_compactor.hpp"
#include "minimal/agent/preset_extensions.hpp"
#include "minimal/agent/reload_registry.hpp"
#include "minimal/common/config_paths.hpp"
#include "minimal/common/logger.hpp"
#include "minimal/plugins/plugin_abi.h"

#include "structured_compaction.hpp"
#include "structured_prompt.hpp"

namespace {

// Every prompt file the presets select, each as last read. Process
// lifetime, like the plugin handle; made at the first hook that needs it.
std::shared_ptr<minimal::compaction_structured::PromptStore> Store() {
    static const auto store = std::make_shared<minimal::compaction_structured::PromptStore>(
        minimal::common::ConfigDir() / "prompts");
    return store;
}

}  // namespace

extern "C" {

MINIMAL_PLUGIN_ABI_SYMBOLS("compaction-structured")

void minimal_plugin_register_compaction_strategies(
    minimal::agent::CompactionStrategyRegistry& registry,
    const minimal::plugins::PluginRegistrationContext& context) {
    // Read now, so a default file that does not load is in the startup
    // report (and --check) rather than first met at a session start. A
    // user-edited file never fails the registration: for a bundled plugin
    // that aborts the server's startup.
    const auto prompt = Store()->Get({});
    const auto problems = Store()->Refresh().problems;
    for (const auto& problem : problems) {
        if (context.report_warning) context.report_warning(problem);
    }
    // A file that does not load is reported above, with why.
    if (problems.empty() && minimal::agent::IsBlank(prompt->instruction)) {
        minimal::common::DefaultLogger().warn(
            "compaction-structured: the structured compaction prompt is missing or empty -- the "
            "structured strategy runs as free text (compaction.compaction_strategy "
            "\"summarize\" turns it off)");
    }
    registry.Register("structured",
                      minimal::compaction_structured::MakeStructuredCompactionStrategy(Store()));
}

void minimal_plugin_register_preset_extensions(
    minimal::agent::PresetExtensionRegistry& registry,
    const minimal::plugins::PluginRegistrationContext&) {
    // Each preset's prompt, read when it resolves -- a session start,
    // /reload, /agent -- and frozen with it: the session's record_summary
    // definition and its compactions both come from that one reading.
    registry.SetStateBinder(minimal::compaction_structured::MakeStructuredPromptBinder(Store()));
    registry.AddDefinitionBuilder(
        std::string(minimal::compaction_structured::kRecordSummaryToolName),
        minimal::compaction_structured::MakeRecordSummaryDefinitionBuilder(Store()));
}

void minimal_plugin_register_reloadables(minimal::agent::ReloadRegistry& registry,
                                         const minimal::plugins::PluginRegistrationContext&) {
    registry.Register("compaction", [](const minimal::agent::ReloadScope&) {
        return Store()->Refresh();
    });
}

}  // extern "C"
