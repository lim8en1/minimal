#include "python_store.hpp"

namespace minimal::tools_python {

namespace {

// Whether the interpreter's session incarnation is over: its lifetime was
// set and has expired. An unset one (a host that passes none) never ends
// here -- only the session's own end erases it (EraseEnded).
bool IncarnationEnded(const Interpreter& interpreter) {
    const std::weak_ptr<const void>& lifetime = interpreter.config().session_lifetime;
    const std::weak_ptr<const void> unset;
    const bool set = lifetime.owner_before(unset) || unset.owner_before(lifetime);
    return set && lifetime.expired();
}

}  // namespace

std::shared_ptr<Interpreter> InterpreterStore::Find(const std::string& session_id) {
    std::lock_guard<std::mutex> lock(mu_);
    const auto it = interpreters_.find(session_id);
    // An ended incarnation's interpreter is not the resumed session's: found,
    // it was reused and then killed by the old end mid-call.
    if (it == interpreters_.end() || IncarnationEnded(*it->second)) return nullptr;
    return it->second;
}

std::vector<std::shared_ptr<Interpreter>> InterpreterStore::TakeEndedLocked() {
    std::vector<std::shared_ptr<Interpreter>> ended;
    for (auto it = interpreters_.begin(); it != interpreters_.end();) {
        if (IncarnationEnded(*it->second)) {
            ended.push_back(std::move(it->second));
            it = interpreters_.erase(it);
        } else {
            ++it;
        }
    }
    return ended;
}

void InterpreterStore::Add(const std::string& session_id, std::shared_ptr<Interpreter> interpreter) {
    std::shared_ptr<Interpreter> previous;
    std::vector<std::shared_ptr<Interpreter>> ended;
    {
        std::lock_guard<std::mutex> lock(mu_);
        const auto it = interpreters_.find(session_id);
        if (it != interpreters_.end()) {
            previous = std::move(it->second);
            interpreters_.erase(it);
        }
        ended = TakeEndedLocked();
        interpreters_[session_id] = interpreter;
    }
    // Killed OUTSIDE the store lock: HardKill reaps (blocks briefly on a
    // SIGKILL-pending pid) and takes the interpreter's own mutex -- neither
    // belongs under the registry lock.
    if (previous) previous->HardKill("replaced by a fresh interpreter");
    for (const auto& gone : ended) gone->HardKill("session ended");
}

void InterpreterStore::EraseEnded(const std::string& session_id) {
    std::shared_ptr<Interpreter> interpreter;
    {
        std::lock_guard<std::mutex> lock(mu_);
        const auto it = interpreters_.find(session_id);
        if (it == interpreters_.end() || !it->second->config().session_lifetime.expired()) return;
        interpreter = std::move(it->second);
        interpreters_.erase(it);
    }
    interpreter->HardKill("session ended");
}

bool InterpreterStore::Erase(const std::string& session_id, const char* reason) {
    std::shared_ptr<Interpreter> interpreter;
    {
        std::lock_guard<std::mutex> lock(mu_);
        const auto it = interpreters_.find(session_id);
        if (it == interpreters_.end()) return false;
        interpreter = std::move(it->second);
        interpreters_.erase(it);
    }
    interpreter->HardKill(reason);
    return true;
}

void InterpreterStore::KillAll(const char* reason) {
    std::vector<std::shared_ptr<Interpreter>> all;
    {
        std::lock_guard<std::mutex> lock(mu_);
        for (auto& [id, interpreter] : interpreters_) all.push_back(std::move(interpreter));
        interpreters_.clear();
    }
    // Outside the registry lock, as Add and Erase kill.
    for (const auto& interpreter : all) interpreter->HardKill(reason);
}

std::vector<std::shared_ptr<Interpreter>> InterpreterStore::Snapshot(
    const std::string& session_id, std::vector<std::string>* ids) const {
    std::vector<std::shared_ptr<Interpreter>> out;
    std::lock_guard<std::mutex> lock(mu_);
    for (const auto& [id, interpreter] : interpreters_) {
        if (!session_id.empty() && id != session_id) continue;
        out.push_back(interpreter);
        if (ids != nullptr) ids->push_back(id);
    }
    return out;
}

std::vector<std::string> InterpreterStore::DeclaredInProject(
    const std::filesystem::path& project_root, const std::string& except_session) const {
    // Compared canonical, as ProjectInstallMutex keys: two spellings of one
    // root share one .venv.
    const auto canonical = [](const std::filesystem::path& path) {
        std::error_code ec;
        std::filesystem::path out = std::filesystem::weakly_canonical(path, ec);
        return ec ? path.lexically_normal() : out;
    };
    const std::filesystem::path root = canonical(project_root);
    std::vector<std::string> ids;
    const auto interpreters = Snapshot({}, &ids);
    std::vector<std::string> out;
    for (std::size_t i = 0; i < interpreters.size(); ++i) {
        const auto& interpreter = interpreters[i];
        if (ids[i] == except_session || !interpreter->alive()) continue;
        if (interpreter->config().venv.empty() || canonical(interpreter->config().cwd) != root) {
            continue;
        }
        const auto declared = interpreter->Declared();
        out.insert(out.end(), declared.begin(), declared.end());
    }
    return out;
}

std::vector<InterpreterStore::Listing> InterpreterStore::List(
    const std::string& session_id) const {
    // Snapshot first, query after: the interpreter's own mutex is not taken
    // under the registry lock (the same rule Add/Erase follow for HardKill).
    std::vector<std::string> ids;
    const auto interpreters = Snapshot(session_id, &ids);
    std::vector<Listing> out;
    for (std::size_t i = 0; i < interpreters.size(); ++i) {
        const auto& interpreter = interpreters[i];
        Listing row;
        row.session_id = ids[i];
        row.pid = interpreter->pid();
        row.alive = interpreter->alive();
        row.python = interpreter->config().python_path;
        row.version = interpreter->version();
        row.declared_count = interpreter->Declared().size();
        row.venved = !interpreter->config().venv.empty();
        row.pending = interpreter->PendingRows();
        out.push_back(std::move(row));
    }
    return out;
}

}  // namespace minimal::tools_python
