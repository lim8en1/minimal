#include "minimal/mcp/mcps_config.hpp"

#include <algorithm>
#include <cctype>
#include <map>
#include <optional>
#include <unordered_set>

#include "minimal/common/json_config_loader.hpp"
#include "minimal/common/config_reader.hpp"

namespace minimal::config {

namespace {

bool HasControl(const std::string& text) {
    return std::any_of(text.begin(), text.end(),
                       [](char c) { return std::iscntrl(static_cast<unsigned char>(c)) != 0; });
}

// The entry's name when it has a usable one (diagnostics read like the other
// loaders'), else its position -- for an entry whose name is the problem. A
// name with a control byte is one: it would split or forge the diagnostic's
// line.
std::string EntryPath(const nlohmann::json& entry, std::size_t index) {
    if (entry.is_object() && entry.contains("name") && entry.at("name").is_string() &&
        !entry.at("name").get<std::string>().empty() &&
        !HasControl(entry.at("name").get<std::string>())) {
        return entry.at("name").get<std::string>();
    }
    return "#" + std::to_string(index);
}

std::unordered_map<std::string, std::string> ToUnordered(
    std::optional<std::map<std::string, std::string>> map) {
    if (!map) return {};
    return {map->begin(), map->end()};
}

McpServerEntry ParseEntry(Reader& entry) {
    McpServerEntry result;
    result.name = entry.RequireString("name");
    // Refused here, where the diagnostic names the entry by position: every
    // later message quotes the name.
    if (HasControl(result.name)) entry.Fail("name", "contains a control character");
    const std::string transport = *entry.MaybeEnum("transport", {"stdio", "http"});
    if (transport == "stdio") {
        result.transport = McpTransport::Stdio;
        result.command = entry.RequireString("command");
        result.args = entry.StringList("args", /*allow_empty_entries=*/true);
        result.env = ToUnordered(entry.MaybeStringMap("env"));
    } else {
        result.transport = McpTransport::Http;
        result.url = entry.RequireString("url");
        result.headers = ToUnordered(entry.MaybeStringMap("headers"));
    }
    result.enabled = entry.Bool("enabled", result.enabled);
    entry.Finish();
    return result;
}

}  // namespace

const McpServerEntry* McpsConfig::Find(const std::string& name) const {
    for (const auto& entry : entries) {
        if (entry.name == name) return &entry;
    }
    return nullptr;
}

McpsConfig ParseMcpsConfig(const nlohmann::json& doc) {
    if (!doc.is_array()) throw ConfigError("mcps.json: expected a top-level array");

    McpsConfig config;
    std::unordered_set<std::string> seen_names;
    for (std::size_t i = 0; i < doc.size(); ++i) {
        // A bad entry degrades to a recorded reason; the good ones survive.
        try {
            const auto& node = doc.at(i);
            if (!node.is_object()) {
                throw ConfigError("mcps.json: " + EntryPath(node, i) + ": must be an object");
            }
            // Reader's unknown-field message quotes a key verbatim: one with a
            // control byte would split or forge the line. It skips comments.
            for (const auto& [key, unused] : node.items()) {
                (void)unused;
                if (IsCommentKey(key)) continue;
                if (HasControl(key)) {
                    throw ConfigError("mcps.json: " + EntryPath(node, i) +
                                      ": has a field name with a control character");
                }
            }
            Reader reader(node, "mcps.json", EntryPath(node, i));
            if (!reader.Has("transport")) reader.Fail("transport", "is required");
            McpServerEntry entry = ParseEntry(reader);
            if (!seen_names.insert(entry.name).second) {
                reader.Fail("name", "duplicate server name '" + entry.name + "'");
            }
            config.entries.push_back(std::move(entry));
        } catch (const ConfigError& error) {
            config.errors.push_back(error.what());
        }
    }
    return config;
}

McpsConfig LoadMcpsConfig(const std::filesystem::path& path) {
    // Absence is the normal "no MCP" state, not an error.
    return LoadJsonConfig<McpsConfig>(path, "mcps.json", AbsencePolicy::kDefaultOnMissing,
                                      EmptyFilePolicy::kTreatAsMalformed, ParseMcpsConfig);
}

}  // namespace minimal::config
