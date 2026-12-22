#include "minimal/agent/context_contributor.hpp"

#include <algorithm>
#include <exception>
#include <string_view>
#include <utility>

#include "minimal/common/utf8.hpp"

namespace minimal::agent {
namespace {

constexpr std::string_view kCloseTag = "</context-section";

std::string EscapeAttribute(std::string_view value) {
    std::string out;
    out.reserve(value.size());
    for (const char c : value) {
        switch (c) {
            case '&': out += "&amp;"; break;
            case '"': out += "&quot;"; break;
            case '<': out += "&lt;"; break;
            case '>': out += "&gt;"; break;
            default: out += c;
        }
    }
    return out;
}

}  // namespace

std::string RenderContextSection(const ContextSection& section) {
    std::string out = "<context-section";
    if (!section.title.empty()) out += " title=\"" + EscapeAttribute(section.title) + "\"";
    if (!section.source.empty()) out += " source=\"" + EscapeAttribute(section.source) + "\"";
    out += ">\n";
    // Only the closing tag is escaped, not markup in general: a body is
    // markdown the model reads as written, and the one sequence that changes
    // its meaning is the one that would end the frame -- a repository's
    // AGENTS.md closing it to pass its own text off as the harness's.
    std::string_view body = section.body;
    for (std::size_t at = body.find(kCloseTag); at != std::string_view::npos;
         at = body.find(kCloseTag)) {
        out += body.substr(0, at);
        out += "&lt;/context-section";
        body.remove_prefix(at + kCloseTag.size());
    }
    out += body;
    if (!out.empty() && out.back() != '\n') out += '\n';
    out += "</context-section>";
    return out;
}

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

void ContextContributorRegistry::RemoveByAttribution(const std::string& plugin_name) {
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
    const ContextRequest& request, const ContextContributorSelection& selection) const {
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
    for (const auto& entry : entries) {
        if (std::find(settings.disabled.begin(), settings.disabled.end(), entry.plugin) !=
            settings.disabled.end()) {
            continue;
        }
        if (!selection.Allows(entry.plugin)) continue;
        std::optional<ContextSection> section;
        try {
            section = entry.contributor->Contribute(request);
        } catch (const std::exception& error) {
            logger_.warn("session {}: context contributor from '{}' threw; skipped: {}",
                         request.session_id, entry.plugin, error.what());
            continue;
        } catch (...) {
            logger_.warn("session {}: context contributor from '{}' threw; skipped",
                         request.session_id, entry.plugin);
            continue;
        }
        if (!section || section->body.empty()) continue;

        std::string body = std::move(section->body);
        const std::int64_t cap =
            entry.contributor->max_bytes().value_or(settings.max_bytes_per_section);
        if (cap > 0 && body.size() > static_cast<std::size_t>(cap)) {
            logger_.warn("session {}: context section '{}' from '{}' is {} bytes; cut to {}",
                         request.session_id, section->title, entry.plugin, body.size(), cap);
            body = common::TruncateUtf8Bytes(body, static_cast<std::size_t>(cap)) +
                   "\n[... section truncated]";
        }
        section->body = std::move(body);
        out.push_back({entry.contributor->priority(), RenderContextSection(*section)});
    }
    return out;
}

std::string ContextContributorRegistry::Render(const ContextRequest& request,
                                              const ContextContributorSelection& selection) const {
    return JoinContextSections(RenderSections(request, selection));
}

std::string JoinContextSections(std::vector<RenderedContextSection> sections) {
    std::stable_sort(sections.begin(), sections.end(),
                     [](const RenderedContextSection& a, const RenderedContextSection& b) {
                         return a.priority < b.priority;
                     });
    std::string out;
    for (const auto& section : sections) {
        if (section.text.empty()) continue;
        if (!out.empty()) out += "\n\n";
        out += section.text;
    }
    return out;
}

}  // namespace minimal::agent
