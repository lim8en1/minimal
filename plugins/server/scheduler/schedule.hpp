#pragma once

// One scheduled prompt, as the scheduler keeps it and stores it.

#include <cstdint>
#include <optional>
#include <string>

#include <nlohmann/json.hpp>

namespace minimal::scheduler {

struct Schedule {
    std::string id;          // "sch-<n>", never reused
    std::string session_id;  // the session that set it, and that it fires into
    std::string prompt;
    std::string cron;        // the expression of a recurring schedule; "" once
    std::int64_t created_ms = 0;
    std::int64_t due_ms = 0;  // the next run, Unix-epoch milliseconds

    bool recurring() const { return !cron.empty(); }
};

nlohmann::json ToJson(const Schedule& schedule);
// nullopt for a record that is not a schedule (a hand edit, a newer shape).
std::optional<Schedule> ScheduleFromJson(const nlohmann::json& json);

// The prompt's first line, cut to kListedPromptChars, for one-line listings.
std::string PromptPreview(const std::string& prompt);

// How a listing names when and how often: "at 2027-01-15 09:30, once" or
// "next 2027-01-15 09:30, cron \"30 9 * * 1-5\"".
std::string WhenLine(const Schedule& schedule);

}  // namespace minimal::scheduler
