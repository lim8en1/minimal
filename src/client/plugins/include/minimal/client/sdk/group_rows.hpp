#pragma once

// How a run group reads in a list: the rules the session picker
// (session-view) and `minimal sessions list` share, so the two never tell a
// group's state or identity differently. Display only -- the stored status
// is what scripts (`--json`) and the server see.

#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <ctime>
#include <map>
#include <set>
#include <string>
#include <string_view>
#include <vector>

#include "minimal/client/sdk/policy.hpp"
#include "minimal/common/clock.hpp"

namespace minimal::client {

// A group's status as a list shows it: the stored one, except that a group
// still "running" with no member live is "unfinished". That is a run whose
// tool was interrupted before `minimal group finish`: nothing is working on
// it, and "running" would say otherwise until the server closes it as
// `done`. Nothing here guesses from time; the server owns that close.
inline std::string GroupDisplayStatus(std::string_view stored_status, std::int64_t live_count) {
    if (stored_status == "running" && live_count <= 0) return "unfinished";
    return std::string(stored_status);
}

// When a group started, compactly: "13:42" (local) when it is the same local
// day as `now_unix_ms` (0: the system clock), else the date, "2026-12-27" --
// the form the session rows use past a week. "" for an unknown (<= 0) time.
inline std::string GroupStartedLabel(std::int64_t started_unix_ms, std::int64_t now_unix_ms = 0) {
    if (started_unix_ms <= 0) return {};
    const std::time_t started = common::UnixMillisToTimeT(started_unix_ms);
    const std::time_t now =
        common::UnixMillisToTimeT(now_unix_ms > 0 ? now_unix_ms : common::NowMillis());
    std::tm started_local{};
    std::tm now_local{};
    if (localtime_r(&started, &started_local) == nullptr) return {};
    const bool today = localtime_r(&now, &now_local) != nullptr &&
                       started_local.tm_year == now_local.tm_year &&
                       started_local.tm_yday == now_local.tm_yday;
    char buffer[sizeof("YYYY-MM-DD")];
    // 0: it did not fit (a year past 9999 from a damaged row), and the
    // buffer's contents are unspecified.
    const std::size_t written =
        std::strftime(buffer, sizeof(buffer), today ? "%H:%M" : "%Y-%m-%d", &started_local);
    return std::string(buffer, written);
}

// A short tag that tells apart groups whose labels are the same (every run
// of one tool titled by its request): the id's last characters, lowercased --
// the suffix the server gives a group whose name clashes. "#7k2q". The
// ULID's random tail: two groups of one label sharing it are as unlikely as
// that name suffix clashing again, and the full id is a filter away.
inline std::string GroupIdTag(std::string_view group_id) {
    const std::size_t take = std::min(group_id.size(), kGroupIdTagChars);
    std::string tag(group_id.substr(group_id.size() - take));
    for (char& c : tag) {
        if (c >= 'A' && c <= 'Z') c = static_cast<char>(c - 'A' + 'a');
    }
    return "#" + tag;
}

// The labels that occur more than once in `labels`: the rows that need a tag.
inline std::set<std::string> RepeatedLabels(const std::vector<std::string>& labels) {
    std::map<std::string, int> seen;
    std::set<std::string> repeated;
    for (const auto& label : labels) {
        if (++seen[label] == 2) repeated.insert(label);
    }
    return repeated;
}

}  // namespace minimal::client
