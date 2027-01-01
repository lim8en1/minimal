#include "session_search_tool.hpp"

#include <algorithm>
#include <cctype>
#include <optional>
#include <regex>
#include <string>
#include <unordered_set>
#include <vector>

#include <nlohmann/json.hpp>

#include "minimal/common/utf8.hpp"
#include "signals_message_policy.hpp"
#include "session_directory.hpp"

namespace minimal::signals_message {
namespace {

tools::ToolResult Error(const std::string& message) { return tools::ToolResult{true, message}; }

// One line per session: a name is untrusted display text (the first message,
// or a generated title), so line breaks and control bytes become spaces.
std::string OneLine(const std::string& name) {
    std::string out = common::TruncateUtf8Bytes(name, kListedNameBytes);
    for (char& c : out) {
        if (std::iscntrl(static_cast<unsigned char>(c)) != 0) c = ' ';
    }
    return out.empty() ? "(unnamed)" : out;
}

// Other stored text in a line (a project root, a preset key): kept whole,
// with control bytes blanked so it cannot forge another line.
std::string Blanked(std::string text) {
    for (char& c : text) {
        if (std::iscntrl(static_cast<unsigned char>(c)) != 0) c = ' ';
    }
    return text;
}

class SearchSessionsTool final : public tools::Tool {
public:
    explicit SearchSessionsTool(const plugins::ServiceRegistry* services) : services_(services) {
        spec_.name = "search_sessions";
        spec_.definition.name = spec_.name;
        // The caps are part of the contract: a pattern that finds nothing may
        // only mean the match is older than the stored scan reached, and the
        // result says so when it does.
        spec_.definition.description =
            "List sessions on this server with their ids, newest activity first. By default "
            "only live sessions in your project. One line per session: id, relation to you "
            "(self, parent, child, sibling = launched by the same session as you, other), live or "
            "stored, agent preset, name -- and, "
            "when project is false, the session's project root in parentheses. At most " +
            std::to_string(kMaxSessionsListed) +
            " lines; a footer counts the rest. {tool:message_session} needs a live session other "
            "than yourself; a stored one is not running.";
        spec_.definition.input_schema = {
            {"type", "object"},
            {"properties",
             {{"pattern",
               {{"type", "string"},
                {"description", "Case-insensitive regex (ECMAScript), at most " +
                                    std::to_string(kMaxPatternChars) +
                                    " characters, matched against each session's name and id. "
                                    "Omitted: no filter."}}},
              {"project",
               {{"type", "boolean"},
                {"description", "true (default): only sessions in your project. false: every "
                                "project."}}},
              {"active",
               {{"type", "boolean"},
                {"description",
                 "true (default): only live (open) sessions. false: stored ones too, but only "
                 "the " +
                     std::to_string(kStoredSessionScanLimit) +
                     " most recently active are searched, before the pattern applies; the result "
                     "says when older ones went unchecked. A stored session that another session "
                     "launched, or that belongs to a run group, is not listed when its launcher "
                     "or group is in the same project; live sessions always are."}}}}}};
        spec_.definition.input_schema["additionalProperties"] = false;
    }

    const tools::ToolSpec& spec() const override { return spec_; }

    tools::ToolResult execute(const nlohmann::json& input, tools::ToolContext& ctx) override {
        const auto& object = input.is_object() ? input : nlohmann::json::object();
        const auto flag = [&object](const char* key, bool fallback) -> std::optional<bool> {
            const auto it = object.find(key);
            if (it == object.end() || it->is_null()) return fallback;
            if (!it->is_boolean()) return std::nullopt;
            return it->get<bool>();
        };
        const auto project = flag("project", true);
        const auto active = flag("active", true);
        if (!project || !active) return Error("'project' and 'active' must be true or false");

        std::optional<std::regex> pattern;
        if (const auto it = object.find("pattern"); it != object.end() && !it->is_null()) {
            if (!it->is_string()) return Error("'pattern' must be a string");
            if (common::CountCodePoints(it->get_ref<const std::string&>()) > kMaxPatternChars) {
                return Error("'pattern' is longer than " + std::to_string(kMaxPatternChars) +
                             " characters");
            }
            try {
                pattern.emplace(it->get<std::string>(),
                                std::regex::ECMAScript | std::regex::icase);
            } catch (const std::regex_error& error) {
                return Error("'pattern' is not a valid regex: " + std::string(error.what()));
            }
        }

        auto* support = FindSessionSupport(services_);
        if (support == nullptr) {
            return Error("search_sessions is not available: this host cannot list sessions");
        }
        const auto self = FindLive(*support, ctx.session_id);
        if (!self) return Error("search_sessions could not find the calling session");

        agent::SessionListQuery query;
        query.live_only = true;
        if (*project) query.project_root = self->project_root;
        std::vector<agent::SessionListing> live;
        if (!*active) live = support->ListSessions(query);
        query.live_only = *active;
        // One row past the window: a store holding exactly the window's worth
        // must not be told that older sessions went unchecked.
        if (!*active) query.limit = kStoredSessionScanLimit + 1;
        // The window is for sessions people started: launched runs and run
        // group members (a review's nodes) fold under their launcher.
        query.roots_only = !*active;

        auto sessions = support->ListSessions(query);
        // Older stored sessions exist that the pattern never saw -- an empty
        // result must not read as "none exist", and no pattern reaches them:
        // the window is cut before the pattern applies.
        const bool scan_capped =
            !*active && sessions.size() > static_cast<std::size_t>(kStoredSessionScanLimit);
        if (scan_capped) sessions.erase(sessions.begin() + kStoredSessionScanLimit, sessions.end());
        // The fold is for stored rows: the store applies it to every row, so
        // a live child, launched run or group member -- the caller itself,
        // when it is a subagent -- comes back from the live listing.
        if (!live.empty()) {
            std::unordered_set<std::string> listed;
            for (const auto& session : sessions) listed.insert(session.session_id);
            for (auto& session : live) {
                if (!listed.contains(session.session_id)) sessions.push_back(std::move(session));
            }
            std::stable_sort(sessions.begin(), sessions.end(), [](const auto& a, const auto& b) {
                return a.updated_at_unix_ms > b.updated_at_unix_ms;
            });
        }
        const std::string scan_note =
            scan_capped ? "(the scan stopped at the " + std::to_string(kStoredSessionScanLimit) +
                              " most recently active sessions; older ones were not searched, "
                              "and a pattern does not reach them)\n"
                        : std::string();

        std::vector<std::string> lines;
        std::size_t matched = 0;
        // std::regex reports a match too costly to finish by throwing.
        const auto matches = [&](const agent::SessionListing& session) {
            return std::regex_search(session.name, *pattern) ||
                   std::regex_search(session.session_id, *pattern);
        };
        for (const auto& session : sessions) {
            if (pattern) {
                try {
                    if (!matches(session)) continue;
                } catch (const std::regex_error& error) {
                    return Error("'pattern' could not be matched: " + std::string(error.what()) +
                                 "; use a simpler one");
                }
            }
            if (++matched > kMaxSessionsListed) continue;
            std::string line = session.session_id + "  " + RelationTo(*self, session) + "  " +
                               (session.live ? "live" : "stored") + "  " +
                               (session.agent_preset.empty() ? "-"
                                                             : Blanked(session.agent_preset)) +
                               "  " + OneLine(session.name);
            if (!*project) line += "  (" + Blanked(session.project_root) + ")";
            lines.push_back(std::move(line));
        }

        // Said with every stored answer: an empty or short list must not
        // read as "no such run" when the run was folded under its launcher.
        const std::string fold_note =
            *active ? std::string()
                    : "(stored runs another session launched, and stored run-group members, are "
                      "not listed when their launcher or group is in the same project)\n";
        if (lines.empty()) {
            return tools::ToolResult{false, "no " + std::string(*active ? "live " : "") +
                                                "sessions match" +
                                                (*project ? " in this project" : "") + "\n" +
                                                scan_note + fold_note};
        }
        std::string out;
        for (const auto& line : lines) out += line + "\n";
        if (matched > lines.size()) {
            out += "(" + std::to_string(matched - lines.size()) +
                   " more matched but not shown; narrow with a pattern)\n";
        }
        out += scan_note + fold_note;
        return tools::ToolResult{false, out};
    }

private:
    tools::ToolSpec spec_;
    const plugins::ServiceRegistry* services_;
};

}  // namespace

std::unique_ptr<tools::Tool> MakeSearchSessionsTool(const plugins::ServiceRegistry* services) {
    return std::make_unique<SearchSessionsTool>(services);
}

}  // namespace minimal::signals_message
