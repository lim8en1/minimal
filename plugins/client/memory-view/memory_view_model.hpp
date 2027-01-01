#pragma once

// Pure logic for the memory view: decoding the server-side memory plugin's
// "memory.endpoint" answers (plugins/server/memory/memory_endpoint.cpp) and
// building list rows. No FTXUI, no network -- the mcp-view model's shape.

#include <optional>
#include <string>
#include <vector>

#include "minimal/client/sdk/widget_types.hpp"

namespace minimal::memory_view {

struct EntrySummary {
    std::string name;
    std::string type;   // "fact" | "skill"
    std::string scope;  // "project" | "global"
    bool pinned = false;
    int tokens = 0;
    std::string description;
    std::string preview;
    std::string error;  // non-empty: the file does not parse
};

struct Listing {
    int used = 0;
    int total = 0;
    std::string project_root;  // "" = no session: global only
    bool project_trusted = false;
    int untrusted_entries = 0;
    int not_loaded = 0;  // past the server's scan cap: never read
    std::vector<EntrySummary> entries;
};

struct EntryDetail {
    EntrySummary summary;
    std::string body;
    std::string path;
};

// What get and delete address an entry by.
struct EntryKey {
    std::string name;
    std::string type;
    std::string scope;
};

// nullopt: not that shape (or not JSON).
std::optional<Listing> ParseListing(const std::string& json);
std::optional<EntryDetail> ParseEntry(const std::string& json);

// A row's id encodes its key ("type/scope/name"; a name has no '/').
std::string RowId(const EntrySummary& entry);
std::optional<EntryKey> KeyFromRowId(const std::string& id);

// One row per entry, all in the label: "fact   project    12 tok  pin name
// -- description  · preview" (no muted detail). A non-empty filter matches name,
// description, type and scope, case-insensitively. Server order (by name).
std::vector<client::MenuRow> BuildRows(const Listing& listing, const std::string& filter);

// "memory · 1840 / 3000 tokens", over budget said plainly.
std::string ListTitle(const Listing& listing);
// The facts the list cannot show as rows: no session, an untrusted project.
std::string ListNote(const Listing& listing);

}  // namespace minimal::memory_view
