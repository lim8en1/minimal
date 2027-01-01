#include "minimal/llm/token_counter.hpp"

namespace minimal::llm {

bool TokenCounterRegistry::Register(std::string name, std::shared_ptr<TokenCounter> counter) {
    if (!counter) return false;
    return AttributedRegistry::Register(std::move(name), std::move(counter));
}

std::shared_ptr<TokenCounter> TokenCounterRegistry::Find(std::string_view name) const {
    const auto* entry = FindEntry(name);
    return entry == nullptr ? nullptr : *entry;
}

}  // namespace minimal::llm
