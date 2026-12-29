#include "python_command.hpp"

#include <sstream>

#include "minimal/commands/command_context.hpp"
#include "policy.hpp"

namespace minimal::tools_python {

minimal::commands::CommandResult PythonCommand::Execute(
    minimal::commands::CommandContext& context, const minimal::commands::CommandArgs& args) {
    if (store_ == nullptr) {
        return minimal::commands::CommandResult::Error("the interpreter store is unavailable");
    }
    if (args.positional.size() == 1 && args.positional[0] == "restart") {
        if (!store_->Erase(context.session().session_id(), "restarted by /python restart")) {
            return minimal::commands::CommandResult::Ok(
                "no python interpreter in this session; the next python_exec starts one");
        }
        return minimal::commands::CommandResult::Ok(
            "interpreter killed; the next python_exec starts a fresh one");
    }
    if (!args.positional.empty()) {
        return minimal::commands::CommandResult::Error("usage: " + std::string(Usage()));
    }

    const auto rows = store_->List(context.session().session_id());
    if (rows.empty()) {
        return minimal::commands::CommandResult::Ok(
            "no python interpreter in this session (python_exec starts one)");
    }
    std::ostringstream out;
    for (const auto& row : rows) {
        out << "pid " << row.pid << (row.alive ? "  alive" : "  dead") << "  " << row.python
            << (row.version.empty() ? "" : " (" + row.version + ")") << '\n';
        out << "  environment: " << (row.venved ? "project venv" : "system python")
            << ", declared entries: " << row.declared_count << '\n';
        if (!row.pending.empty()) {
            out << "  pending:";
            std::size_t listed = 0;
            for (const auto& task : row.pending) {
                if (listed++ == kMaxListedPending) break;
                out << ' ' << task.id;
                if (task.max_runtime > 0) out << "(deadline " << task.max_runtime << "s)";
                if (task.stream_bytes > 0) out << "(" << task.stream_bytes << "B streamed)";
            }
            if (row.pending.size() > kMaxListedPending) {
                out << " (+" << row.pending.size() - kMaxListedPending << " more)";
            }
            out << '\n';
        }
    }
    return minimal::commands::CommandResult::Ok(out.str());
}

}  // namespace minimal::tools_python
