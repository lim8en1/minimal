#pragma once

#include <memory>

#include "search_settings.hpp"
#include "minimal/tools/tool.hpp"

namespace minimal::tools_search {

// grep: the matching lines, with optional context. head_limit and offset
// count output lines.
std::unique_ptr<tools::Tool> MakeGrepTool(LiveSearchSettings live);
std::unique_ptr<tools::Tool> MakeGrepTool(SearchSettings settings);  // fixed (tests)

// grep_files: the files that match, `path:N` each. head_limit and offset
// count files.
std::unique_ptr<tools::Tool> MakeGrepFilesTool(LiveSearchSettings live);
std::unique_ptr<tools::Tool> MakeGrepFilesTool(SearchSettings settings);  // fixed (tests)

}  // namespace minimal::tools_search
