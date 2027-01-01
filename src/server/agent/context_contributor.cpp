#include "minimal/agent/context_contributor.hpp"

#include <algorithm>
#include <exception>
#include <string_view>
#include <utility>

#include "minimal/common/utf8.hpp"

namespace minimal::agent {

ContextContributorRegistry::ContextContributorRegistry(common::Logger& logger)
    : logger_(logger) {}

void ContextContributorRegistry::SetAttribution(std::string plugin_name) {
    std::lock_guard<std::mutex> lock(mutex_);
    attribution_ = std::move(plugin_name);
}

void ContextContributorRegistry::ClearAttribution() {
    std::lock_guard<std::mutex> lock(mutex_);
    attribution_.clear();
}

void ContextContributorRegistry::Register(std::shared_ptr<ContextContributor> contributor) {
    if (contributor == nullptr) return;
    std::lock_guard<std::mutex> lock(mutex_);
    entries_.push_back({attribution_.empty() ? "core" : attribution_, std::move(contributor)});
}

void ContextContributorRegistry::RemoveByAttribution(std::string plugin_name) {
    std::lock_guard<std::mutex> lock(mutex_);
    std::erase_if(entries_, [&](const Entry& entry) { return entry.plugin == plugin_name; });
}

std::size_t ContextContributorRegistry::CountOwnedBy(const std::string& plugin_name) const {
    std::lock_guard<std::mutex> lock(mutex_);
    return static_cast<std::size_t>(std::count_if(
        entries_.begin(), entries_.end(),
        [&](const Entry& entry) { return entry.plugin == plugin_name; }));
}

std::size_t ContextContributorRegistry::count() const {
    std::lock_guard<std::mutex> lock(mutex_);
    return entries_.size();
}

void ContextContributorRegistry::Configure(ContextContributorSettings settings) {
    std::lock_guard<std::mutex> lock(mutex_);
    settings_ = std::move(settings);
}

std::vector<RenderedContextSection> ContextContributorRegistry::RenderSections(
    const ContextRequest& request, const ContextContributorSelection& selection,
    const config::PresetStates* states) const {
    // Snapshot under the lock, call outside it: a contributor is plugin code
    // and may take its own locks; holding ours across it would serialize every
    // session creation behind the slowest contributor for no benefit.
    std::vector<Entry> entries;
    ContextContributorSettings settings;
    {
        std::lock_guard<std::mutex> lock(mutex_);
        entries = entries_;
        settings = settings_;
    }

    // Not fatal: a preset may name a plugin this server does not run, and
    // still means the rest of its list.
    const auto warn_unknown = [&](const std::vector<std::string>& names) {
        for (const auto& name : names) {
            const bool known = std::any_of(entries.begin(), entries.end(),
                                           [&](const Entry& entry) { return entry.plugin == name; });
            if (!known) {
                logger_.warn("session {}: preset '{}' names context contributor '{}', which no "
                             "running plugin registered",
                             request.session_id, request.preset_name, name);
            }
        }
    };
    if (selection.enable) warn_unknown(*selection.enable);
    warn_unknown(selection.disable);

    std::vector<RenderedContextSection> out;
    // One copy, its cap set per contributor (ContextRequest::section_max_bytes).
    ContextRequest asked = request;
    for (const auto& entry : entries) {
        if (!selection.Allows(entry.plugin)) continue;
        std::optional<ContextSection> section;
        std::int64_t cap = settings.max_bytes_per_section;
        int priority = kDefaultContextPriority;
        // Every call into the contributor is plugin code, the getters too.
        try {
            cap = entry.contributor->max_bytes().value_or(settings.max_bytes_per_section);
            asked.section_max_bytes = cap;
            asked.preset_state =
                states != nullptr ? config::PresetStateOf(*states, entry.plugin) : nullptr;
            section = entry.contributor->Contribute(asked);
            if (!section || section->body.empty()) continue;
            priority = entry.contributor->priority();
        } catch (const std::exception& error) {
            logger_.warn("session {}: context contributor from '{}' threw; skipped: {}",
                         request.session_id, entry.plugin, error.what());
            continue;
        } catch (...) {
            logger_.warn("session {}: context contributor from '{}' threw; skipped",
                         request.session_id, entry.plugin);
            continue;
        }

        CapBody(*section, cap, request.session_id, entry.plugin);
        out.push_back({priority, RenderContextSection(*section)});
    }
    return out;
}

RenderedContextSection ContextContributorRegistry::RenderCoreSection(
    int priority, ContextSection section, const std::string& session_id) const {
    std::int64_t cap = 0;
    {
        std::lock_guard<std::mutex> lock(mutex_);
        cap = settings_.max_bytes_per_section;
    }
    CapBody(section, cap, session_id, "core");
    return {priority, RenderContextSection(section)};
}

void ContextContributorRegistry::CapBody(ContextSection& section, std::int64_t cap,
                                         const std::string& session_id,
                                         const std::string& owner) const {
    if (cap <= 0 || section.body.size() <= static_cast<std::size_t>(cap)) return;
    logger_.warn("session {}: context section '{}' from '{}' is {} bytes; cut to {}", session_id,
                 section.title, owner, section.body.size(), cap);
    section.body = common::TruncateUtf8Bytes(section.body, static_cast<std::size_t>(cap)) +
                   "\n[... section truncated]";
}

std::string ContextContributorRegistry::Render(const ContextRequest& request,
                                              const ContextContributorSelection& selection,
                                              const config::PresetStates* states) const {
    return JoinContextSections(RenderSections(request, selection, states));
}

std::string JoinContextSections(std::vector<RenderedContextSection> sections) {
    std::stable_sort(sections.begin(), sections.end(),
                     [](const RenderedContextSection& a, const RenderedContextSection& b) {
                         return a.priority < b.priority;
                     });
    // Reserved up front: sections run to hundreds of KB (AGENTS.md, memory),
    // and growing `out` by appends re-copied everything joined so far.
    constexpr std::string_view kBetween = "\n\n";
    std::size_t total = 0;
    for (const auto& section : sections) total += section.text.size() + kBetween.size();
    std::string out;
    out.reserve(total);
    for (const auto& section : sections) {
        if (section.text.empty()) continue;
        if (!out.empty()) out += kBetween;
        out += section.text;
    }
    return out;
}

}  // namespace minimal::agent
