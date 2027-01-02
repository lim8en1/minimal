#include "commands_md.hpp"

// The .md frontmatter parser. Everything here runs at LOAD time; invocation
// only binds, runs sources, and renders (see commands_md.cpp).

#include <algorithm>
#include <array>
#include <cctype>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <set>
#include <stdexcept>
#include <string>
#include <string_view>
#include <utility>

#include "minimal/common/logger.hpp"
#include "minimal/common/model_ref.hpp"
#include "minimal/common/policy.hpp"
#include "minimal/common/read_file.hpp"
#include "minimal/config/frontmatter.hpp"

namespace minimal::commands_md {

namespace {

// Whether `body` holds `$ARGUMENTS` as a whole token (not followed by a word
// character).
bool HasArgumentsToken(const std::string& body) {
    constexpr std::string_view kArguments = "$ARGUMENTS";
    for (auto at = body.find(kArguments); at != std::string::npos;
         at = body.find(kArguments, at + 1)) {
        const std::size_t after = at + kArguments.size();
        if (after >= body.size()) return true;
        const auto next = static_cast<unsigned char>(body[after]);
        if (std::isalnum(next) == 0 && next != '_') return true;
    }
    return false;
}

// --- frontmatter decode ----------------------------------------------------------

std::string RequireScalar(const YAML::Node& node, const std::string& what) {
    if (!node || node.IsNull()) throw std::runtime_error("command file: " + what + " is required");
    if (!node.IsScalar()) {
        throw std::runtime_error("command file: " + what + " must be a single value");
    }
    return node.as<std::string>();
}

// A present frontmatter field that must be one value: a list or a map there
// would otherwise drop the override it was meant to set.
std::string ScalarField(const YAML::Node& node, const std::string& command, const char* field) {
    if (!node.IsScalar()) {
        throw std::runtime_error("command '" + command + "': frontmatter '" + field +
                                 "' must be a single value");
    }
    return node.as<std::string>();
}

std::vector<std::string> ScalarList(const YAML::Node& node, const std::string& what) {
    std::vector<std::string> out;
    if (!node) return out;
    if (!node.IsSequence()) {
        throw std::runtime_error("command file: " + what + " must be a list");
    }
    for (const auto& item : node) {
        if (!item.IsScalar()) {
            throw std::runtime_error("command file: " + what + " must be a list of single values");
        }
        out.push_back(item.as<std::string>());
    }
    return out;
}

// The keys a command file's frontmatter may carry, and a source's. Anything
// else is refused at load: an ignored key is a setting the author believes
// applies -- a typo, or another tool's (Claude Code's `allowed-tools`, which
// would read as a tool grant this command does not have).
constexpr std::array<std::string_view, 6> kCommandKeys = {"description", "args", "optional",
                                                          "model", "agent", "sources"};
constexpr std::array<std::string_view, 4> kSourceKeys = {"run", "output", "timeout",
                                                         "output_cap"};
constexpr std::array<std::string_view, 2> kOutputKeys = {"type", "fields"};

// A map key as written: a scalar's text, else its YAML (`? [a, b]` is a key
// too, and an unknown one).
std::string KeyText(const YAML::Node& key) {
    return key.IsScalar() ? key.Scalar() : YAML::Dump(key);
}

template <std::size_t N>
void RefuseUnknownKeys(const YAML::Node& map, const std::array<std::string_view, N>& known,
                       const std::string& where) {
    std::set<std::string> seen;
    for (const auto& entry : map) {
        const std::string key = KeyText(entry.first);
        // yaml-cpp keeps both of a repeated key, and a lookup reads the
        // first: the second would be dropped without a word.
        if (!seen.insert(key).second) {
            throw std::runtime_error(where + " key '" + key + "' is given more than once");
        }
        if (std::find(known.begin(), known.end(), key) != known.end()) continue;
        std::string list;
        for (const auto known_key : known) {
            list += (list.empty() ? "" : ", ") + std::string(known_key);
        }
        throw std::runtime_error(where + " key '" + key + "' is not read here (" + list +
                                 "); remove it");
    }
}

// The frontmatter as the file holds it: the YAML's text, and the file line
// it starts on, so a node's mark places it in the file.
struct FrontmatterText {
    std::string_view yaml;
    std::size_t first_line = 1;
};

// Where a `run:` entry's text starts in the file: past the quote of a quoted
// scalar. Verbatim when its value is the file's bytes from there, on one
// line -- a plain scalar, or a quoted one with no escape or doubled quote
// in it.
TextPosition EntryPosition(const YAML::Node& item, const FrontmatterText& text) {
    const YAML::Mark mark = item.Mark();
    TextPosition at;
    if (mark.is_null() || mark.pos < 0 || static_cast<std::size_t>(mark.pos) >= text.yaml.size()) {
        at.verbatim = false;
        return at;
    }
    std::size_t pos = static_cast<std::size_t>(mark.pos);
    at.line = text.first_line + static_cast<std::size_t>(mark.line);
    at.column = static_cast<std::size_t>(mark.column) + 1;
    const char first = text.yaml[pos];
    if (first == '"' || first == '\'') {
        ++pos;
        ++at.column;
    }
    const std::string& value = item.Scalar();
    at.verbatim = value.find('\n') == std::string::npos &&
                  text.yaml.substr(pos, value.size()) == value;
    return at;
}

// `command` names the command and its file, for the unknown-key refusal.
Source DecodeSourceFields(const std::string& name, const YAML::Node& node,
                          const std::string& command, const FrontmatterText& text,
                          const std::filesystem::path& path) {
    if (!node || !node.IsMap()) {
        throw std::runtime_error("command file: source '" + name + "' must be a map");
    }
    // The shell string a source once was: said with what it is now, not as
    // an unknown key.
    if (node["sh"]) {
        throw std::runtime_error(
            command + ": source '" + name +
            "' key 'sh' is no longer read; write run: [\"/bin/sh\", \"-c\", \"<script>\", "
            "\"--\", \"{{ name }}\"], the script reading each value after \"--\" as \"$1\".. "
            "(`minimal-server --migrate-config` rewrites the config dir's commands)");
    }
    RefuseUnknownKeys(node, kSourceKeys, command + ": source '" + name + "'");
    Source source;
    source.name = name;

    const YAML::Node run = node["run"];
    if (!run) {
        throw std::runtime_error("command file: source '" + name + "' must declare run (argv)");
    }
    if (!run.IsSequence() || run.size() == 0) {
        throw std::runtime_error("command file: source '" + name +
                                 "' run must be a non-empty argv list");
    }
    std::size_t number = 0;
    for (const auto& item : run) {
        ++number;
        if (!item.IsScalar()) {
            throw std::runtime_error(command + ": source '" + name + "' run entry " +
                                     std::to_string(number) + " must be a single value");
        }
        // Compiled here, as the body is: an entry that does not compile
        // fails the file at load, never at first use.
        ArgvEntry entry;
        entry.at = EntryPosition(item, text);
        try {
            entry.text = common::Template::Compile(item.Scalar());
        } catch (const common::TemplateError& error) {
            throw std::runtime_error(command + ": source '" + name + "' run entry " +
                                     std::to_string(number) + " does not compile: " +
                                     TemplateErrorText(path, entry.at, error));
        }
        source.argv.push_back(std::move(entry));
    }

    const YAML::Node output = node["output"];
    if (output) {
        if (!output.IsMap()) {
            throw std::runtime_error("command file: source '" + name +
                                     "' output must be a map of type and fields");
        }
        RefuseUnknownKeys(output, kOutputKeys, command + ": source '" + name + "' output");
        const std::string type = RequireScalar(output["type"], "source '" + name + "' output.type");
        if (type == "json") {
            source.output = SourceOutput::kJson;
            source.fields = ScalarList(output["fields"], "source '" + name + "' output.fields");
            if (source.fields.empty()) {
                throw std::runtime_error("command file: source '" + name +
                                         "' declares json output with no fields");
            }
        } else if (type != "text") {
            throw std::runtime_error("command file: source '" + name +
                                     "' output.type must be text or json");
        } else if (output["fields"]) {
            throw std::runtime_error("command file: source '" + name +
                                     "' output.fields applies to json output only");
        }
    }

    const YAML::Node timeout = node["timeout"];
    if (timeout) {
        const int value = timeout.as<int>();
        if (value < 0) {
            throw std::runtime_error("command file: source '" + name + "' timeout must be >= 0");
        }
        // Taken as declared, no ceiling: `0` already means no deadline, so
        // capping a finite one below that would be incoherent. Any int is safe
        // downstream (RunProcess widens to int64 before scaling).
        source.timeout_seconds = value;
    }

    // Truncated JSON never parses, so "submit the capped output anyway" has
    // nothing to submit: a JSON source fails on overrun by default, and an
    // explicit `on_exceed: confirm` is rejected rather than asked and then
    // failed.
    if (source.output == SourceOutput::kJson) source.on_exceed = CapAction::Fail;

    const YAML::Node cap = node["output_cap"];
    if (cap) {
        // A limit that is silently not applied is worse than none declared.
        if (!cap.IsMap()) {
            throw std::runtime_error("command file: source '" + name +
                                     "' output_cap must be a map of max and on_exceed");
        }
        std::set<std::string> seen;
        for (const auto& key : cap) {
            const std::string field = key.first.as<std::string>();
            if (!seen.insert(field).second) {
                throw std::runtime_error("command file: source '" + name + "' output_cap." +
                                         field + " is given more than once");
            }
            if (field != "max" && field != "on_exceed") {
                throw std::runtime_error("command file: source '" + name + "' output_cap." +
                                         field + " is not a field (max, on_exceed)");
            }
        }
        if (cap["max"]) {
            const int tokens = cap["max"].as<int>();
            if (tokens < 0 || static_cast<std::size_t>(tokens) > kMaxCapTokens) {
                throw std::runtime_error("command file: source '" + name +
                                         "' output_cap.max must be between 0 and " +
                                         std::to_string(kMaxCapTokens));
            }
            source.cap_tokens = static_cast<std::size_t>(tokens);
        }
        if (cap["on_exceed"]) {
            const std::string action = cap["on_exceed"].as<std::string>();
            if (action == "confirm") {
                if (source.output == SourceOutput::kJson) {
                    throw std::runtime_error(
                        "command file: source '" + name +
                        "' output_cap.on_exceed: confirm cannot apply to json output "
                        "(truncated JSON does not parse); use fail");
                }
                source.on_exceed = CapAction::Confirm;
            } else if (action == "fail") {
                source.on_exceed = CapAction::Fail;
            } else {
                throw std::runtime_error("command file: source '" + name +
                                         "' output_cap.on_exceed must be confirm or fail");
            }
        }
    }
    return source;
}

// A field of the wrong type (`timeout: soon`) surfaces from yaml-cpp as
// "bad conversion" with no field named: said per source here.
Source DecodeSource(const std::string& name, const YAML::Node& node, const std::string& command,
                    const FrontmatterText& text, const std::filesystem::path& path) {
    try {
        return DecodeSourceFields(name, node, command, text, path);
    } catch (const YAML::Exception& error) {
        throw std::runtime_error("command file: source '" + name +
                                 "': a field has the wrong type (" + error.what() + ")");
    }
}

// The names the body reads beside the declared ones (TemplateData), and the
// words a template reads as something else (`{{ true }}` is the literal,
// `{{ not }}` an operator): a declared name equal to one could never be
// read as itself.
constexpr std::array<std::string_view, 11> kReservedNames = {
    "args", "positional", "output", "json", "true", "false", "null", "and", "or", "in", "not"};

// A name a template reads as `{{ name }}`: a letter or '_', then letters,
// digits, '_' and '-', as one name -- '.' and '/' would step into a value.
bool TemplateName(const std::string& name) {
    const auto word = [](char c) { return std::isalnum(static_cast<unsigned char>(c)) != 0; };
    return !name.empty() && (std::isalpha(static_cast<unsigned char>(name.front())) != 0 ||
                             name.front() == '_') &&
           std::all_of(name.begin(), name.end(),
                       [&](char c) { return word(c) || c == '_' || c == '-'; });
}

// Every declared name must mean one thing. Arguments and sources share the
// values the body and the `run:` entries read, beside the built-in ones
// (kReservedNames) -- so a duplicate, or a declared name equal to a built-in
// one, would silently overwrite one value with another.
void CheckNames(const MdCommandSpec& spec) {
    std::set<std::string> seen;
    const auto claim = [&](const std::string& name, const char* what) {
        if (std::find(kReservedNames.begin(), kReservedNames.end(), name) !=
            kReservedNames.end()) {
            throw std::runtime_error("command '" + spec.name + "': " + what + " '" + name +
                                     "' is reserved (args, positional, output and json are "
                                     "the built-in values; true, false, null, and, or, in and "
                                     "not are template words) -- rename it");
        }
        if (!TemplateName(name)) {
            throw std::runtime_error("command '" + spec.name + "': " + what + " '" + name +
                                     "' must start with a letter or '_' and hold only letters, "
                                     "digits, '_' and '-' (the body could not read it) -- "
                                     "rename it");
        }
        if (!seen.insert(name).second) {
            throw std::runtime_error("command '" + spec.name + "': the name '" + name +
                                     "' is declared more than once across args, optional "
                                     "and sources -- rename one of them");
        }
    };
    for (const auto& name : spec.args) claim(name, "argument");
    for (const auto& name : spec.optional) claim(name, "optional argument");
    for (const auto& source : spec.sources) claim(source.name, "source");
}

// `text`: the frontmatter as the file holds it; `body_line`: the file's
// line the body starts on.
MdCommandSpec DecodeSpec(const std::string& stem, const config::ParsedFrontmatter& parsed,
                         const std::filesystem::path& path, bool trusted,
                         const FrontmatterText& text, std::size_t body_line) {
    MdCommandSpec spec;
    spec.name = stem;
    spec.source_file = path;
    spec.trusted = trusted;
    const YAML::Node& node = parsed.frontmatter;

    // A list or a scalar there is frontmatter all the same: loaded without
    // it, the command would run with every declaration dropped.
    if (node && !node.IsNull() && !node.IsMap()) {
        throw std::runtime_error("command '" + spec.name + "' (" + path.string() +
                                 "): the frontmatter must be a map of keys");
    }
    if (node && node.IsMap()) {
        const std::string command = "command '" + spec.name + "' (" + path.string() + ")";
        RefuseUnknownKeys(node, kCommandKeys, command + ": frontmatter");
        if (node["description"] && !node["description"].IsNull()) {
            spec.summary = ScalarField(node["description"], spec.name, "description");
        }
        spec.args = ScalarList(node["args"], "args");
        spec.optional = ScalarList(node["optional"], "optional");

        if (node["model"]) {
            spec.model = ScalarField(node["model"], spec.name, "model");
            // Shape-checked here so a typo warns at load, not at invocation;
            // the value still rides raw and is re-split (and resolved) at pop.
            if (!common::SplitModelRef(spec.model)) {
                throw std::runtime_error("command '" + spec.name +
                                         "': frontmatter 'model' must be \"<provider>/<model>\" (got \"" +
                                         spec.model + "\")");
            }
        }
        if (node["agent"]) spec.agent = ScalarField(node["agent"], spec.name, "agent");

        const YAML::Node sources = node["sources"];
        if (sources && !sources.IsMap()) {
            throw std::runtime_error("command '" + spec.name +
                                     "': frontmatter 'sources' must be a map of source names");
        }
        if (sources) {
            for (const auto& entry : sources) {
                if (!entry.first.IsScalar()) {
                    throw std::runtime_error("command '" + spec.name + "': a source name (" +
                                             KeyText(entry.first) + ") is not a plain name");
                }
                spec.sources.push_back(
                    DecodeSource(entry.first.as<std::string>(), entry.second, command, text, path));
            }
        }
    }

    // Once a spelling this plugin rewrote at load; left in a file now it
    // would reach the model as the literal word, and the command would run
    // without the argument it was written for. A whole token only, as the
    // rewrite was: `$ARGUMENTSX` was never it.
    if (HasArgumentsToken(parsed.body)) {
        throw std::runtime_error("command '" + spec.name +
                                 "': $ARGUMENTS is not substituted; write {{ args }} "
                                 "(`minimal-server --migrate-config` rewrites the config dir's "
                                 "commands)");
    }
    CheckNames(spec);
    // A body of nothing but whitespace is no body: whole-stdout mode, not a
    // template that renders to an empty prompt.
    if (parsed.body.find_first_not_of(" \t\r\n") != std::string::npos) {
        spec.body_at.line = body_line;
        try {
            spec.body = common::Template::Compile(parsed.body);
        } catch (const common::TemplateError& error) {
            throw std::runtime_error("command '" + spec.name + "': its body does not compile: " +
                                     TemplateErrorText(path, spec.body_at, error));
        }
    }
    return spec;
}

// The stem is what the user types after '/': anything outside this set
// (a space, a quote) would register a command no one can invoke.
bool ValidCommandName(const std::string& stem) {
    return !stem.empty() && std::isalnum(static_cast<unsigned char>(stem.front())) != 0 &&
           std::all_of(stem.begin(), stem.end(), [](char c) {
               return std::isalnum(static_cast<unsigned char>(c)) != 0 || c == '-' || c == '_' ||
                      c == '.';
           });
}

struct CommandFile {
    std::filesystem::path path;
    bool trusted = true;
};

// The files LoadCommands parses: regular *.md entries, nearest directory
// first, one per stem. Shadowing is decided by NAME before parsing: a
// malformed project file must not silently fall back to a global command the
// author was overriding -- it is skipped with a warning like any other broken
// file. Only error_code overloads: an entry that cannot be stat'ed (a
// dangling link, EACCES) or a directory that fails mid-read is skipped with a
// warning; a throw would escape the plugin's registration hooks and lose
// every other command with it. `log` is off for the trust prompt's count,
// which must not repeat the load's warnings.
std::vector<CommandFile> ScanCommandFiles(const std::vector<CommandDir>& dirs, bool log) {
    std::vector<CommandFile> files;
    std::map<std::string, std::filesystem::path> seen;
    for (const auto& command_dir : dirs) {
        const std::filesystem::path& dir = command_dir.path;
        std::error_code ec;
        if (dir.empty() || !std::filesystem::is_directory(dir, ec) || ec) continue;
        std::filesystem::directory_iterator it(dir, ec);
        if (ec) {
            if (log) {
                common::DefaultLogger().warn("command directory {} could not be read: {}",
                                             dir.string(), ec.message());
            }
            continue;
        }
        for (const std::filesystem::directory_iterator end; !ec && it != end; it.increment(ec)) {
            const auto& entry = *it;
            if (entry.path().extension() != ".md") continue;
            std::error_code stat_ec;
            const bool regular = entry.is_regular_file(stat_ec);
            if (stat_ec) {
                if (log) {
                    common::DefaultLogger().warn("command '{}' skipped: {}",
                                                 entry.path().string(), stat_ec.message());
                }
                continue;
            }
            if (!regular) continue;
            const std::string stem = entry.path().stem().string();
            if (!seen.emplace(stem, entry.path()).second) {
                if (log) {
                    // Nearest first: the one already seen is the winner.
                    common::DefaultLogger().warn(
                        "command '{}' from {} shadows {} (nearer directory wins)", stem,
                        seen.at(stem).string(), entry.path().string());
                }
                continue;
            }
            files.push_back({entry.path(), command_dir.trusted});
        }
        if (ec && log) {
            common::DefaultLogger().warn("command directory {} not fully read: {}", dir.string(),
                                         ec.message());
        }
    }
    return files;
}

}  // namespace

MdCommandSpec ParseCommandFile(const std::filesystem::path& path, bool trusted) {
    common::ReadFileResult file = common::ReadFile(path, common::kMaxConfigFileBytes);
    if (!file.ok()) throw std::runtime_error(file.error);

    const std::string stem = path.stem().string();
    if (!ValidCommandName(stem)) {
        throw std::runtime_error("command file: invalid name '" + stem +
                                 "' (letters, digits, '-', '_' and '.', starting with a "
                                 "letter or digit)");
    }
    config::ParsedFrontmatter parsed = config::parse_frontmatter_markdown(file.contents);
    // The body is the file's tail: its first line follows every newline
    // before it.
    const std::size_t head = file.contents.size() - parsed.body.size();
    const auto body_line = static_cast<std::size_t>(
        1 + std::count(file.contents.begin(),
                       file.contents.begin() + static_cast<std::ptrdiff_t>(head), '\n'));
    // A frontmatter's YAML is the text between its "---" lines: from the
    // file's second line.
    FrontmatterText text;
    if (head > 0) {
        const std::size_t open = file.contents.find('\n');
        if (open != std::string::npos && open + 1 <= head) {
            text.yaml = std::string_view(file.contents).substr(open + 1, head - open - 1);
            text.first_line = 2;
        }
    }
    return DecodeSpec(stem, parsed, path, trusted, text, body_line);
}

std::vector<std::unique_ptr<commands::Command>> LoadCommands(
    const std::vector<CommandDir>& dirs) {
    std::vector<MdCommandSpec> specs;
    for (const auto& file : ScanCommandFiles(dirs, /*log=*/true)) {
        try {
            specs.push_back(ParseCommandFile(file.path, file.trusted));
        } catch (const std::exception& error) {
            // One malformed command must not hide the rest from the picker.
            common::DefaultLogger().warn("command '{}' skipped in listing: {}",
                                         file.path.string(), error.what());
        }
    }
    std::vector<std::unique_ptr<commands::Command>> out;
    out.reserve(specs.size());
    for (auto& spec : specs) out.push_back(MakeCommand(std::move(spec)));
    return out;
}

std::size_t CountCommandFiles(const std::vector<CommandDir>& dirs) {
    std::size_t count = 0;
    for (const auto& file : ScanCommandFiles(dirs, /*log=*/false)) {
        if (ValidCommandName(file.path.stem().string())) ++count;
    }
    return count;
}

std::vector<CommandFileRef> CommandFiles(const std::vector<CommandDir>& dirs) {
    std::vector<CommandFileRef> out;
    for (auto& file : ScanCommandFiles(dirs, /*log=*/false)) {
        std::string stem = file.path.stem().string();
        if (ValidCommandName(stem)) out.push_back({std::move(stem), file.path, file.trusted});
    }
    return out;
}

std::string FingerprintCommandDirs(const std::vector<CommandDir>& dirs) {
    std::string out;
    const auto stamp = [&out](const std::filesystem::path& path,
                              std::filesystem::file_time_type time, std::uintmax_t size) {
        out += path.string();
        out += '|';
        // Nanoseconds as a long long: libc++'s file_time_type counts in
        // __int128, which std::to_string has no overload for.
        out += std::to_string(static_cast<long long>(
            std::chrono::duration_cast<std::chrono::nanoseconds>(time.time_since_epoch())
                .count()));
        out += '|';
        out += std::to_string(size);
        out += '\n';
    };
    try {
        for (const auto& command_dir : dirs) {
            std::error_code ec;
            if (!std::filesystem::is_directory(command_dir.path, ec) || ec) continue;
            stamp(command_dir.path, std::filesystem::last_write_time(command_dir.path, ec), 0);
            for (const auto& entry : std::filesystem::directory_iterator(command_dir.path, ec)) {
                if (ec) break;
                if (entry.path().extension() != ".md") continue;
                std::error_code file_ec;
                const auto time = entry.last_write_time(file_ec);
                const auto size = entry.file_size(file_ec);
                if (!file_ec) stamp(entry.path(), time, size);
            }
        }
    } catch (const std::exception&) {
        // Allocation failure or a filesystem throw the error_code overloads
        // did not catch: whatever was gathered still identifies the state.
    }
    return out;
}

}  // namespace minimal::commands_md
