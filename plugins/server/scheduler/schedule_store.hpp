#pragma once

// The schedules as plugin storage keeps them, so they survive a restart: one
// row per schedule ("schedule/<id>", its JSON) and the next id ("next_id").
// Without storage (a host that offers none) nothing persists, and the
// schedules live as long as the process.

#include <cstdint>
#include <string>
#include <vector>

#include "minimal/common/logger.hpp"
#include "schedule.hpp"

namespace minimal::plugins {
class PluginStorage;
}

namespace minimal::scheduler {

class ScheduleStore {
public:
    // Borrowed; process lifetime. Null: nothing persists.
    explicit ScheduleStore(plugins::PluginStorage* storage) : storage_(storage) {}

    struct Loaded {
        std::vector<Schedule> schedules;
        std::uint64_t next_id = 1;
    };
    // Every stored schedule. A row that does not read as one is dropped from
    // the store with a log line: nothing could ever fire it.
    Loaded Load(common::Logger& logger);

    // Each throws on a storage failure.
    void Put(const Schedule& schedule);
    void Remove(const std::string& id);
    void SetNextId(std::uint64_t next_id);

    bool persistent() const { return storage_ != nullptr; }

private:
    plugins::PluginStorage* storage_;
};

}  // namespace minimal::scheduler
