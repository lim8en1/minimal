#include "memory_view_model.hpp"

#include <algorithm>
#include <cctype>

#include <nlohmann/json.hpp>

#include "minimal/client/sdk/json_fields.hpp"
#include "minimal/client/sdk/utf8.hpp"
#include "policy.hpp"

namespace minimal::memory_view {
namespace {

std::string Lower(std::string text) {
    std::transform(text.begin(), text.end(), text.begin(),
                   [](unsigned char c) { return static_cast<char>(std::tolower(c)); });
    return text;
}

std::string Pad(std::string text, std::size_t width) {
    if (text.size() < width) text.append(width - text.size(), ' ');
    return text;
}

// Every read is typed (FieldOr): json::value() threw on a mistyped member,
// out of the feed's worker and past the reset of its in-flight mark, and the
// view stayed "loading" for good.
std::optional<EntrySummary> SummaryFrom(const nlohmann::json& j) {
    if (!j.is_object() || !j.contains("name") || !j["name"].is_string()) return std::nullopt;
    EntrySummary e;
    e.name = j["name"].get<std::string>();
    e.type = client::FieldOr(j, "type", "fact");
    e.scope = client::FieldOr(j, "scope", "project");
    e.pinned = client::FieldOr(j, "pinned", false);
    e.tokens = client::FieldOr(j, "tokens", 0);
    e.description = client::FieldOr(j, "description", "");
    e.preview = client::FieldOr(j, "preview", "");
    e.error = client::FieldOr(j, "error", "");
    return e;
}

}  // namespace

std::optional<Listing> ParseListing(const std::string& json) {
    const auto doc = nlohmann::json::parse(json, nullptr, false);
    if (!doc.is_object() || !doc.contains("entries") || !doc["entries"].is_array()) {
        return std::nullopt;
    }
    Listing out;
    if (const auto budget = doc.find("budget"); budget != doc.end() && budget->is_object()) {
        out.used = client::FieldOr(*budget, "used", 0);
        out.total = client::FieldOr(*budget, "total", 0);
    }
    out.project_root = client::FieldOr(doc, "project_root", "");
    out.project_trusted = client::FieldOr(doc, "project_trusted", false);
    out.untrusted_entries = client::FieldOr(doc, "untrusted_entries", 0);
    out.not_loaded = client::FieldOr(doc, "not_loaded", 0);
    for (const auto& item : doc["entries"]) {
        if (auto entry = SummaryFrom(item)) out.entries.push_back(std::move(*entry));
    }
    return out;
}

std::optional<EntryDetail> ParseEntry(const std::string& json) {
    const auto doc = nlohmann::json::parse(json, nullptr, false);
    if (!doc.is_object() || !doc.contains("entry")) return std::nullopt;
    auto summary = SummaryFrom(doc["entry"]);
    if (!summary) return std::nullopt;
    EntryDetail out;
    out.summary = std::move(*summary);
    out.body = client::FieldOr(doc["entry"], "body", "");
    out.path = client::FieldOr(doc["entry"], "path", "");
    return out;
}

std::string RowId(const EntrySummary& entry) {
    return entry.type + "/" + entry.scope + "/" + entry.name;
}

std::optional<EntryKey> KeyFromRowId(const std::string& id) {
    const auto first = id.find('/');
    if (first == std::string::npos) return std::nullopt;
    const auto second = id.find('/', first + 1);
    if (second == std::string::npos) return std::nullopt;
    return EntryKey{id.substr(second + 1), id.substr(0, first),
                    id.substr(first + 1, second - first - 1)};
}

std::vector<client::MenuRow> BuildRows(const Listing& listing, const std::string& filter) {
    const std::string needle = Lower(filter);
    std::vector<client::MenuRow> rows;
    for (const auto& entry : listing.entries) {
        if (!needle.empty()) {
            const std::string haystack =
                Lower(entry.name + " " + entry.description + " " + entry.type + " " + entry.scope);
            if (haystack.find(needle) == std::string::npos) continue;
        }
        client::MenuRow row;
        row.id = RowId(entry);
        // Model-written text: no control characters reach the terminal.
        const std::string name = client::StripControlChars(entry.name);
        // Fixed columns first, so a narrow window clips text, never the
        // type, scope, pin or cost. The preview rides in the label, not the
        // muted detail: two texts in one row split a narrow width between
        // them, cutting the description short to show a body fragment.
        const std::string tokens = std::to_string(entry.tokens);
        row.label = Pad(entry.type, kTypeColumnWidth) + "  " + Pad(entry.scope, kScopeColumnWidth) +
                    "  " + std::string(kTokensColumnWidth - std::min(kTokensColumnWidth, tokens.size()), ' ') +
                    tokens + " tok  " + (entry.pinned ? "pin " : "    ") + name + " -- " +
                    client::StripControlChars(entry.error.empty() ? entry.description
                                                                  : "unreadable: " + entry.error);
        if (!entry.preview.empty()) row.label += "  · " + client::StripControlChars(entry.preview);
        rows.push_back(std::move(row));
    }
    return rows;
}

std::string ListTitle(const Listing& listing) {
    std::string title = "memory · " + std::to_string(listing.used) + " / " +
                        std::to_string(listing.total) + " tokens";
    if (listing.used > listing.total) title += " (over budget)";
    return title;
}

std::string ListNote(const Listing& listing) {
    std::string note;
    if (listing.project_root.empty()) {
        note = "no project: global entries only";
    } else if (!listing.project_trusted) {
        note = "project not trusted: " + std::to_string(listing.untrusted_entries) +
               " entries not loaded (/trust-directory)";
    }
    if (listing.not_loaded > 0) {
        note += (note.empty() ? "" : " · ") + std::to_string(listing.not_loaded) +
                " more not loaded (too many to read)";
    }
    return note;
}

}  // namespace minimal::memory_view
