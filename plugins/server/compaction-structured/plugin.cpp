// compaction-structured -- the "structured" compaction strategy: the
// summarizer's output is a record_summary tool call parsed into typed
// sections (task, done, next steps, ...), not free text.
//
//   register_compaction_strategies  "structured" (core's cut selection, this
//                                   summarizer, record_summary as its request
//                                   tool -- core keeps it on every request for
//                                   the prompt cache and answers stray calls)
//   register_reloadables            the instruction, re-read at each session
//                                   start and /reload
//
// The instruction is <config dir>/prompts/compression-structured.md; missing
// or unparseable, the strategy runs as core's free-text summarizer. Disabled, settings or a
// preset naming "structured" warns at startup and falls back to "summarize".

#include <filesystem>
#include <memory>
#include <string>

#include "minimal/agent/compaction_strategy.hpp"
#include "minimal/agent/reload_registry.hpp"
#include "minimal/common/config_paths.hpp"
#include "minimal/common/live_value.hpp"
#include "minimal/plugins/plugin_abi.h"

#include "structured_compaction.hpp"

namespace {

std::filesystem::path InstructionPath() {
    return minimal::common::ConfigDir() / "prompts" / "compression-structured.md";
}

// The instruction in use: read at registration, replaced by a reload.
// Process lifetime, like the plugin handle.
std::shared_ptr<minimal::common::LiveValue<std::string>>& Instruction() {
    static std::shared_ptr<minimal::common::LiveValue<std::string>> instruction;
    return instruction;
}

}  // namespace

extern "C" {

MINIMAL_PLUGIN_ABI_SYMBOLS("compaction-structured")

void minimal_plugin_register_compaction_strategies(
    minimal::agent::CompactionStrategyRegistry& registry,
    const minimal::plugins::PluginRegistrationContext&) {
    Instruction() = std::make_shared<minimal::common::LiveValue<std::string>>(
        minimal::compaction_structured::LoadStructuredInstruction(InstructionPath()));
    registry.Register("structured",
                      minimal::compaction_structured::MakeStructuredCompactionStrategy(Instruction()));
}

void minimal_plugin_register_reloadables(minimal::agent::ReloadRegistry& registry,
                                         const minimal::plugins::PluginRegistrationContext&) {
    registry.Register("compaction", [](const minimal::agent::ReloadScope&) {
        if (!Instruction()) return minimal::agent::ReloadReport{};
        return minimal::compaction_structured::ReloadStructuredInstruction(*Instruction(),
                                                                           InstructionPath());
    });
}

}  // extern "C"
