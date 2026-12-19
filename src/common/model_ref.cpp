#include "minimal/common/model_ref.hpp"

#include "minimal/common/utf8.hpp"

namespace minimal::common {
namespace {

// ASCII whitespace only: under a non-C LC_CTYPE, isspace() is true for some
// high bytes (0xA0 in Latin-1) that are pieces of a UTF-8 character, and
// trimming one would change the model id.
std::string_view Trim(std::string_view text) {
    std::size_t begin = 0;
    std::size_t end = text.size();
    while (begin < end && IsAsciiSpace(text[begin])) ++begin;
    while (end > begin && IsAsciiSpace(text[end - 1])) --end;
    return text.substr(begin, end - begin);
}

}  // namespace

std::optional<ModelRef> SplitModelRef(std::string_view text) {
    text = Trim(text);
    const auto slash = text.find('/');
    if (slash == std::string_view::npos || slash == 0 || slash + 1 == text.size()) {
        return std::nullopt;
    }
    return ModelRef{std::string(Trim(text.substr(0, slash))),
                    std::string(Trim(text.substr(slash + 1)))};
}

}  // namespace minimal::common
