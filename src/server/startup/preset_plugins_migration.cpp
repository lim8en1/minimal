#include "minimal/startup/preset_plugins_migration.hpp"

#include <algorithm>
#include <sstream>
#include <stdexcept>
#include <string_view>
#include <utility>

#include "minimal/agent/agent_preset_frontmatter.hpp"
#include "minimal/config/frontmatter.hpp"

namespace minimal::startup {
namespace {

// The bundled plugins' tools when presets moved to one plugins map (1.2):
// where a `tools:` name goes when no loaded plugin registers it.
const std::map<std::string, std::vector<std::string>>& BundledTools() {
    static const std::map<std::string, std::vector<std::string>> kTools{
        {"checklist", {"checklist_set", "checklist_update", "checklist_view"}},
        {"memory", {"memory_forget", "memory_read", "memory_save"}},
        {"node", {"report_failure", "submit_result"}},
        {"scheduler",
         {"cancel_schedule", "list_schedules", "schedule_prompt_after", "schedule_prompt_at",
          "schedule_recurring_prompt"}},
        {"signals-message", {"message_session", "search_sessions"}},
        {"skills", {"skill"}},
        {"subagents", {"spawn_subagent"}},
        {"tasks", {"wait_task", "wait_tasks"}},
        {"tool-ask", {"ask_user"}},
        {"tools-bash", {"bash"}},
        {"tools-fs", {"edit", "read", "write"}},
        {"tools-python",
         {"python_exec", "python_input", "python_interrupt", "python_output", "python_restart",
          "python_tasks"}},
        {"tools-search", {"glob", "grep", "grep_files"}},
        {"tools-web", {"web_fetch", "web_search"}},
    };
    return kTools;
}

// The old tool_config namespaces the bundled plugins claimed, where they
// differ from the plugin's name.
const std::map<std::string, std::string>& BundledNamespaces() {
    static const std::map<std::string, std::string> kNamespaces{
        {"python", "tools-python"},
    };
    return kNamespaces;
}

// The old tool_sources, with their plugin and the options key that holds
// their members now.
struct SourceHome {
    const char* plugin;
    const char* key;
};
const std::map<std::string, SourceHome>& SourceHomes() {
    static const std::map<std::string, SourceHome> kHomes{
        {"mcp", {"mcp", "servers"}},
        {"sdk", {"sdk-tools", "toolsets"}},
    };
    return kHomes;
}

const char* const kOldKeys[] = {"tools", "plugins", "tool_config", "tool_sources"};

bool IsOldKey(const std::string& key) {
    return std::find(std::begin(kOldKeys), std::end(kOldKeys), key) != std::end(kOldKeys);
}

// --- Text ------------------------------------------------------------------------

constexpr std::size_t kNoIndent = std::string::npos;
// The rendered map's layout: an entry's fields, and a rule for one tool
// under its permissions.
constexpr std::string_view kFieldIndent = "    ";
constexpr std::string_view kToolRuleIndent = "      ";

std::size_t IndentOf(const std::string& line) { return line.find_first_not_of(' '); }

bool IsBlank(const std::string& line) {
    return line.find_first_not_of(" \t") == std::string::npos;
}

bool IsCommentLine(const std::string& line) {
    const auto at = line.find_first_not_of(" \t");
    return at != std::string::npos && line[at] == '#';
}

// Where a line's trailing comment starts (npos: none): a '#' outside quotes,
// at the start or after a space.
std::size_t CommentAt(const std::string& line) {
    char quote = 0;
    for (std::size_t i = 0; i < line.size(); ++i) {
        const char c = line[i];
        if (quote != 0) {
            if (c == quote) quote = 0;
            continue;
        }
        if (c == '"' || c == '\'') {
            quote = c;
        } else if (c == '#' && (i == 0 || line[i - 1] == ' ' || line[i - 1] == '\t')) {
            return i;
        }
    }
    return std::string::npos;
}

std::string Trim(const std::string& text) {
    const auto first = text.find_first_not_of(" \t");
    if (first == std::string::npos) return {};
    const auto last = text.find_last_not_of(" \t");
    return text.substr(first, last - first + 1);
}

std::string Code(const std::string& line) {
    const auto at = CommentAt(line);
    return at == std::string::npos ? line : line.substr(0, at);
}

std::string Unquote(const std::string& text) {
    if (text.size() >= 2 && (text.front() == '"' || text.front() == '\'') &&
        text.back() == text.front()) {
        return text.substr(1, text.size() - 2);
    }
    return text;
}

std::string Spaces(std::size_t n) { return std::string(n, ' '); }

// `line` moved from under a key at column `from` to one at column `to`:
// deeper lines keep their depth below the key; a comment at or left of the
// key lands just under the new one.
std::string Reindent(const std::string& line, std::size_t from, std::size_t to) {
    if (IsBlank(line)) return {};
    const std::size_t indent = IndentOf(line);
    const std::size_t depth = indent > from ? indent - from : 2;
    return Spaces(to + depth) + line.substr(indent);
}

// One old list item or map entry, as written: what follows its name on its
// own line (the value, or nothing, and a comment), the lines below it, and
// the column its name starts at.
struct TextPiece {
    std::string rest;
    std::vector<std::string> lines;
    std::size_t key_col = 0;
};

// A value to write: the old text when it can be moved as is, else the node.
struct Piece {
    YAML::Node value;
    std::optional<TextPiece> text;
};

struct Item {
    std::string name;
    YAML::Node value;
    std::vector<std::string> leading;  // comment lines above it
    std::optional<TextPiece> text;
};

// One top-level key of the frontmatter, with the comment and blank lines
// above it and every line of its value.
struct Block {
    std::string key;
    std::vector<std::string> leading;
    std::vector<std::string> lines;  // the key's own line first
};

bool IsTopLevelKeyLine(const std::string& line) {
    if (line.empty() || line[0] == ' ' || line[0] == '\t' || line[0] == '#' || line[0] == '-') {
        return false;
    }
    return Code(line).find(':') != std::string::npos;
}

// nullopt: a layout this edit does not read (a line above the first key
// that is neither a comment nor blank).
std::optional<std::vector<Block>> SplitBlocks(const std::vector<std::string>& lines,
                                              std::vector<std::string>& epilogue) {
    std::vector<Block> blocks;
    std::vector<std::string> pending;
    for (const auto& line : lines) {
        if (IsTopLevelKeyLine(line)) {
            Block block;
            block.key = Unquote(Trim(Code(line).substr(0, Code(line).find(':'))));
            block.leading = std::move(pending);
            pending.clear();
            block.lines.push_back(line);
            blocks.push_back(std::move(block));
            continue;
        }
        if (IsBlank(line) || (IsCommentLine(line) && IndentOf(line) == 0)) {
            pending.push_back(line);
            continue;
        }
        if (blocks.empty()) return std::nullopt;
        auto& into = blocks.back().lines;
        into.insert(into.end(), pending.begin(), pending.end());
        pending.clear();
        into.push_back(line);
    }
    epilogue = std::move(pending);
    return blocks;
}

// Where the comments right above a key start: after the last blank line of
// the lines above it. Those before it are about something else (a commented
// out key, a section heading) and stay where they are.
std::size_t AttachedFrom(const std::vector<std::string>& leading) {
    for (std::size_t i = leading.size(); i > 0; --i) {
        if (IsBlank(leading[i - 1])) return i;
    }
    return 0;
}

std::vector<std::string> CommentsOnly(const std::vector<std::string>& lines) {
    std::vector<std::string> out;
    for (const auto& line : lines) {
        if (IsCommentLine(line)) out.push_back(Trim(line));
    }
    return out;
}

// The items of a block-form list (`- x`, `- x: ...`) or map (`x: ...`) under
// an old key, from its text; nullopt where the text is not one this edit
// reads, or does not match `node` item for item.
std::optional<std::vector<Item>> BlockItems(const Block& block, const YAML::Node& node,
                                            bool list) {
    std::vector<Item> items;
    std::vector<std::string> pending;
    std::size_t column = kNoIndent;
    for (std::size_t i = 1; i < block.lines.size(); ++i) {
        const std::string& line = block.lines[i];
        if (IsBlank(line)) {
            if (items.empty()) continue;
            pending.push_back(line);
            continue;
        }
        const std::size_t indent = IndentOf(line);
        if (IsCommentLine(line)) {
            if (column == kNoIndent || indent <= column) {
                pending.push_back(line);
            } else {
                if (items.empty() || !items.back().text) return std::nullopt;
                auto& into = items.back().text->lines;
                into.insert(into.end(), pending.begin(), pending.end());
                pending.clear();
                into.push_back(line);
            }
            continue;
        }
        if (column == kNoIndent) column = indent;
        if (indent < column) return std::nullopt;
        if (indent > column) {
            if (items.empty() || !items.back().text) return std::nullopt;
            auto& into = items.back().text->lines;
            into.insert(into.end(), pending.begin(), pending.end());
            pending.clear();
            into.push_back(line);
            continue;
        }
        // A new item at the list's (or map's) column.
        Item item;
        for (const auto& comment : pending) {
            if (IsCommentLine(comment)) item.leading.push_back(Trim(comment));
        }
        pending.clear();
        std::size_t key_col = column;
        if (list) {
            const std::string code = Trim(Code(line));
            if (code != "-" && code.rfind("- ", 0) != 0) return std::nullopt;
            const auto after = line.find_first_not_of(' ', column + 1);
            if (after == std::string::npos) return std::nullopt;
            key_col = after;
        }
        const std::string content = line.substr(key_col);
        const std::string code = Code(content);
        const std::string trimmed = Trim(code);
        if (trimmed.empty() || trimmed.front() == '{' || trimmed.front() == '[') return std::nullopt;
        const auto colon = code.find(':');
        const bool keyed = colon != std::string::npos &&
                           (colon + 1 == code.size() || code[colon + 1] == ' ');
        TextPiece text;
        text.key_col = key_col;
        if (keyed) {
            item.name = Unquote(Trim(code.substr(0, colon)));
            text.rest = content.substr(colon + 1);
        } else {
            if (!list) return std::nullopt;
            item.name = Unquote(trimmed);
            if (const auto at = CommentAt(content); at != std::string::npos) {
                item.leading.push_back(Trim(content.substr(at)));
            }
        }
        item.text = std::move(text);
        items.push_back(std::move(item));
    }
    // Comments after the last item (a commented-out entry) go with it.
    if (!items.empty()) {
        for (const auto& comment : pending) {
            if (IsCommentLine(comment)) items.back().leading.push_back(Trim(comment));
        }
    }
    // Match the parsed value, item for item.
    if (list) {
        if (!node.IsSequence() || node.size() != items.size()) return std::nullopt;
        for (std::size_t i = 0; i < items.size(); ++i) {
            const YAML::Node entry = node[i];
            if (entry.IsScalar()) {
                if (entry.as<std::string>() != items[i].name) return std::nullopt;
                items[i].value = YAML::Node();
            } else if (entry.IsMap() && entry.size() == 1) {
                if (entry.begin()->first.as<std::string>() != items[i].name) return std::nullopt;
                items[i].value = entry.begin()->second;
            } else {
                return std::nullopt;
            }
        }
    } else {
        if (!node.IsMap() || node.size() != items.size()) return std::nullopt;
        std::size_t i = 0;
        for (const auto& entry : node) {
            if (entry.first.as<std::string>() != items[i].name) return std::nullopt;
            items[i].value = entry.second;
            ++i;
        }
    }
    return items;
}

// The items of an old key from its parsed value alone (no text to move).
std::vector<Item> NodeItems(const YAML::Node& node, bool list, const std::string& key) {
    std::vector<Item> items;
    if (!node || node.IsNull()) return items;
    if (list) {
        if (!node.IsSequence()) throw std::runtime_error(key + " is not a list");
        for (const auto& entry : node) {
            Item item;
            if (entry.IsScalar()) {
                item.name = entry.as<std::string>();
            } else if (entry.IsMap() && entry.size() == 1) {
                item.name = entry.begin()->first.as<std::string>();
                item.value = entry.begin()->second;
            } else {
                throw std::runtime_error(key + " has an entry that is neither a name nor "
                                         "{name: permissions}");
            }
            items.push_back(std::move(item));
        }
    } else {
        if (!node.IsMap()) throw std::runtime_error(key + " is not a map");
        for (const auto& entry : node) {
            items.push_back(Item{entry.first.as<std::string>(), entry.second, {}, std::nullopt});
        }
    }
    return items;
}

std::string Flow(const YAML::Node& node) {
    YAML::Emitter emitter;
    emitter.SetMapFormat(YAML::Flow);
    emitter.SetSeqFormat(YAML::Flow);
    emitter << node;
    return emitter.c_str();
}

// --- subagents' allowed ---------------------------------------------------------

constexpr const char* kSubagentsPlugin = "subagents";

// subagents' `allowed` (1.2's tool_config.subagents.allowed, then its
// options.allowed) as its permissions, which grant now: the list form
// (those presets start without asking, every other is denied; "*" in it:
// any) when the entry has no permissions, else merged into them so each
// target keeps what it got -- a listed one its own rule or the slice's
// default (allow where neither is set), an unlisted one deny. [] is `deny`.
// Notes what changes: a preset's rule now beats the operator's
// plugins.d/subagents.json on the targets it names.
YAML::Node AllowedAsPermissions(const YAML::Node& allowed, const YAML::Node& slice,
                                const std::string& file, std::vector<std::string>& notes) {
    if (!allowed.IsSequence()) {
        throw std::runtime_error("subagents allowed must be a list of preset names");
    }
    std::vector<std::string> names;
    bool any = false;
    for (const auto& item : allowed) {
        if (!item.IsScalar() || item.as<std::string>().empty()) {
            throw std::runtime_error("subagents allowed has an entry that is not a preset name");
        }
        const std::string name = item.as<std::string>();
        if (name == "*") {
            any = true;
        } else if (std::find(names.begin(), names.end(), name) == names.end()) {
            names.push_back(name);
        }
    }
    notes.push_back(file + ": subagents' allowed list is its permissions now: a preset it "
                           "names starts without asking even where plugins.d/subagents.json "
                           "asks or denies (the preset's rule wins)" +
                    std::string(any ? ", and \"*\" starts every other preset the operator's "
                                      "rules do not decide without asking"
                                    : ", and every other is denied"));
    if (names.empty() && !any) return YAML::Node("deny");
    if (!slice || slice.IsNull()) {
        YAML::Node list(YAML::NodeType::Sequence);
        if (any) list.push_back("*");
        for (const auto& name : names) list.push_back(name);
        return list;
    }
    YAML::Node merged(YAML::NodeType::Map);
    if (slice.IsScalar()) {
        merged["default"] = slice.as<std::string>();
    } else if (slice.IsMap()) {
        merged = YAML::Clone(slice);
    } else {
        throw std::runtime_error("subagents has a permissions list and an allowed list -- "
                                 "merge them by hand");
    }
    // Through a const view: a non-const lookup grows the map.
    const YAML::Node& view = merged;
    const std::string listed = view["default"] ? view["default"].as<std::string>() : "allow";
    YAML::Node targets = view["targets"] ? YAML::Clone(view["targets"])
                                         : YAML::Node(YAML::NodeType::Map);
    if (!targets.IsMap()) throw std::runtime_error("subagents permissions.targets must be a map");
    if (!any) {
        // A rule for a target the list left out never applied: it was denied.
        YAML::Node kept(YAML::NodeType::Map);
        for (const auto& target : targets) {
            const std::string key = target.first.as<std::string>();
            if (std::find(names.begin(), names.end(), key) != names.end()) {
                kept[key] = target.second;
            } else {
                notes.push_back(file + ": subagents permissions.targets." + key +
                                " was dropped: allowed did not list it, so it was denied");
            }
        }
        targets = kept;
    }
    for (const auto& name : names) {
        const YAML::Node& targets_view = targets;
        if (!targets_view[name]) targets[name] = listed;
    }
    merged["default"] = any ? listed : std::string("deny");
    if (targets.size() != 0) {
        merged["targets"] = targets;
    } else {
        merged.remove("targets");
    }
    return merged;
}

// --- The new entries -------------------------------------------------------------

struct Entry {
    std::string plugin;
    std::vector<std::string> leading;  // comment lines, trimmed
    bool whole = false;                // listed in plugins:, every tool
    bool sourced = false;              // a tool source's plugin: no static tools
    std::vector<std::string> tools;
    std::optional<Piece> slice;
    std::vector<std::pair<std::string, Piece>> tool_slices;
    std::optional<Piece> options;
    // subagents' old `allowed`, which becomes its permissions once every
    // block is read (its slice may come later in the file).
    std::optional<Piece> allowed;
};

class Entries {
public:
    Entry& Of(const std::string& plugin) {
        for (auto& entry : entries_) {
            if (entry.plugin == plugin) return entry;
        }
        entries_.push_back(
            Entry{plugin, {}, false, false, {}, std::nullopt, {}, std::nullopt, std::nullopt});
        return entries_.back();
    }
    std::vector<Entry>& all() { return entries_; }

private:
    std::vector<Entry> entries_;
};

bool HasComment(const std::optional<TextPiece>& text) {
    if (!text) return false;
    if (CommentAt(text->rest) != std::string::npos) return true;
    return std::any_of(text->lines.begin(), text->lines.end(),
                       [](const std::string& line) { return CommentAt(line) != std::string::npos; });
}

// What the old blocks say, as entries. `carried` is false when a comment
// could not be carried (reported once by the caller).
Entries BuildEntries(const std::vector<std::pair<std::string, std::vector<Item>>>& blocks,
                     const std::vector<std::vector<std::string>>& block_leading,
                     const PresetPluginOwners& owners, const std::string& file,
                     std::vector<std::string>& notes, bool& lost_comments) {
    Entries entries;
    for (std::size_t b = 0; b < blocks.size(); ++b) {
        const auto& [key, items] = blocks[b];
        std::vector<std::string> leading = block_leading[b];
        // The block's own comments go above the first entry it feeds.
        const auto lead = [&leading](Entry& entry, const std::vector<std::string>& own) {
            entry.leading.insert(entry.leading.end(), leading.begin(), leading.end());
            leading.clear();
            entry.leading.insert(entry.leading.end(), own.begin(), own.end());
        };
        for (const auto& item : items) {
            // An item left out takes its comments with it: said once, below.
            const auto dropped = [&] {
                if (!item.leading.empty() || HasComment(item.text)) lost_comments = true;
            };
            if (key == "tools") {
                if (item.name == "*") {
                    dropped();
                    for (const auto& plugin : owners.ToolPlugins()) entries.Of(plugin).whole = true;
                    notes.push_back(file + ": tools: [\"*\"] became an entry for every plugin "
                                           "that registers tools, each offering all of them -- "
                                           "list only the plugins the agent needs");
                    if (!item.value.IsNull()) {
                        notes.push_back(file + ": the permissions on tools: \"*\" were not "
                                               "carried over -- give them to each plugin's "
                                               "entry by hand");
                    }
                    continue;
                }
                std::string tool = item.name;
                std::vector<std::string> found = owners.OwnersOf(tool);
                if (const auto dot = tool.find('.'); found.empty() && dot != std::string::npos) {
                    // A contested name, qualified by its plugin.
                    const std::string plugin = tool.substr(0, dot);
                    const std::string bare = tool.substr(dot + 1);
                    const auto of_bare = owners.OwnersOf(bare);
                    if (std::find(of_bare.begin(), of_bare.end(), plugin) != of_bare.end()) {
                        found = {plugin};
                        tool = bare;
                    }
                }
                if (found.empty()) {
                    notes.push_back(file + ": tools: '" + item.name +
                                    "' is registered by no loaded or bundled plugin, so it was "
                                    "left out -- list it under its plugin's entry by hand");
                    dropped();
                    continue;
                }
                if (found.size() > 1) {
                    std::string list;
                    for (const auto& plugin : found) list += (list.empty() ? "" : ", ") + plugin;
                    notes.push_back(file + ": tools: '" + tool + "' is registered by " + list +
                                    "; it went to " + found.front() + "'s entry -- move it if "
                                    "the preset meant another");
                }
                Entry& entry = entries.Of(found.front());
                lead(entry, item.leading);
                if (std::find(entry.tools.begin(), entry.tools.end(), tool) == entry.tools.end()) {
                    entry.tools.push_back(tool);
                }
                if (item.value.IsNull()) {
                    // A bare name's own text is at most a comment after it.
                    if (HasComment(item.text)) lost_comments = true;
                } else {
                    const bool twice = std::any_of(
                        entry.tool_slices.begin(), entry.tool_slices.end(),
                        [&](const auto& slice) { return slice.first == tool; });
                    if (twice) {
                        throw std::runtime_error("tools: lists '" + tool +
                                                 "' twice with permissions");
                    }
                    entry.tool_slices.emplace_back(tool, Piece{item.value, item.text});
                }
            } else if (key == "plugins") {
                Entry& entry = entries.Of(item.name);
                lead(entry, item.leading);
                entry.whole = true;
                if (!item.value.IsNull()) {
                    if (entry.slice) {
                        throw std::runtime_error("plugins lists '" + item.name +
                                                 "' twice with permissions");
                    }
                    entry.slice = Piece{item.value, item.text};
                }
            } else if (key == "tool_config") {
                std::string plugin = item.name;
                if (const auto owner = owners.OwnerOfNamespace(item.name)) {
                    plugin = *owner;
                } else {
                    notes.push_back(file + ": tool_config." + item.name +
                                    " is read by no loaded or bundled plugin; it became the "
                                    "options of a '" + item.name + "' entry -- rename the entry "
                                    "for the plugin that reads it");
                }
                Entry& entry = entries.Of(plugin);
                lead(entry, item.leading);
                if (entry.options || entry.allowed) {
                    throw std::runtime_error("tool_config gives " + plugin + " options twice");
                }
                if (plugin == kSubagentsPlugin) {
                    // Its one option, `allowed`, grants: it is the plugin's
                    // permissions now.
                    const YAML::Node& value = item.value;
                    if (!value.IsNull() && !value.IsMap()) {
                        throw std::runtime_error("tool_config.subagents must be a map");
                    }
                    for (const auto& field : value) {
                        if (field.first.as<std::string>() != "allowed") {
                            throw std::runtime_error("tool_config.subagents: unknown key '" +
                                                     field.first.as<std::string>() +
                                                     "' (want allowed)");
                        }
                    }
                    if (value["allowed"]) {
                        entry.allowed = Piece{value["allowed"], std::nullopt};
                        if (HasComment(item.text)) lost_comments = true;
                    }
                    continue;
                }
                entry.options = Piece{item.value, item.text};
            } else if (key == "tool_sources") {
                const auto home = SourceHomes().find(item.name);
                if (home == SourceHomes().end()) {
                    notes.push_back(file + ": tool_sources." + item.name +
                                    " was left out: its members are named in the options of "
                                    "the plugin that provides the source, in that plugin's own "
                                    "words -- add them there by hand");
                    dropped();
                    continue;
                }
                if (!item.value.IsNull() && !item.value.IsSequence()) {
                    throw std::runtime_error("tool_sources." + item.name +
                                             " must be a list of members");
                }
                if (item.value.IsNull() || item.value.size() == 0) {
                    dropped();
                    continue;
                }
                Entry& entry = entries.Of(home->second.plugin);
                lead(entry, item.leading);
                entry.sourced = true;
                YAML::Node options = entry.options ? YAML::Clone(entry.options->value)
                                                   : YAML::Node(YAML::NodeType::Map);
                if (!options.IsMap()) {
                    throw std::runtime_error(std::string(home->second.plugin) + "'s options must be a map");
                }
                // Through a const view: a non-const lookup grows the map.
                if (const YAML::Node& view = options; view[home->second.key]) {
                    throw std::runtime_error("tool_sources." + item.name + " and tool_config "
                                             "both give " + home->second.plugin + " " +
                                             home->second.key);
                }
                options[home->second.key] = item.value;
                if (entry.options && HasComment(entry.options->text)) lost_comments = true;
                entry.options = Piece{options, std::nullopt};
                if (HasComment(item.text)) lost_comments = true;
            }
        }
        // A block that fed no entry (tool_sources: {}) keeps no comment.
        if (!leading.empty()) lost_comments = true;
    }
    // subagents' `allowed` joins its permissions.
    for (auto& entry : entries.all()) {
        if (!entry.allowed) continue;
        if (!entry.tool_slices.empty()) {
            throw std::runtime_error("tools: spawn_subagent has permissions beside "
                                     "tool_config.subagents.allowed -- merge them by hand");
        }
        if (entry.slice && HasComment(entry.slice->text)) lost_comments = true;
        entry.slice = Piece{AllowedAsPermissions(entry.allowed->value,
                                                 entry.slice ? entry.slice->value : YAML::Node(),
                                                 file, notes),
                            std::nullopt};
        entry.allowed.reset();
    }
    // A tool slice joins its plugin's permissions.
    for (auto& entry : entries.all()) {
        if (entry.tool_slices.empty() || !entry.slice) continue;
        YAML::Node merged;
        const YAML::Node& slice = entry.slice->value;
        if (slice.IsScalar()) {
            merged["default"] = slice;
        } else if (slice.IsMap()) {
            merged = YAML::Clone(slice);
        } else {
            throw std::runtime_error("plugins: the " + entry.plugin + " entry must be a mode or "
                                     "a map, so its tools' permissions cannot join it");
        }
        for (const auto& [tool, piece] : entry.tool_slices) {
            // Through a const view: a non-const lookup grows the map.
            const YAML::Node& view = merged;
            if (view[tool]) {
                throw std::runtime_error("tools: '" + tool + "' has permissions on both its "
                                         "tools: entry and its plugins: " + entry.plugin +
                                         " entry");
            }
            merged[tool] = piece.value;
            if (HasComment(piece.text)) lost_comments = true;
        }
        if (HasComment(entry.slice->text)) lost_comments = true;
        entry.slice = Piece{merged, std::nullopt};
        entry.tool_slices.clear();
    }
    return entries;
}

bool TakesEnabledTools(const Entry& entry) {
    if (entry.whole) return false;
    return !(entry.sourced && entry.tools.empty());
}

void RenderPiece(std::vector<std::string>& out, std::size_t column, const std::string& key,
                 const Piece& piece) {
    if (piece.text && (!IsBlank(piece.text->rest) || !piece.text->lines.empty())) {
        out.push_back(Spaces(column) + key + ":" + piece.text->rest);
        std::vector<std::string> lines = piece.text->lines;
        while (!lines.empty() && IsBlank(lines.back())) lines.pop_back();
        for (const auto& line : lines) out.push_back(Reindent(line, piece.text->key_col, column));
        return;
    }
    out.push_back(Spaces(column) + key + ": " + Flow(piece.value));
}

std::vector<std::string> RenderEntries(std::vector<Entry>& entries) {
    std::vector<std::string> out{"plugins:"};
    for (const auto& entry : entries) {
        for (const auto& comment : entry.leading) out.push_back("  " + comment);
        const bool enabled = TakesEnabledTools(entry);
        const bool permissions = entry.slice || !entry.tool_slices.empty();
        if (!enabled && !permissions && !entry.options) {
            out.push_back("  " + entry.plugin + ": {}");
            continue;
        }
        out.push_back("  " + entry.plugin + ":");
        if (enabled) {
            YAML::Node list(YAML::NodeType::Sequence);
            for (const auto& tool : entry.tools) list.push_back(tool);
            out.push_back("    enabled_tools: " + Flow(list));
        }
        if (entry.slice) {
            RenderPiece(out, kFieldIndent.size(), "permissions", *entry.slice);
        } else if (!entry.tool_slices.empty()) {
            out.push_back("    permissions:");
            for (const auto& [tool, piece] : entry.tool_slices) {
                RenderPiece(out, kToolRuleIndent.size(), tool, piece);
            }
        }
        if (entry.options) RenderPiece(out, kFieldIndent.size(), "options", *entry.options);
    }
    return out;
}

YAML::Node EntriesNode(const std::vector<Entry>& entries) {
    YAML::Node map(YAML::NodeType::Map);
    for (const auto& entry : entries) {
        YAML::Node body(YAML::NodeType::Map);
        if (TakesEnabledTools(entry)) {
            YAML::Node list(YAML::NodeType::Sequence);
            for (const auto& tool : entry.tools) list.push_back(tool);
            body["enabled_tools"] = list;
        }
        if (entry.slice) {
            body["permissions"] = entry.slice->value;
        } else if (!entry.tool_slices.empty()) {
            YAML::Node permissions(YAML::NodeType::Map);
            for (const auto& [tool, piece] : entry.tool_slices) permissions[tool] = piece.value;
            body["permissions"] = permissions;
        }
        if (entry.options) body["options"] = entry.options->value;
        map[entry.plugin] = body;
    }
    return map;
}

// The file split into frontmatter lines and the rest, with \n line ends.
struct SplitFile {
    std::vector<std::string> lines;
    std::string rest;  // from the closing "---" on
    bool crlf = false;
};

std::optional<SplitFile> Split(const std::string& original) {
    SplitFile split;
    split.crlf = original.find("\r\n") != std::string::npos;
    std::string text;
    text.reserve(original.size());
    for (std::size_t i = 0; i < original.size(); ++i) {
        if (original[i] == '\r' && i + 1 < original.size() && original[i + 1] == '\n') continue;
        text += original[i];
    }
    if (text.rfind("---\n", 0) != 0) return std::nullopt;
    const auto close = text.find("\n---", 3);
    if (close == std::string::npos) return std::nullopt;
    std::istringstream in(text.substr(4, close - 3));
    for (std::string line; std::getline(in, line);) split.lines.push_back(line);
    split.rest = text.substr(close + 1);
    return split;
}

std::string Join(const std::vector<std::string>& lines, const std::string& rest, bool crlf) {
    std::string out = "---\n";
    for (const auto& line : lines) out += line + "\n";
    out += rest;
    if (!crlf) return out;
    std::string restored;
    restored.reserve(out.size() + static_cast<std::size_t>(std::count(out.begin(), out.end(), '\n')));
    for (const char c : out) {
        if (c == '\n') restored += '\r';
        restored += c;
    }
    return restored;
}

bool Loads(const std::string& text) {
    try {
        (void)agent::ParseAgentPresetFrontmatter(config::parse_frontmatter_markdown(text));
        return true;
    } catch (const std::exception&) {
        return false;
    }
}

}  // namespace

PresetPluginOwners::PresetPluginOwners(std::map<std::string, std::vector<std::string>> loaded)
    : loaded_(std::move(loaded)) {}

std::vector<std::string> PresetPluginOwners::OwnersOf(const std::string& tool) const {
    const auto find = [&tool](const std::map<std::string, std::vector<std::string>>& table) {
        std::vector<std::string> out;
        for (const auto& [plugin, tools] : table) {
            if (std::find(tools.begin(), tools.end(), tool) != tools.end()) out.push_back(plugin);
        }
        return out;
    };
    auto found = find(loaded_);
    return found.empty() ? find(BundledTools()) : found;
}

std::optional<std::string> PresetPluginOwners::OwnerOfNamespace(const std::string& ns) const {
    if (const auto it = BundledNamespaces().find(ns); it != BundledNamespaces().end()) {
        return it->second;
    }
    // The bundled plugins' own namespaces are their names, and a loaded
    // plugin's name is the only other home a namespace can be known to have.
    if (loaded_.count(ns) != 0 || BundledTools().count(ns) != 0) return ns;
    return std::nullopt;
}

std::vector<std::string> PresetPluginOwners::ToolPlugins() const {
    std::vector<std::string> out;
    for (const auto& [plugin, tools] : loaded_.empty() ? BundledTools() : loaded_) {
        if (!tools.empty()) out.push_back(plugin);
    }
    return out;
}

bool HasPresetPluginsEraKey(const YAML::Node& frontmatter) {
    if (!frontmatter || !frontmatter.IsMap()) return false;
    if (frontmatter["tools"] || frontmatter["tool_config"] || frontmatter["tool_sources"]) {
        return true;
    }
    const YAML::Node plugins = frontmatter["plugins"];
    return plugins && plugins.IsSequence();
}

std::optional<std::string> MigratePresetPluginsText(const std::string& text,
                                                    const std::string& file,
                                                    const PresetPluginOwners& owners,
                                                    std::vector<std::string>& notes) {
    const auto parsed = config::parse_frontmatter_markdown(text);
    const YAML::Node& node = parsed.frontmatter;
    if (!HasPresetPluginsEraKey(node)) return std::nullopt;
    if (node["plugins"] && node["plugins"].IsMap()) {
        throw std::runtime_error("plugins: is already a map beside the old tools:/tool_config:/"
                                 "tool_sources: keys -- move those into it by hand");
    }

    std::vector<std::string> own_notes;
    bool lost_comments = false;

    // The text path: each old block read from its own lines.
    std::optional<std::string> migrated;
    if (auto split = Split(text)) {
        std::vector<std::string> epilogue;
        if (auto blocks = SplitBlocks(split->lines, epilogue)) {
            std::vector<std::pair<std::string, std::vector<Item>>> old;
            std::vector<std::vector<std::string>> old_leading;
            std::size_t found = 0;
            for (const auto& block : *blocks) {
                if (!IsOldKey(block.key)) continue;
                ++found;
                const bool list = block.key == "tools" || block.key == "plugins";
                const YAML::Node value = node[block.key];
                // The first old key's comments stay above the new map; a later
                // one's go to the first entry it feeds.
                const bool first = old.empty();
                std::vector<std::string> leading;
                if (!first) {
                    leading = CommentsOnly(std::vector<std::string>(
                        block.leading.begin() +
                            static_cast<std::ptrdiff_t>(AttachedFrom(block.leading)),
                        block.leading.end()));
                }
                const std::string& key_line = block.lines.front();
                const std::string after_key = key_line.substr(key_line.find(':') + 1);
                std::optional<std::vector<Item>> items;
                if (Trim(Code(after_key)).empty()) {
                    // Block form; the key's own comment goes with the rest.
                    if (const auto at = CommentAt(after_key); at != std::string::npos) {
                        leading.push_back(Trim(after_key.substr(at)));
                    }
                    items = BlockItems(block, value, list);
                }
                if (!items) {
                    // Flow form, or a layout not read here: from the node.
                    items = NodeItems(value, list, block.key);
                    for (const auto& line : block.lines) {
                        if (CommentAt(line) != std::string::npos) lost_comments = true;
                    }
                }
                old.emplace_back(block.key, std::move(*items));
                old_leading.push_back(std::move(leading));
            }
            // Every old key the node holds must be one read here.
            std::size_t held = 0;
            for (const char* key : kOldKeys) {
                if (node[key]) ++held;
            }
            if (found == held) {
                Entries entries =
                    BuildEntries(old, old_leading, owners, file, own_notes, lost_comments);
                std::vector<std::string> out;
                bool placed = false;
                for (const auto& block : *blocks) {
                    if (IsOldKey(block.key)) {
                        if (!placed) {
                            out.insert(out.end(), block.leading.begin(), block.leading.end());
                            const auto rendered = RenderEntries(entries.all());
                            out.insert(out.end(), rendered.begin(), rendered.end());
                            placed = true;
                        } else {
                            // What stays: the comments not right above it.
                            out.insert(out.end(), block.leading.begin(),
                                       block.leading.begin() + static_cast<std::ptrdiff_t>(
                                                                   AttachedFrom(block.leading)));
                        }
                        continue;
                    }
                    out.insert(out.end(), block.leading.begin(), block.leading.end());
                    out.insert(out.end(), block.lines.begin(), block.lines.end());
                }
                out.insert(out.end(), epilogue.begin(), epilogue.end());
                std::string candidate = Join(out, split->rest, split->crlf);
                if (Loads(candidate)) migrated = std::move(candidate);
            }
        }
    }

    // Else the node, emitted whole: the old keys' place taken by the map.
    if (!migrated) {
        own_notes.clear();
        lost_comments = false;
        std::vector<std::pair<std::string, std::vector<Item>>> old;
        std::vector<std::vector<std::string>> old_leading;
        for (const auto& entry : node) {
            const std::string key = entry.first.as<std::string>();
            if (!IsOldKey(key)) continue;
            old.emplace_back(key, NodeItems(entry.second, key == "tools" || key == "plugins", key));
            old_leading.emplace_back();
        }
        Entries entries = BuildEntries(old, old_leading, owners, file, own_notes, lost_comments);
        YAML::Node rebuilt(YAML::NodeType::Map);
        bool placed = false;
        for (const auto& entry : node) {
            const std::string key = entry.first.as<std::string>();
            if (IsOldKey(key)) {
                if (!placed) rebuilt["plugins"] = EntriesNode(entries.all());
                placed = true;
                continue;
            }
            rebuilt[entry.first] = entry.second;
        }
        YAML::Emitter emitter;
        emitter << rebuilt;
        std::string candidate = "---\n" + std::string(emitter.c_str()) + "\n---\n" + parsed.body;
        // The result must load, or the file stays as it was.
        (void)agent::ParseAgentPresetFrontmatter(config::parse_frontmatter_markdown(candidate));
        const auto close = text.find("\n---", 3);
        const std::string head = close == std::string::npos ? text : text.substr(0, close);
        if (head.find("\n#") != std::string::npos || head.find(" #") != std::string::npos) {
            lost_comments = true;
        }
        migrated = std::move(candidate);
    }

    notes.push_back(file + ": tools:, a plugins: list, tool_config: and tool_sources: are one "
                           "plugins: map now, an entry per plugin");
    notes.insert(notes.end(), own_notes.begin(), own_notes.end());
    if (lost_comments) {
        notes.push_back(file + ": some comments in its tools:/plugins:/tool_config:/"
                               "tool_sources: could not be carried over (see the backup)");
    }
    return migrated;
}

namespace {

// Whether the subagents entry holds the interim options.allowed. (A
// default-constructed YAML::Node is a defined null, so "none" is a bool here,
// not an empty node.)
bool HasInterimAllowed(const YAML::Node& frontmatter) {
    if (!frontmatter || !frontmatter.IsMap()) return false;
    const YAML::Node plugins = frontmatter["plugins"];
    if (!plugins || !plugins.IsMap()) return false;
    const YAML::Node entry = plugins[kSubagentsPlugin];
    if (!entry || !entry.IsMap()) return false;
    const YAML::Node options = entry["options"];
    if (!options || !options.IsMap()) return false;
    return static_cast<bool>(options["allowed"]);
}

// The subagents entry with `allowed` moved from its options to its
// permissions: enabled_tools, permissions, then what options remain.
YAML::Node ConvertedSubagentsEntry(const YAML::Node& entry, const std::string& file,
                                   std::vector<std::string>& notes) {
    const YAML::Node options = entry["options"];
    YAML::Node rest(YAML::NodeType::Map);
    for (const auto& field : options) {
        if (field.first.as<std::string>() != "allowed") rest[field.first] = field.second;
    }
    YAML::Node out(YAML::NodeType::Map);
    if (entry["enabled_tools"]) out["enabled_tools"] = entry["enabled_tools"];
    out["permissions"] = AllowedAsPermissions(options["allowed"], entry["permissions"], file, notes);
    if (rest.size() != 0) {
        // Kept, as the user's: but the plugin reads no options, so the preset
        // will not resolve until they go.
        out["options"] = rest;
        notes.push_back(file + ": subagents options other than allowed were kept, but the "
                               "plugin reads none: remove them, or the preset will not load");
    }
    for (const auto& field : entry) {
        const std::string key = field.first.as<std::string>();
        if (key != "enabled_tools" && key != "permissions" && key != "options") {
            out[field.first] = field.second;
        }
    }
    return out;
}

// The subagents entry's lines in the plugins block replaced by the new
// entry, its comments kept above it; nullopt where the layout is not one
// this edit reads (a flow plugins map, no block entry).
std::optional<std::string> ReplaceSubagentsEntryText(const std::string& text,
                                                     const YAML::Node& converted) {
    auto split = Split(text);
    if (!split) return std::nullopt;
    std::vector<std::string> epilogue;
    auto blocks = SplitBlocks(split->lines, epilogue);
    if (!blocks) return std::nullopt;
    const auto plugins = std::find_if(blocks->begin(), blocks->end(),
                                      [](const Block& block) { return block.key == "plugins"; });
    if (plugins == blocks->end()) return std::nullopt;
    const std::string& key_line = plugins->lines.front();
    if (!Trim(Code(key_line.substr(key_line.find(':') + 1))).empty()) return std::nullopt;
    auto& lines = plugins->lines;
    // The entries' column: the first line of code under the key.
    std::size_t column = kNoIndent;
    for (std::size_t i = 1; i < lines.size(); ++i) {
        if (!IsBlank(lines[i]) && !IsCommentLine(lines[i])) {
            column = IndentOf(lines[i]);
            break;
        }
    }
    if (column == kNoIndent || column == 0) return std::nullopt;
    std::size_t first = 0;
    for (std::size_t i = 1; i < lines.size(); ++i) {
        if (IsBlank(lines[i]) || IsCommentLine(lines[i]) || IndentOf(lines[i]) != column) continue;
        const std::string code = Code(lines[i]);
        const auto colon = code.find(':');
        if (colon != std::string::npos && Unquote(Trim(code.substr(0, colon))) == kSubagentsPlugin) {
            first = i;
            break;
        }
    }
    if (first == 0) return std::nullopt;
    std::size_t last = first + 1;  // one past the entry's last line of its own
    for (std::size_t i = first + 1; i < lines.size(); ++i) {
        if (IsBlank(lines[i])) continue;
        if (IndentOf(lines[i]) <= column) break;
        last = i + 1;
    }
    // Every comment the entry held, moved above it.
    std::vector<std::string> out;
    for (std::size_t i = first; i < last; ++i) {
        if (IsBlank(lines[i])) continue;
        if (IsCommentLine(lines[i])) {
            out.push_back(Spaces(column) + Trim(lines[i]));
        } else if (const auto at = CommentAt(lines[i]); at != std::string::npos) {
            out.push_back(Spaces(column) + Trim(lines[i].substr(at)));
        }
    }
    if (converted.size() == 0) {
        out.push_back(Spaces(column) + kSubagentsPlugin + ": {}");
    } else {
        out.push_back(Spaces(column) + kSubagentsPlugin + ":");
        for (const auto& field : converted) {
            out.push_back(Spaces(column + 2) + field.first.as<std::string>() + ": " +
                          Flow(field.second));
        }
    }
    lines.erase(lines.begin() + static_cast<std::ptrdiff_t>(first),
                lines.begin() + static_cast<std::ptrdiff_t>(last));
    lines.insert(lines.begin() + static_cast<std::ptrdiff_t>(first), out.begin(), out.end());
    std::vector<std::string> joined;
    for (const auto& block : *blocks) {
        joined.insert(joined.end(), block.leading.begin(), block.leading.end());
        joined.insert(joined.end(), block.lines.begin(), block.lines.end());
    }
    joined.insert(joined.end(), epilogue.begin(), epilogue.end());
    std::string candidate = Join(joined, split->rest, split->crlf);
    if (!Loads(candidate)) return std::nullopt;
    return candidate;
}

}  // namespace

bool HasSubagentsAllowedOption(const YAML::Node& frontmatter) {
    return HasInterimAllowed(frontmatter);
}

std::optional<std::string> MigrateSubagentsAllowedText(const std::string& text,
                                                       const std::string& file,
                                                       std::vector<std::string>& notes) {
    const auto parsed = config::parse_frontmatter_markdown(text);
    const YAML::Node& node = parsed.frontmatter;
    if (!HasSubagentsAllowedOption(node)) return std::nullopt;
    std::vector<std::string> own_notes;
    const YAML::Node converted =
        ConvertedSubagentsEntry(node["plugins"][kSubagentsPlugin], file, own_notes);
    std::optional<std::string> migrated = ReplaceSubagentsEntryText(text, converted);
    if (!migrated) {
        // Else the frontmatter emitted whole, the entry replaced.
        YAML::Node rebuilt = YAML::Clone(node);
        rebuilt["plugins"][kSubagentsPlugin] = converted;
        YAML::Emitter emitter;
        emitter << rebuilt;
        std::string candidate = "---\n" + std::string(emitter.c_str()) + "\n---\n" + parsed.body;
        (void)agent::ParseAgentPresetFrontmatter(config::parse_frontmatter_markdown(candidate));
        const auto close = text.find("\n---", 3);
        const std::string head = close == std::string::npos ? text : text.substr(0, close);
        if (head.find("\n#") != std::string::npos || head.find(" #") != std::string::npos) {
            own_notes.push_back(file + ": some comments in its frontmatter could not be carried "
                                       "over (see the backup)");
        }
        migrated = std::move(candidate);
    }
    notes.insert(notes.end(), own_notes.begin(), own_notes.end());
    return migrated;
}

}  // namespace minimal::startup
