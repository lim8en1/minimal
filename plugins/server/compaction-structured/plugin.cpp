// compaction-structured -- the "structured" compaction strategy: the
// summarizer's output is a record_summary tool call parsed into typed
// sections (task, done, next steps, ...), not free text.
//
//   register_compaction_strategies  "structured" (core's cut selection, this
//                                   summarizer, record_summary as its request
//                                   tool -- core keeps it on every request of
//                                   a session compacting with it, for the
//                                   prompt cache, and answers stray calls)
//   register_reloadables            the instruction, re-read at each session
//                                   start and /reload
//
// The instruction is <config dir>/prompts/compression-structured.md; missing,
// blank or unparseable, the strategy summarizes as free text. Disabled,
// settings or a preset naming "structured" warns at startup and falls back to
// "summarize".

#include <cstdint>
#include <filesystem>
#include <memory>
#include <mutex>
#include <string>
#include <system_error>
#include <vector>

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

// The reloadable's state. Refreshes run on whatever thread builds a
// session, so they are serialized (the reload is a check-then-set), and the
// file is parsed only when its stamp moved -- an unchanged file repeats the
// problems it had, which stand until it is fixed.
struct Refresher {
    std::mutex mu;
    bool stamped = false;
    bool exists = false;
    std::filesystem::file_time_type mtime{};
    std::uintmax_t size = 0;
    std::vector<std::string> problems;

    minimal::agent::ReloadReport Refresh(minimal::common::LiveValue<std::string>& instruction,
                                         const std::filesystem::path& path) {
        std::lock_guard<std::mutex> lock(mu);
        std::error_code ec;
        const auto now_mtime = std::filesystem::last_write_time(path, ec);
        const bool now_exists = !ec;
        const std::uintmax_t now_size = now_exists ? std::filesystem::file_size(path, ec) : 0;
        if (stamped && now_exists == exists && now_mtime == mtime && now_size == size) {
            return minimal::agent::ReloadReport{{}, problems};
        }
        stamped = true;
        exists = now_exists;
        mtime = now_mtime;
        size = now_size;
        auto report = minimal::compaction_structured::ReloadStructuredInstruction(instruction, path);
        problems = report.problems;
        return report;
    }
};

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
        // Process lifetime, like the instruction it refreshes.
        static Refresher refresher;
        if (!Instruction()) return minimal::agent::ReloadReport{};
        return refresher.Refresh(*Instruction(), InstructionPath());
    });
}

}  // extern "C"
