// `minimal sessions ...` and `minimal group ...`: stored sessions and run
// groups from a shell. Client core, like `minimal plugin` and `minimal
// status-bar`: every subcommand is one core RPC (the server is the database's
// only writer), printed for a person or, with --json, for a script.
//
// Output contracts scripts rely on (minimal-review parses them):
//   group create / group rename -- stdout is exactly "<ulid> <public-name>\n";
//     --json is one object {"id", "name", "project", "title"}. Notices go to
//     stderr.
// Exit codes follow the headless client's: 0 ok, 1 refused by the server
// (not found, live, ...), 64 usage (including a request the server calls
// malformed), 69 no server, 74 the output was lost (main's check).

#include <algorithm>
#include <cstdio>
#include <ctime>
#include <filesystem>
#include <map>
#include <system_error>
#include <optional>
#include <set>
#include <string>
#include <string_view>
#include <vector>

#include <nlohmann/json.hpp>

#include "client_entry.hpp"
#include "minimal/client/cli_args.hpp"
#include "minimal/client/command_line.hpp"
#include "minimal/client/cli_policy.hpp"
#include "minimal/client/sdk/group_rows.hpp"
#include "minimal/client/sdk/utf8.hpp"
#include "minimal/common/clock.hpp"
#include "minimal/common/env.hpp"
#include "minimal/common/group_title.hpp"
#include "minimal/common/utf8.hpp"

namespace minimal::client::app {
namespace {

// NOLINTBEGIN(readability-magic-numbers) -- the calendar's units.
constexpr std::int64_t kMillisPerMinute = 60 * 1000;
constexpr std::int64_t kMinutesPerHour = 60;
constexpr std::int64_t kHoursPerDay = 24;
// NOLINTEND(readability-magic-numbers)

constexpr const char* kSessionsUsage =
    "usage: minimal sessions list [--all-dirs] [--records] [--json]\n"
    "       minimal sessions show SESSION_ID [--json]\n"
    "       minimal sessions retention SESSION_ID CLASS\n"
    "       minimal sessions prune [--dry-run] [--older-than DUR] [--class CLASS]...\n"
    "                              [--preset NAME]... [--all-dirs] [--records] [--yes]\n"
    "       minimal sessions delete SESSION_ID [--keep-launched] [--yes]\n"
    "\n"
    "Stored sessions of the current project (--all-dirs: every project;\n"
    "--records: the run records of purged ones too). A run\n"
    "another session launched, and a run group's members, are listed under\n"
    "their launcher or group. Each session is kept by its retention class\n"
    "(settings.json sessions.retention_classes; keep is built in): once a class\n"
    "runs out the server purges the transcript and keeps a run record, on its\n"
    "own. `prune` does that now: with no flags it applies every session's class;\n"
    "--older-than overrides the classes (DUR: 90m, 12h, 30d, 2w), --class picks\n"
    "classes (keep only when named, and then only with --yes), --records deletes\n"
    "run records instead. --dry-run lists what would go.\n"
    "`delete` removes a session, its subagents and the runs launched under it\n"
    "(--keep-launched: not the runs, and it asks nothing); otherwise, when any\n"
    "of them would go it says how many and wants --yes. A session a client has open, or one still working, is never\n"
    "deleted: the delete is refused (exit 1) until it is closed or done; one\n"
    "nobody has open (a finished run) is closed and deleted.\n"
    "\n"
    "Common, ahead of `sessions` or after its command: --server TARGET,\n"
    "--no-autospawn.\n";

constexpr const char* kGroupUsage =
    "usage: minimal group create [--name NAME] [--title TITLE] [--tool TOOL] [--key KEY]\n"
    "                            [--retention CLASS] [--plugin-option PLUGIN.KEY=VALUE]...\n"
    "                            [--json]\n"
    "       minimal group rename GROUP NEW_NAME [--json]\n"
    "       minimal group title GROUP TITLE\n"
    "       minimal group options GROUP [PLUGIN.KEY=VALUE]... [--unset PLUGIN.KEY]...\n"
    "                             [--json]\n"
    "       minimal group add GROUP SESSION_ID...\n"
    "       minimal group finish GROUP --status ok|partial|failed [--output PATH]\n"
    "       minimal group show GROUP [--json]\n"
    "       minimal group retention GROUP CLASS\n"
    "       minimal group delete GROUP [--yes]\n"
    "\n"
    "A run group gathers the sessions one tool run produced. GROUP is its id,\n"
    "NAME (in the current project) or NAME@DIR. create prints \"<id> <name>\"\n"
    "(--json: {\"id\",\"name\",\"project\",\"title\"}); without --name the server\n"
    "names it <tool>-<date>, and a name already taken in the project gets the\n"
    "id's last characters appended; `rename` changes that name. Lists show a\n"
    "group's display title in place of its name: create --title or `title`\n"
    "sets it (\"\" clears it), and a title you set is never replaced by a\n"
    "generated one. --key makes create idempotent: the same key returns the\n"
    "same group, its title as it was. A run joins one with `minimal run --group\n"
    "GROUP` (or --group new:NAME to create it with its first session); a\n"
    "session started by a member's process joins on its own. `add` joins\n"
    "existing sessions (root sessions, any project, all or nothing).\n"
    "`minimal sessions list` lists the groups with the sessions.\n"
    "--plugin-option gives every member's run a plugin option, as `minimal run\n"
    "--plugin-option` gives one run (a group-wide spend cap, say); a run's\n"
    "own option for the same PLUGIN.KEY wins. `options` sets more,\n"
    "--unset removes one, and with neither it prints them; a run takes them\n"
    "when it starts or resumes. `show` lists them too. A group\n"
    "stays running -- and none of its sessions expire -- until `finish`.\n"
    "delete removes every member (it says how many and wants --yes) and keeps\n"
    "the group's record; as `sessions delete`, a member a client has open, or\n"
    "one still working, refuses it (exit 1) and nothing goes.\n"
    "\n"
    "Common, ahead of `group` or after its command: --server TARGET,\n"
    "--no-autospawn.\n";

// The arguments of one subcommand: positionals and flags, flag values
// following the same rule as the main command line (never flag-shaped;
// --flag=value for one that is).
struct Args {
    std::vector<std::string> positional;
    std::vector<std::pair<std::string, std::string>> flags;  // name -> value ("" for a switch)
    std::string error;

    bool Has(std::string_view name) const {
        for (const auto& [flag, value] : flags) {
            if (flag == name) return true;
        }
        return false;
    }
    std::string Value(std::string_view name) const {
        std::string last;
        for (const auto& [flag, value] : flags) {
            if (flag == name) last = value;
        }
        return last;
    }
    std::vector<std::string> Values(std::string_view name) const {
        std::vector<std::string> out;
        for (const auto& [flag, value] : flags) {
            if (flag == name) out.push_back(value);
        }
        return out;
    }
};

Args ParseSubArgs(const std::vector<std::string>& args, std::size_t from,
                  const std::vector<std::string_view>& valued,
                  const std::vector<std::string_view>& switches) {
    Args out;
    for (std::size_t i = from; i < args.size(); ++i) {
        const std::string& arg = args[i];
        // Unrecognised is an error, as on the main command line: "-x" is a
        // flag nobody knows, not an id.
        if (arg.size() > 1 && arg[0] == '-' && arg.rfind("--", 0) != 0) {
            out.error = "unexpected argument: " + arg;
            return out;
        }
        if (arg.size() < 2 || arg.rfind("--", 0) != 0) {
            out.positional.push_back(arg);
            continue;
        }
        std::string name = arg;
        std::optional<std::string> inline_value;
        if (const auto eq = arg.find('='); eq != std::string::npos) {
            name = arg.substr(0, eq);
            inline_value = arg.substr(eq + 1);
        }
        const auto is = [&](const std::vector<std::string_view>& list) {
            for (const auto entry : list) {
                if (entry == name) return true;
            }
            return false;
        };
        if (is(switches)) {
            // `--switch=true|false`, as on the main command line, the last
            // one winning: a false one unsets it, and anything else is not
            // read as either.
            if (inline_value && *inline_value != "true") {
                if (*inline_value != "false") {
                    out.error = name + "= expects true or false, got '" + *inline_value + "'";
                    return out;
                }
                std::erase_if(out.flags, [&name](const auto& flag) { return flag.first == name; });
                continue;
            }
            out.flags.emplace_back(name, "");
        } else if (is(valued)) {
            if (inline_value) {
                // --title= is --title "": an empty title clears it.
                if (inline_value->empty() && name != "--title") {
                    out.error = name + "= needs a value";
                    return out;
                }
                out.flags.emplace_back(name, *inline_value);
            } else if (i + 1 < args.size() && !(args[i + 1].size() > 1 && args[i + 1][0] == '-')) {
                out.flags.emplace_back(name, args[++i]);
            } else {
                out.error = name + " needs a value";
                return out;
            }
        } else {
            out.error = "unexpected argument: " + arg;
            return out;
        }
    }
    return out;
}

std::shared_ptr<SessionClient> Connect(const Args& args) {
    std::string target = DefaultServerTarget();
    if (args.Has("--server")) target = ResolveServerTarget(args.Value("--server"));
    return ConnectOrReport(target, !args.Has("--no-autospawn"), /*allow_version_mismatch=*/false);
}

int Usage(const char* usage, const std::string& error) {
    if (!error.empty()) std::fprintf(stderr, "%s\n\n", error.c_str());
    std::fputs(usage, stderr);
    return kUsage;
}

// A server answer that is not OK: printed, and mapped to the exit code.
int Refused(const grpc::Status& status, const std::string& what) {
    std::fprintf(stderr, "%s: %s\n", what.c_str(), status.error_message().c_str());
    switch (status.error_code()) {
        case grpc::StatusCode::INVALID_ARGUMENT: return kUsage;
        case grpc::StatusCode::UNAVAILABLE:
        case grpc::StatusCode::DEADLINE_EXCEEDED: return kUnavailable;
        default: return kRefused;
    }
}

void PrintJson(const nlohmann::json& value) {
    std::fputs(value.dump(2, ' ', false, nlohmann::json::error_handler_t::replace).c_str(),
               stdout);
    std::fputc('\n', stdout);
}

std::string HumanTime(std::int64_t unix_ms) {
    if (unix_ms <= 0) return "-";
    const std::time_t seconds = common::UnixMillisToTimeT(unix_ms);
    std::tm local{};
    if (localtime_r(&seconds, &local) == nullptr) return "-";
    // Room for any year a damaged row can hold: a 17-byte buffer could not
    // take one past 9999, and strftime's 0 then left it unspecified.
    char buffer[sizeof("-2147483648-MM-DD HH:MM")];
    if (std::strftime(buffer, sizeof(buffer), "%Y-%m-%d %H:%M", &local) == 0) return "-";
    return buffer;
}

// "5d", "3h", "12m", "<1m": how long until `unix_ms`.
std::string Remaining(std::int64_t unix_ms) {
    const std::int64_t left_ms = unix_ms - common::NowMillis();
    if (left_ms <= 0) return "due";
    const std::int64_t minutes = left_ms / kMillisPerMinute;
    if (minutes < 1) return "<1m";
    if (minutes < kMinutesPerHour) return std::to_string(minutes) + "m";
    const std::int64_t hours = minutes / kMinutesPerHour;
    if (hours < kHoursPerDay) return std::to_string(hours) + "h";
    // Nearest whole day: a fresh 7-day session reads "7d", not "6d".
    return std::to_string((hours + kHoursPerDay / 2) / kHoursPerDay) + "d";
}

// The retention column: blank for keep, "?" for an unknown class, "rec" for
// a run record, else the class and the time left.
std::string RetentionBadge(const v1::SessionSummary& row) {
    if (row.pruned_at_unix_ms() > 0) return "rec";
    const std::string retention_class = StripControlChars(row.retention_class());
    if (row.retention_unknown()) return "?" + retention_class;
    if (retention_class.empty() || retention_class == "keep") return "";
    if (row.expires_at_unix_ms() == 0) return retention_class;
    return retention_class + " " + Remaining(row.expires_at_unix_ms());
}

std::string QualifiedGroup(const std::string& name, const std::string& home,
                           const std::string& current) {
    if (name.empty()) return {};
    // Stripped here: every list and `show` prints it as is.
    const std::string clean = StripControlChars(name);
    return home == current || home.empty() ? clean : clean + "@" + StripControlChars(home);
}

// A group as lists show it: its display title with the name people type
// beside it, or the name alone when it has no title.
std::string GroupLabel(const std::string& title, const std::string& qualified_name) {
    const std::string clean = StripControlChars(title);
    if (clean.empty()) return qualified_name;
    return clean + " (" + qualified_name + ")";
}

// "1 turn", "2 turns".
std::string Counted(int n, const char* noun) {
    return std::to_string(n) + " " + noun + (n == 1 ? "" : "s");
}

std::string DisplayName(const v1::SessionSummary& row) {
    std::string name = row.name().empty() ? "(unnamed)" : StripControlChars(row.name());
    if (name.empty()) name = "(unnamed)";
    // Cut by display columns, not bytes: a CJK or emoji name cut by bytes
    // ran past the column, or stopped far short of it.
    return TruncateUtf8Columns(name, kSessionListNameColumnChars);
}

nlohmann::json SessionJson(const v1::SessionSummary& row, const std::string& current) {
    nlohmann::json item;
    item["session_id"] = row.session_id();
    item["name"] = row.name();
    item["project_root"] = row.project_root();
    item["agent_preset"] = row.agent_preset();
    item["message_count"] = row.message_count();
    item["updated_at_unix_ms"] = row.updated_at_unix_ms();
    item["is_live"] = row.is_live();
    item["launched_by"] = row.launched_by_session_id();
    item["root"] = row.root_session_id();
    item["depth"] = row.depth();
    item["origin"] = row.origin();
    item["retention"] = row.retention_class();
    item["retention_source"] = row.retention_source();
    item["retention_unknown"] = row.retention_unknown();
    item["expires_at_unix_ms"] = row.expires_at_unix_ms();
    item["pruned"] = row.pruned_at_unix_ms() > 0;
    item["pruned_at_unix_ms"] = row.pruned_at_unix_ms();
    item["child_count"] = row.child_count();
    item["group_id"] = row.group_id();
    item["group"] = QualifiedGroup(row.group_name(), row.group_project_root(), current);
    item["group_title"] = row.group_title();
    nlohmann::json outcome;
    outcome["stop_reason"] = row.outcome().stop_reason();
    outcome["failure"] = row.outcome().failure();
    outcome["turn_count"] = row.outcome().turn_count();
    if (!row.outcome().result_json().empty()) {
        // One that does not parse is shown as the text (PluginOptionsJson's
        // rule): a discarded value threw out of the dump, and --json printed
        // nothing.
        auto result = nlohmann::json::parse(row.outcome().result_json(), nullptr, false);
        outcome["result"] =
            result.is_discarded() ? nlohmann::json(row.outcome().result_json()) : std::move(result);
    }
    item["outcome"] = std::move(outcome);
    return item;
}

// The group's plugin options as one object, plugin name -> its options.
// The server sends each as JSON text it wrote itself; one that does not
// parse is shown as the text, never dropped.
nlohmann::json PluginOptionsJson(const v1::GroupSummary& group) {
    nlohmann::json out = nlohmann::json::object();
    for (const auto& [plugin, text] : group.plugin_options()) {
        nlohmann::json options = nlohmann::json::parse(text, nullptr, /*allow_exceptions=*/false);
        out[plugin] = options.is_discarded() ? nlohmann::json(text) : std::move(options);
    }
    return out;
}

// "PLUGIN.KEY=VALUE" per option, VALUE as JSON, in plugin then key order --
// what `--plugin-option` takes back. A plugin's options that are not an
// object (a damaged row; the server refuses to read one) show as
// "PLUGIN=TEXT": said, not dropped, and not something to feed back.
std::vector<std::string> PluginOptionLines(const v1::GroupSummary& group) {
    std::vector<std::string> lines;
    const nlohmann::json all = PluginOptionsJson(group);  // outlives the loop's items()
    for (const auto& [plugin, options] : all.items()) {
        if (!options.is_object()) {
            lines.push_back(plugin + "=" + (options.is_string()
                                                ? options.get<std::string>()
                                                : options.dump(-1, ' ', false,
                                                               nlohmann::json::error_handler_t::replace)));
            continue;
        }
        for (const auto& [key, value] : options.items()) {
            lines.push_back(plugin + "." + key + "=" +
                            value.dump(-1, ' ', false, nlohmann::json::error_handler_t::replace));
        }
    }
    return lines;
}

nlohmann::json GroupJson(const v1::GroupSummary& group, const std::string& current) {
    nlohmann::json item;
    item["id"] = group.group_id();
    item["name"] = group.name();
    item["project"] = group.project_root();
    item["ref"] = QualifiedGroup(group.name(), group.project_root(), current);
    item["title"] = group.title();
    item["title_source"] = group.title_source();
    item["tool"] = group.tool();
    item["status"] = group.status();
    item["output"] = group.output_path();
    item["retention"] = group.retention_class();
    item["launched_by"] = group.launched_by_session_id();
    item["member_count"] = group.member_count();
    item["failed_count"] = group.failed_count();
    item["live_count"] = group.live_count();
    item["last_activity_unix_ms"] = group.last_activity_unix_ms();
    item["deleted"] = group.deleted_at_unix_ms() > 0;
    item["plugin_options"] = PluginOptionsJson(group);
    return item;
}

// "13:42 · <title> (<name>) · 22 sessions · 1 failed · partial · report.md",
// or the name alone when the group has no title: the picker's group row
// (group_rows.hpp) -- when it started, and "unfinished" for a group still
// running with nothing live. The id and the name already tell apart groups
// of one title, so no tag.
std::string GroupLine(const v1::GroupSummary& group, const std::string& current) {
    std::string line = GroupStartedLabel(group.created_at_unix_ms());
    if (!line.empty()) line += " · ";
    line += GroupLabel(group.title(), QualifiedGroup(group.name(), group.project_root(), current)) +
            " · " + std::to_string(group.member_count()) +
            (group.member_count() == 1 ? " session" : " sessions");
    if (group.failed_count() > 0) line += " · " + std::to_string(group.failed_count()) + " failed";
    if (group.live_count() > 0) line += " · " + std::to_string(group.live_count()) + " live";
    line += " · " + StripControlChars(GroupDisplayStatus(group.status(), group.live_count()));
    if (!group.output_path().empty()) line += " · " + StripControlChars(group.output_path());
    return line;
}

void PrintSessionRow(const v1::SessionSummary& row, const std::string& current,
                     const char* indent) {
    std::string label;
    if (!row.group_name().empty() && row.group_project_root() != row.project_root()) {
        label = "  (part of " +
                GroupLabel(row.group_title(),
                           QualifiedGroup(row.group_name(), row.group_project_root(), current)) +
                ")";
    }
    std::printf("%s%-26s  %6d  %s  %s  %-12s  %s%s%s\n", indent, row.session_id().c_str(),
                row.message_count(), HumanTime(row.updated_at_unix_ms()).c_str(),
                row.is_live() ? "live" : "    ", RetentionBadge(row).c_str(),
                DisplayName(row).c_str(),
                row.child_count() > 0 ? ("  +" + std::to_string(row.child_count())).c_str() : "",
                label.c_str());
}

// --- sessions ---------------------------------------------------------------------

int SessionsList(SessionClient& client, const Args& args) {
    const bool all_dirs = args.Has("--all-dirs");
    const std::string current = CurrentProjectRootOrEmpty();
    if (!all_dirs && current.empty()) {
        // The server needs a project to list: none to name, said here.
        std::fprintf(stderr, "minimal: the current directory cannot be read; --all-dirs lists "
                             "every project\n");
        return kUsage;
    }
    SessionClient::ListSessionsOptions options;
    options.include_all_dirs = all_dirs;
    if (!all_dirs) options.project_root = current;
    options.roots_only = true;
    options.include_pruned = args.Has("--records");
    const auto sessions = client.ListAllSessions(options);
    if (!sessions.status.ok()) return Refused(sessions.status, "could not list sessions");
    const auto groups = client.ListGroups(all_dirs ? std::string() : current, all_dirs);
    if (!groups.status.ok()) return Refused(groups.status, "could not list groups");

    if (args.Has("--json")) {
        nlohmann::json out;
        out["sessions"] = nlohmann::json::array();
        for (const auto& row : sessions.sessions) out["sessions"].push_back(SessionJson(row, current));
        out["groups"] = nlohmann::json::array();
        for (const auto& group : groups.response.groups()) {
            out["groups"].push_back(GroupJson(group, current));
        }
        PrintJson(out);
        return kOk;
    }
    if (sessions.sessions.empty() && groups.response.groups().empty()) {
        if (all_dirs) {
            std::fprintf(stderr, "no stored sessions\n");
        } else {
            std::fprintf(stderr, "no stored sessions for %s\n", current.c_str());
        }
        return kOk;
    }
    for (const auto& group : groups.response.groups()) {
        std::printf("group %s  %s\n", group.group_id().c_str(), GroupLine(group, current).c_str());
    }
    for (const auto& row : sessions.sessions) PrintSessionRow(row, current, "");
    return kOk;
}

int SessionsShow(SessionClient& client, const Args& args) {
    if (args.positional.size() != 1) return Usage(kSessionsUsage, "show takes one session id");
    const auto row = client.GetSession(args.positional[0]);
    if (!row.status.ok()) return Refused(row.status, "could not read the session");
    const std::string current = CurrentProjectRootOrEmpty();
    std::vector<v1::SessionSummary> children;
    if (row.summary.child_count() > 0) {
        SessionClient::ListSessionsOptions options;
        options.children_of = row.summary.session_id();
        options.include_all_dirs = true;
        options.include_pruned = true;
        auto listed = client.ListAllSessions(options);
        // Said, not shown as none: child_count says there are some, and an
        // empty list beside it, exit 0, read as their loss.
        if (!listed.status.ok()) return Refused(listed.status, "could not list the session's children");
        children = std::move(listed.sessions);
    }
    if (args.Has("--json")) {
        auto out = SessionJson(row.summary, current);
        out["children"] = nlohmann::json::array();
        for (const auto& child : children) out["children"].push_back(SessionJson(child, current));
        PrintJson(out);
        return kOk;
    }
    const auto& s = row.summary;
    std::printf("session    %s%s\n", StripControlChars(s.session_id()).c_str(),
                s.is_live() ? "  (live)" : "");
    std::printf("name       %s\n", DisplayName(s).c_str());
    // Every stored string goes out stripped, as the name and group do: this
    // is plain stdout, and a control character in a row (a hand-edited
    // database, a model-written failure) would drive the terminal.
    std::printf("project    %s\n", StripControlChars(s.project_root()).c_str());
    std::printf("preset     %s\n", StripControlChars(s.agent_preset()).c_str());
    std::printf("activity   %s  (%s, %s)\n", HumanTime(s.updated_at_unix_ms()).c_str(),
                Counted(s.message_count(), "message").c_str(),
                Counted(s.outcome().turn_count(), "turn").c_str());
    if (!s.launched_by_session_id().empty()) {
        std::printf("started from %s%s\n", StripControlChars(s.launched_by_session_id()).c_str(),
                    s.depth() > 0 ? "  (a child session)" : "");
    }
    if (!s.group_id().empty()) {
        std::printf("group      %s  %s\n",
                    GroupLabel(s.group_title(),
                               QualifiedGroup(s.group_name(), s.group_project_root(), current))
                        .c_str(),
                    StripControlChars(s.group_id()).c_str());
    }
    if (s.pruned_at_unix_ms() > 0) {
        std::printf("retention  run record since %s (transcript purged)\n",
                    HumanTime(s.pruned_at_unix_ms()).c_str());
    } else if (!s.retention_class().empty()) {
        std::string when = s.retention_unknown()      ? "kept: the class is not defined"
                           : s.expires_at_unix_ms() == 0 ? "kept"
                                                     : "expires " + HumanTime(s.expires_at_unix_ms());
        // The class and where it came from, once when they read the same:
        // the default class, by default.
        const std::string source = s.retention_source() == s.retention_class() ||
                                           s.retention_source().empty()
                                       ? ""
                                       : " (" + StripControlChars(s.retention_source()) + ")";
        std::printf("retention  %s%s -- %s\n", StripControlChars(s.retention_class()).c_str(),
                    source.c_str(), when.c_str());
    }
    if (!s.outcome().stop_reason().empty()) {
        const std::string failure = StripControlChars(s.outcome().failure());
        std::printf("last turn  %s%s%s\n", StripControlChars(s.outcome().stop_reason()).c_str(),
                    failure.empty() ? "" : ": ", failure.c_str());
    }
    if (!s.outcome().result_json().empty()) {
        std::printf("result     %s\n", StripControlChars(s.outcome().result_json()).c_str());
    }
    if (!children.empty()) {
        std::printf("children\n");
        for (const auto& child : children) PrintSessionRow(child, current, "  ");
    }
    return kOk;
}

int SessionsRetention(SessionClient& client, const Args& args) {
    if (args.positional.size() != 2) {
        return Usage(kSessionsUsage, "retention takes a session id and a class");
    }
    const auto answer = client.UpdateSessionRetention(args.positional[0], args.positional[1]);
    if (!answer.status.ok()) return Refused(answer.status, "could not change the retention");
    std::printf("%s %s\n", answer.response.session_id().c_str(),
                answer.response.retention_class().c_str());
    return kOk;
}

int SessionsPrune(SessionClient& client, const Args& args) {
    v1::PruneSessionsRequest request;
    request.set_dry_run(args.Has("--dry-run"));
    request.set_records(args.Has("--records"));
    if (args.Has("--older-than")) {
        const auto seconds = ParseDurationSeconds(args.Value("--older-than"));
        if (!seconds || *seconds <= 0) {
            return Usage(kSessionsUsage, "--older-than wants a duration such as 90m, 12h, 30d or "
                                         "2w, got '" + args.Value("--older-than") + "'");
        }
        request.set_older_than_seconds(*seconds);
    }
    bool names_keep = false;
    for (const auto& name : args.Values("--class")) {
        request.add_classes(name);
        names_keep = names_keep || name == "keep";
    }
    // The one way a prune can take what the user said to keep forever: only
    // on purpose.
    if (names_keep && !request.dry_run() && !args.Has("--yes")) {
        return Usage(kSessionsUsage, "--class keep purges sessions kept forever: add --yes "
                                     "(or --dry-run to see which first)");
    }
    for (const auto& name : args.Values("--preset")) request.add_agent_presets(name);
    request.set_include_all_dirs(args.Has("--all-dirs"));
    if (!request.include_all_dirs()) request.set_project_root(CurrentProjectRootOrEmpty());
    // Page by page, each printed as it lands: the server bounds what one
    // call does, and a long backlog shows its progress.
    const char* verb = request.dry_run() ? "would " : "";
    int purged = 0;
    int deleted = 0;
    std::set<std::string> tokens;   // every one asked with: a repeat would loop
    for (;;) {
        const auto answer = client.PruneSessions(request);
        if (!answer.status.ok()) return Refused(answer.status, "could not prune");
        const auto& report = answer.response;
        for (const auto& id : report.purged_session_ids()) {
            std::printf("%spurge   %s\n", verb, id.c_str());
        }
        for (const auto& id : report.deleted_session_ids()) {
            std::printf("%sdelete  %s\n", verb, id.c_str());
        }
        for (const auto& id : report.closed_group_ids()) {
            std::printf("%sclose   group %s (abandoned)\n", verb, id.c_str());
        }
        for (const auto& id : report.skipped_live_session_ids()) {
            std::fprintf(stderr, "skipped %s: it is open\n", id.c_str());
        }
        std::fflush(stdout);
        purged += report.purged_session_ids_size();
        deleted += report.deleted_session_ids_size();
        if (report.next_page_token().empty()) break;
        // A token must be new, or this would ask for the same pages forever.
        if (!tokens.insert(report.next_page_token()).second) {
            std::fprintf(stderr, "minimal: the server's prune did not advance; stopped\n");
            return kRefused;
        }
        request.set_page_token(report.next_page_token());
    }
    std::fprintf(stderr, "%s%d purged, %d deleted\n", request.dry_run() ? "dry run: " : "",
                 purged, deleted);
    return kOk;
}

int SessionsDelete(SessionClient& client, const Args& args) {
    if (args.positional.size() != 1) return Usage(kSessionsUsage, "delete takes one session id");
    // Told before, not after: the runs a session launched go with it.
    if (!args.Has("--keep-launched") && !args.Has("--yes")) {
        const auto row = client.GetSession(args.positional[0]);
        if (!row.status.ok()) return Refused(row.status, "could not read the session");
        // The whole tree the delete takes: child sessions, and runs launched
        // anywhere under it (not only the session's own).
        const int launched = std::max(row.summary.subtree_launched_count(),
                                      row.summary.launched_count());
        // An older server sends no tree: its direct counts stand in.
        const int children = std::max({0, row.summary.subtree_count() - launched,
                                       row.summary.child_count() - row.summary.launched_count()});
        const char* id = row.summary.session_id().c_str();
        if (launched > 0 && children > 0) {
            std::fprintf(stderr,
                         "minimal: this deletes %s, its %d child session(s) and %d launched "
                         "session(s) under it; add --yes, or --keep-launched to keep those\n",
                         id, children, launched);
            return kUsage;
        }
        if (launched > 0) {
            std::fprintf(stderr,
                         "minimal: this deletes %s and %d launched session(s) under it; add --yes, "
                         "or --keep-launched to keep them\n",
                         id, launched);
            return kUsage;
        }
        if (children > 0) {
            std::fprintf(stderr,
                         "minimal: this deletes %s and its %d child session(s); add --yes\n", id,
                         children);
            return kUsage;
        }
    }
    const auto answer = client.DeleteSessionSet(args.positional[0], args.Has("--keep-launched"));
    if (!answer.status.ok()) return Refused(answer.status, "could not delete");
    for (const auto& id : answer.response.deleted_session_ids()) std::printf("%s\n", id.c_str());
    return kOk;
}

// --- group ------------------------------------------------------------------------

// The fixed create/rename output (see the file comment).
int PrintGroupIdentity(const v1::GroupSummary& group, bool json) {
    if (json) {
        nlohmann::json item;
        item["id"] = group.group_id();
        item["name"] = group.name();
        item["project"] = group.project_root();
        item["title"] = group.title();
        // replace: a project path need not be UTF-8, and a throw here would
        // break the one-line contract scripts parse.
        std::fputs((item.dump(-1, ' ', false, nlohmann::json::error_handler_t::replace) + "\n")
                       .c_str(),
                   stdout);
    } else {
        std::printf("%s %s\n", group.group_id().c_str(), group.name().c_str());
    }
    return kOk;
}

int GroupCreate(SessionClient& client, const Args& args) {
    if (!args.positional.empty()) return Usage(kGroupUsage, "create takes no positional arguments");
    v1::CreateGroupRequest request;
    request.set_name(args.Value("--name"));
    request.set_tool(args.Value("--tool"));
    request.set_idempotency_key(args.Value("--key"));
    request.set_retention_class(args.Value("--retention"));
    std::map<std::string, std::string> options;
    for (const auto& option : args.Values("--plugin-option")) {
        std::string error;
        if (!AddPluginOption(option, options, error)) {
            return Usage(kGroupUsage, "--plugin-option " + error);
        }
    }
    request.mutable_plugin_options()->insert(options.begin(), options.end());
    std::string title;
    if (args.Has("--title")) {
        std::string error;
        const auto normalized = common::NormalizeGroupTitle(args.Value("--title"), error);
        if (!normalized) return Usage(kGroupUsage, error);  // checked before dialling too
        title = *normalized;
        request.set_title(title);
    }
    request.set_project_root(CurrentProjectRootOrEmpty());
    if (const auto launcher = common::LookupEnv("MINIMAL_SESSION_ID")) {
        // Best-effort provenance, like a run's: only when it is a session of
        // this server (CreateGroup refuses an unknown one).
        if (client.GetSession(*launcher).status.ok()) request.set_launched_by_session_id(*launcher);
    }
    const auto answer = client.CreateGroup(request);
    if (!answer.status.ok()) return Refused(answer.status, "could not create the group");
    if (!answer.response.created()) {
        std::fprintf(stderr, "minimal: group %s already exists for key %s\n",
                     answer.response.group().name().c_str(), request.idempotency_key().c_str());
        if (!options.empty()) {
            std::fprintf(stderr, "minimal: it keeps its plugin options; --plugin-option was not "
                                 "applied (change them with `minimal group options`)\n");
        }
        // The existing group's title stands: said only when it is not the
        // one asked for.
        if (args.Has("--title") && answer.response.group().title() != title) {
            const std::string kept = answer.response.group().title();
            std::fprintf(stderr, "minimal: it keeps its title%s; --title was not applied\n",
                         kept.empty() ? " (none)" : (" '" + StripControlChars(kept) + "'").c_str());
        }
    } else if (!request.name().empty() && answer.response.group().name() != request.name()) {
        std::fprintf(stderr, "minimal: '%s' is taken in this project; the group is '%s'\n",
                     request.name().c_str(), answer.response.group().name().c_str());
    }
    return PrintGroupIdentity(answer.response.group(), args.Has("--json"));
}

int GroupUpdate(SessionClient& client, v1::UpdateGroupRequest request, const char* what,
                bool print_identity, bool json) {
    request.mutable_group()->set_project_root(CurrentProjectRootOrEmpty());
    const auto answer = client.UpdateGroup(request);
    if (!answer.status.ok()) return Refused(answer.status, what);
    if (print_identity) return PrintGroupIdentity(answer.response, json);
    std::printf("%s\n", GroupLine(answer.response, CurrentProjectRootOrEmpty()).c_str());
    return kOk;
}

int GroupRename(SessionClient& client, const Args& args) {
    if (args.positional.size() != 2) return Usage(kGroupUsage, "rename takes a group and a name");
    v1::UpdateGroupRequest request;
    request.mutable_group()->set_ref(ResolveGroupRefPath(args.positional[0]));
    request.set_name(args.positional[1]);
    const int code = GroupUpdate(client, request, "could not rename the group",
                                 /*print_identity=*/true, args.Has("--json"));
    return code;
}

int GroupTitle(SessionClient& client, const Args& args) {
    if (args.positional.size() != 2) return Usage(kGroupUsage, "title takes a group and a title");
    v1::UpdateGroupRequest request;
    request.mutable_group()->set_ref(ResolveGroupRefPath(args.positional[0]));
    request.set_title(args.positional[1]);
    return GroupUpdate(client, request, "could not set the group's title", false, false);
}

int GroupAdd(SessionClient& client, const Args& args) {
    if (args.positional.size() < 2) {
        return Usage(kGroupUsage, "add takes a group and one or more session ids");
    }
    v1::UpdateGroupRequest request;
    request.mutable_group()->set_ref(ResolveGroupRefPath(args.positional[0]));
    for (std::size_t i = 1; i < args.positional.size(); ++i) {
        request.add_add_session_ids(args.positional[i]);
    }
    return GroupUpdate(client, request, "could not add to the group", false, false);
}

int GroupFinish(SessionClient& client, const Args& args) {
    if (args.positional.size() != 1) return Usage(kGroupUsage, "finish takes one group");
    const std::string status = args.Value("--status");
    if (status != "ok" && status != "partial" && status != "failed") {
        return Usage(kGroupUsage, "finish needs --status ok, partial or failed");
    }
    v1::UpdateGroupRequest request;
    request.mutable_group()->set_ref(ResolveGroupRefPath(args.positional[0]));
    request.set_status(status);
    if (args.Has("--output")) {
        // Absolute, so the picker's line names the file from anywhere.
        std::error_code ec;
        const auto absolute = std::filesystem::absolute(args.Value("--output"), ec);
        request.set_output_path(ec ? args.Value("--output") : absolute.lexically_normal().string());
    }
    return GroupUpdate(client, request, "could not finish the group", false, false);
}

int GroupRetention(SessionClient& client, const Args& args) {
    if (args.positional.size() != 2) return Usage(kGroupUsage, "retention takes a group and a class");
    v1::UpdateGroupRequest request;
    request.mutable_group()->set_ref(ResolveGroupRefPath(args.positional[0]));
    request.set_retention_class(args.positional[1]);
    return GroupUpdate(client, request, "could not change the group's retention", false, false);
}

// Sets and removes options in one request (the server folds them in key by
// key), or, with neither, reads them; either way prints what the group has.
int GroupOptions(SessionClient& client, const Args& args) {
    if (args.positional.empty()) return Usage(kGroupUsage, "options takes a group");
    std::map<std::string, std::string> changes;
    for (std::size_t i = 1; i < args.positional.size(); ++i) {
        std::string error;
        if (!AddPluginOption(args.positional[i], changes, error)) {
            return Usage(kGroupUsage, "options " + error);
        }
    }
    for (const auto& key : args.Values("--unset")) {
        std::string error;
        if (!AddPluginOption(key, changes, error, /*unset=*/true)) {
            return Usage(kGroupUsage, "--unset " + error);
        }
    }
    const std::string current = CurrentProjectRootOrEmpty();
    v1::GroupSummary group;
    if (changes.empty()) {
        const auto answer = client.GetGroup(ResolveGroupRefPath(args.positional[0]), current);
        if (!answer.status.ok()) return Refused(answer.status, "could not read the group");
        group = answer.response;
    } else {
        v1::UpdateGroupRequest request;
        request.mutable_group()->set_ref(ResolveGroupRefPath(args.positional[0]));
        request.mutable_group()->set_project_root(current);
        request.mutable_plugin_options()->insert(changes.begin(), changes.end());
        const auto answer = client.UpdateGroup(request);
        if (!answer.status.ok()) {
            return Refused(answer.status, "could not change the group's plugin options");
        }
        group = answer.response;
    }
    if (args.Has("--json")) {
        PrintJson(PluginOptionsJson(group));
        return kOk;
    }
    const auto lines = PluginOptionLines(group);
    if (lines.empty()) std::fprintf(stderr, "no plugin options\n");   // stdout stays the list
    for (const auto& line : lines) std::printf("%s\n", line.c_str());
    return kOk;
}

int GroupShow(SessionClient& client, const Args& args) {
    if (args.positional.size() != 1) return Usage(kGroupUsage, "show takes one group");
    const std::string current = CurrentProjectRootOrEmpty();
    const auto group = client.GetGroup(ResolveGroupRefPath(args.positional[0]), current);
    if (!group.status.ok()) return Refused(group.status, "could not read the group");
    SessionClient::ListSessionsOptions options;
    options.group_id = group.response.group_id();
    options.include_all_dirs = true;
    options.include_pruned = true;
    auto members = client.ListAllSessions(options);
    if (!members.status.ok()) return Refused(members.status, "could not list the members");
    // The group's members are its top-level sessions, what member_count
    // counts: the listing also carries their subagents (which inherit the
    // group), and those are the members' own, shown by `sessions show`.
    std::erase_if(members.sessions, [](const v1::SessionSummary& row) { return row.depth() > 0; });
    if (args.Has("--json")) {
        nlohmann::json out = GroupJson(group.response, current);
        out["sessions"] = nlohmann::json::array();
        for (const auto& row : members.sessions) out["sessions"].push_back(SessionJson(row, current));
        PrintJson(out);
        return kOk;
    }
    std::printf("group %s  %s\n", group.response.group_id().c_str(),
                GroupLine(group.response, current).c_str());
    for (const auto& line : PluginOptionLines(group.response)) {
        std::printf("  option %s\n", line.c_str());
    }
    for (const auto& row : members.sessions) PrintSessionRow(row, current, "  ");
    return kOk;
}

int GroupDelete(SessionClient& client, const Args& args) {
    if (args.positional.size() != 1) return Usage(kGroupUsage, "delete takes one group");
    if (!args.Has("--yes")) {
        const auto group =
            client.GetGroup(ResolveGroupRefPath(args.positional[0]), CurrentProjectRootOrEmpty());
        if (!group.status.ok()) return Refused(group.status, "could not read the group");
        if (group.response.member_count() > 0) {
            std::fprintf(stderr,
                         "minimal: this deletes group %s's %d session(s), with their subagents "
                         "and launched runs; add --yes\n",
                         group.response.name().c_str(), group.response.member_count());
            return kUsage;
        }
    }
    const auto answer = client.DeleteGroup(ResolveGroupRefPath(args.positional[0]),
                                           CurrentProjectRootOrEmpty());
    if (!answer.status.ok()) return Refused(answer.status, "could not delete the group");
    for (const auto& id : answer.response.deleted_session_ids()) std::printf("%s\n", id.c_str());
    return kOk;
}

}  // namespace

int RunSessionsCommand(const std::vector<std::string>& args) {
    if (args.empty() || args[0] == "--help" || args[0] == "-h") {
        std::fputs(kSessionsUsage, args.empty() ? stderr : stdout);
        return args.empty() ? kUsage : kOk;
    }
    const std::string& verb = args[0];
    const std::vector<std::string_view> common_valued = {"--server"};
    std::vector<std::string_view> valued = common_valued;
    std::vector<std::string_view> switches = {"--no-autospawn"};
    if (verb == "list") {
        switches.insert(switches.end(), {"--all-dirs", "--records", "--json"});
    } else if (verb == "show") {
        switches.push_back("--json");
    } else if (verb == "retention") {
    } else if (verb == "prune") {
        valued.insert(valued.end(), {"--older-than", "--class", "--preset"});
        switches.insert(switches.end(), {"--dry-run", "--all-dirs", "--records", "--yes"});
    } else if (verb == "delete") {
        switches.insert(switches.end(), {"--keep-launched", "--yes"});
    } else {
        return Usage(kSessionsUsage, "unknown sessions command: " + verb);
    }
    // `minimal sessions <verb> --help` answers as the bare --help does.
    for (std::size_t i = 1; i < args.size(); ++i) {
        if (args[i] == "--help" || args[i] == "-h") {
            std::fputs(kSessionsUsage, stdout);
            return kOk;
        }
    }
    const Args parsed = ParseSubArgs(args, 1, valued, switches);
    if (!parsed.error.empty()) return Usage(kSessionsUsage, parsed.error);
    // Read as the default socket otherwise: a mistake, not that request.
    if (parsed.Has("--server") && parsed.Value("--server").empty()) {
        return Usage(kSessionsUsage, "--server needs a target");
    }
    // Every usage error before any connection: a malformed command exits 64
    // without dialling (or spawning) a server.
    const std::size_t positional = parsed.positional.size();
    if ((verb == "list" || verb == "prune") && positional != 0) {
        return Usage(kSessionsUsage, verb + " takes no positional arguments");
    }
    if ((verb == "show" || verb == "delete") && positional != 1) {
        return Usage(kSessionsUsage, verb + " takes one session id");
    }
    if (verb == "retention" && positional != 2) {
        return Usage(kSessionsUsage, "retention takes a session id and a class");
    }
    if (verb == "prune") {
        if (parsed.Has("--older-than")) {
            const auto seconds = ParseDurationSeconds(parsed.Value("--older-than"));
            if (!seconds || *seconds <= 0) {
                return Usage(kSessionsUsage, "--older-than wants a duration such as 90m, 12h, "
                                             "30d or 2w, got '" + parsed.Value("--older-than") +
                                                 "'");
            }
        }
        const auto classes = parsed.Values("--class");
        if (std::find(classes.begin(), classes.end(), "keep") != classes.end() &&
            !parsed.Has("--dry-run") && !parsed.Has("--yes")) {
            return Usage(kSessionsUsage, "--class keep purges sessions kept forever: add --yes "
                                         "(or --dry-run to see which first)");
        }
    }
    std::shared_ptr<SessionClient> client;
    try {
        client = Connect(parsed);
    } catch (const std::exception& e) {
        return Usage(kSessionsUsage, e.what());
    }
    if (!client) return kUnavailable;
    if (verb == "list") return SessionsList(*client, parsed);
    if (verb == "show") return SessionsShow(*client, parsed);
    if (verb == "retention") return SessionsRetention(*client, parsed);
    if (verb == "prune") return SessionsPrune(*client, parsed);
    return SessionsDelete(*client, parsed);
}

int RunGroupCommand(const std::vector<std::string>& args) {
    if (args.empty() || args[0] == "--help" || args[0] == "-h") {
        std::fputs(kGroupUsage, args.empty() ? stderr : stdout);
        return args.empty() ? kUsage : kOk;
    }
    const std::string& verb = args[0];
    std::vector<std::string_view> valued = {"--server"};
    std::vector<std::string_view> switches = {"--no-autospawn"};
    if (verb == "create") {
        valued.insert(valued.end(),
                      {"--name", "--title", "--tool", "--key", "--retention", "--plugin-option"});
        switches.push_back("--json");
    } else if (verb == "options") {
        valued.push_back("--unset");
        switches.push_back("--json");
    } else if (verb == "rename" || verb == "show") {
        switches.push_back("--json");
    } else if (verb == "finish") {
        valued.insert(valued.end(), {"--status", "--output"});
    } else if (verb == "delete") {
        switches.push_back("--yes");
    } else if (verb != "add" && verb != "retention" && verb != "title") {
        return Usage(kGroupUsage, "unknown group command: " + verb);
    }
    // `minimal group <verb> --help` answers as the bare --help does.
    for (std::size_t i = 1; i < args.size(); ++i) {
        if (args[i] == "--help" || args[i] == "-h") {
            std::fputs(kGroupUsage, stdout);
            return kOk;
        }
    }
    const Args parsed = ParseSubArgs(args, 1, valued, switches);
    if (!parsed.error.empty()) return Usage(kGroupUsage, parsed.error);
    if (parsed.Has("--server") && parsed.Value("--server").empty()) {
        return Usage(kGroupUsage, "--server needs a target");
    }
    // Every usage error before any connection (see RunSessionsCommand).
    const std::size_t positional = parsed.positional.size();
    if (verb == "create" && positional != 0) {
        return Usage(kGroupUsage, "create takes no positional arguments");
    }
    if ((verb == "show" || verb == "delete" || verb == "finish") && positional != 1) {
        return Usage(kGroupUsage, verb + " takes one group");
    }
    if ((verb == "rename" || verb == "retention" || verb == "title") && positional != 2) {
        return Usage(kGroupUsage, verb + (verb == "rename"   ? " takes a group and a name"
                                          : verb == "title" ? " takes a group and a title"
                                                            : " takes a group and a class"));
    }
    if (verb == "add" && positional < 2) {
        return Usage(kGroupUsage, "add takes a group and one or more session ids");
    }
    if (verb == "options" && positional < 1) return Usage(kGroupUsage, "options takes a group");
    // A malformed option is refused here, without a server.
    if (verb == "create" || verb == "options") {
        std::map<std::string, std::string> scratch;
        std::string error;
        const auto check = [&](const std::string& text, bool unset, const std::string& what) {
            if (AddPluginOption(text, scratch, error, unset)) return true;
            error = what + error;
            return false;
        };
        bool ok = true;
        for (const auto& option : parsed.Values("--plugin-option")) {
            ok = ok && check(option, false, "--plugin-option ");
        }
        for (std::size_t i = 1; verb == "options" && i < positional; ++i) {
            ok = ok && check(parsed.positional[i], false, "options ");
        }
        for (const auto& key : parsed.Values("--unset")) ok = ok && check(key, true, "--unset ");
        if (!ok) return Usage(kGroupUsage, error);
    }
    // A title the server would refuse is refused here, without a server.
    if (verb == "create" || verb == "title") {
        std::string error;
        const std::string title =
            verb == "title" ? parsed.positional[1] : parsed.Value("--title");
        if (!common::NormalizeGroupTitle(title, error)) return Usage(kGroupUsage, error);
    }
    if (verb == "finish") {
        const std::string status = parsed.Value("--status");
        if (status != "ok" && status != "partial" && status != "failed") {
            return Usage(kGroupUsage, "finish needs --status ok, partial or failed");
        }
    }
    // The group reference only: what follows it (a name, a title, session
    // ids) is not one.
    if (!parsed.positional.empty()) {
        const std::string& ref = parsed.positional.front();
        if (ref.size() > 1 && ref.back() == '@') {
            return Usage(kGroupUsage, "'" + ref + "' names no directory after '@'");
        }
    }
    std::shared_ptr<SessionClient> client;
    try {
        client = Connect(parsed);
    } catch (const std::exception& e) {
        return Usage(kGroupUsage, e.what());
    }
    if (!client) return kUnavailable;
    if (verb == "create") return GroupCreate(*client, parsed);
    if (verb == "rename") return GroupRename(*client, parsed);
    if (verb == "add") return GroupAdd(*client, parsed);
    if (verb == "title") return GroupTitle(*client, parsed);
    if (verb == "finish") return GroupFinish(*client, parsed);
    if (verb == "retention") return GroupRetention(*client, parsed);
    if (verb == "options") return GroupOptions(*client, parsed);
    if (verb == "show") return GroupShow(*client, parsed);
    return GroupDelete(*client, parsed);
}

}  // namespace minimal::client::app
