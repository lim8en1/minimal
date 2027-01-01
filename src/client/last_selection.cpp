#include "minimal/client/last_selection.hpp"

#include <optional>
#include <system_error>

#include <nlohmann/json.hpp>

#include "minimal/client/config_file_io.hpp"
#include "minimal/common/logger.hpp"

namespace minimal::client {
namespace {

// nullopt: the file exists but could not be read (permissions, I/O). Never
// "empty" (config_file_io.hpp): a Record after that rewrote the file with
// only the new pick, dropping every other project's. A file that reads but
// does not parse as an object is a different case: there is nothing in it
// to keep, and the cache heals by being replaced on the next pick.
std::optional<nlohmann::json> ReadDoc(const std::filesystem::path& file) {
    std::error_code ec;
    const bool exists = std::filesystem::exists(file, ec);
    // A stat that failed is not "no file": the update would replace it.
    if (ec) return std::nullopt;
    if (!exists) return nlohmann::json::object();
    std::string text;
    if (!TryReadConfigFile(file, &text)) return std::nullopt;
    auto doc = nlohmann::json::parse(text, nullptr, /*allow_exceptions=*/false);
    if (doc.is_discarded() || !doc.is_object()) return nlohmann::json::object();
    return doc;
}

// The document a change starts from, or nullopt (warned) when the file is
// there but unreadable: the change is then not recorded rather than
// recorded over everything else.
std::optional<nlohmann::json> ReadDocForUpdate(const std::filesystem::path& file) {
    auto doc = ReadDoc(file);
    if (!doc) {
        common::DefaultLogger().warn("{} exists but could not be read -- the last pick is not "
                                     "remembered",
                                     file.string());
    }
    return doc;
}

void WriteDoc(const std::filesystem::path& file, const nlohmann::json& doc) {
    std::error_code ec;
    std::filesystem::create_directories(file.parent_path(), ec);
    // replace: a project root is the filesystem's bytes, not always UTF-8,
    // and dump would otherwise throw type_error out of a picker choice.
    const std::string serialized =
        doc.dump(2, ' ', false, nlohmann::json::error_handler_t::replace) + "\n";
    if (!WriteConfigFileAtomic(file, serialized)) {
        common::DefaultLogger().warn("could not write {} -- the last pick is not remembered",
                                     file.string());
    }
}

// The string field, or "" when absent or not a string.
std::string Field(const nlohmann::json& entry, const char* key) {
    if (!entry.is_object()) return {};
    const auto it = entry.find(key);
    return it != entry.end() && it->is_string() ? it->get<std::string>() : std::string();
}

// nullopt leaves the field; a value (an empty model included: "the
// default" is a pick of its own) sets it.
void Apply(nlohmann::json& entry, const char* key, const std::optional<std::string>& value) {
    if (!value) return;
    if (!entry.is_object()) entry = nlohmann::json::object();
    entry[key] = *value;
}

}  // namespace

LastSelectionStore::LastSelectionStore(std::filesystem::path file) : file_(std::move(file)) {}

LastSelection LastSelectionStore::For(const std::string& project_root) const {
    const auto doc = ReadDoc(file_).value_or(nlohmann::json::object());
    const nlohmann::json* project = nullptr;
    if (const auto projects = doc.find("projects");
        projects != doc.end() && projects->is_object() && !project_root.empty()) {
        if (const auto it = projects->find(project_root); it != projects->end()) project = &*it;
    }
    const nlohmann::json* global = nullptr;
    if (const auto it = doc.find("global"); it != doc.end()) global = &*it;
    // Per field: the project's own pick when it made one (an explicit ""
    // model included -- "the default" is a pick), else the global one.
    const auto pick = [&](const char* key) {
        // A field of the wrong type is no pick: the global one stands.
        if (project != nullptr && project->is_object()) {
            if (const auto it = project->find(key); it != project->end() && it->is_string()) {
                return it->get<std::string>();
            }
        }
        return global != nullptr ? Field(*global, key) : std::string();
    };
    return {pick("agent"), pick("model")};
}

void LastSelectionStore::Record(const std::string& project_root,
                                const std::optional<std::string>& agent,
                                const std::optional<std::string>& model) const {
    if (!agent && !model) return;
    const std::lock_guard<std::mutex> lock(update_mutex_);
    auto read = ReadDocForUpdate(file_);
    if (!read) return;
    auto& doc = *read;
    if (!project_root.empty()) {
        if (!doc["projects"].is_object()) doc["projects"] = nlohmann::json::object();
        auto& entry = doc["projects"][project_root];
        Apply(entry, "agent", agent);
        Apply(entry, "model", model);
    }
    Apply(doc["global"], "agent", agent);
    Apply(doc["global"], "model", model);
    WriteDoc(file_, doc);
}

void LastSelectionStore::Forget(const std::string& project_root, bool agent, bool model) const {
    if (!agent && !model) return;
    const std::lock_guard<std::mutex> lock(update_mutex_);
    auto read = ReadDocForUpdate(file_);
    if (!read) return;
    auto& doc = *read;
    // Looked up, never operator[]: that inserted null "projects"/"global"
    // members, and the file was rewritten with nothing to forget.
    const auto find = [](nlohmann::json& in, const std::string& key) -> nlohmann::json* {
        if (!in.is_object()) return nullptr;
        const auto it = in.find(key);
        return it == in.end() ? nullptr : &*it;
    };
    nlohmann::json* projects = project_root.empty() ? nullptr : find(doc, "projects");
    bool changed = false;
    for (auto* entry : {projects == nullptr ? nullptr : find(*projects, project_root),
                        find(doc, "global")}) {
        if (entry == nullptr || !entry->is_object()) continue;
        if (agent) changed |= entry->erase("agent") > 0;
        if (model) changed |= entry->erase("model") > 0;
    }
    if (changed) WriteDoc(file_, doc);
}

}  // namespace minimal::client
