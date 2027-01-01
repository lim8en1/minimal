#include "minimal/client/config_file_io.hpp"

#include <utility>

#include "minimal/common/atomic_write.hpp"
#include "minimal/common/logger.hpp"
#include "minimal/common/read_file.hpp"

namespace minimal::client {

bool TryReadConfigFile(const std::filesystem::path& path, std::string* out, std::size_t max_bytes) {
    // Not an istreambuf_iterator read: a read error mid-file ends that read
    // exactly like end of file, so a failed read came back "successful" and
    // truncated -- the empty-file mistake this function exists to prevent.
    auto read = common::ReadFile(path, max_bytes);
    if (!read.ok()) return false;
    *out = std::move(read.contents);
    return true;
}

bool WriteConfigFileAtomic(const std::filesystem::path& path, std::string_view contents) {
    // The shared writer: a same-directory temp file, fsync, rename -- and a
    // unique temp name, so two clients saving at once cannot collide.
    // The writer's reason, logged here: the caller's own warning says only
    // what was not saved.
    const auto outcome = common::write_file(path, contents);
    if (!outcome.ok) common::DefaultLogger().warn("{}: {}", path.string(), outcome.error);
    return outcome.ok;
}

}  // namespace minimal::client
