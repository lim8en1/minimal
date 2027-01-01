#include "tool_result_caps.hpp"

#include <algorithm>
#include <variant>

#include "minimal/agent/policy.hpp"
#include "minimal/common/units.hpp"
#include "minimal/tools/tool_output_spill.hpp"

namespace minimal::agent {

std::vector<const llm::ToolUseBlock*> ToolUsesOf(const llm::Message& message) {
    std::vector<const llm::ToolUseBlock*> out;
    for (const auto& block : message.content) {
        if (const auto* use = std::get_if<llm::ToolUseBlock>(&block)) {
            out.push_back(use);
        }
    }
    return out;
}

void CapToolResult(llm::ToolResultBlock& block, std::int64_t max_bytes,
                   tools::ToolOutputSpill* spill) {
    if (max_bytes <= 0) return;
    const auto cap = static_cast<std::size_t>(max_bytes);

    const std::size_t total = ResultTextBytes(block);
    if (total <= cap) return;

    // Taken, not copied: the block is rebuilt below, and an oversized
    // result held twice doubles its peak. One text block (the usual case)
    // moves whole; several are joined, each freed once appended.
    std::string full;
    auto* only = block.content.size() == 1 ? std::get_if<llm::TextBlock>(&block.content.front())
                                           : nullptr;
    if (only != nullptr) {
        full = std::move(only->text);
    } else {
        full.reserve(total);
        for (auto& item : block.content) {
            if (auto* text = std::get_if<llm::TextBlock>(&item)) {
                full += text->text;
                std::string().swap(text->text);
            }
        }
    }
    // Start and end, cut on UTF-8 boundaries: an error or a summary is as
    // likely at the end of a long result as at its start.
    std::string kept =
        spill != nullptr
            ? tools::CapWithSpill(std::move(full), cap, *spill)
            : tools::HeadTail(full, cap) + "\n[Result cut to " + std::to_string(cap) + " of " +
                  std::to_string(total) + " bytes (the start and the end).]";
    block.content.clear();
    block.content.push_back(llm::TextBlock{std::move(kept)});
}

std::size_t ResultTextBytes(const llm::ToolResultBlock& block) {
    std::size_t size = 0;
    for (const auto& item : block.content) {
        if (const auto* text = std::get_if<llm::TextBlock>(&item)) size += text->text.size();
    }
    return size;
}

namespace {

bool MentionsPath(const llm::ToolResultBlock& block, const std::string& path) {
    for (const auto& item : block.content) {
        const auto* text = std::get_if<llm::TextBlock>(&item);
        if (text != nullptr && text->text.find(path) != std::string::npos) return true;
    }
    return false;
}

}  // namespace

tools::ToolOutputSpill ResultSpill(const std::filesystem::path& project_root,
                                   const std::string& session_id,
                                   const llm::ToolResultBlock& block) {
    if (block.tool_use_id.empty()) return tools::ToolOutputSpill(project_root, session_id, "");
    // Adopted only when the text names it, not merely when it exists: a file
    // left by an earlier call that reused the id is not this result's.
    tools::ToolOutputSpill own(project_root, session_id, block.tool_use_id + ".txt");
    if (MentionsPath(block, own.RelativePath()) && own.AdoptExisting()) return own;
    tools::ToolOutputSpill cut(project_root, session_id, block.tool_use_id + ".result.txt");
    if (MentionsPath(block, cut.RelativePath())) cut.AdoptExisting();
    return cut;
}

std::size_t FitRoundResults(
    std::vector<llm::ContentBlock>& results, std::int64_t room_bytes,
    const std::function<tools::ToolOutputSpill(const llm::ToolResultBlock&)>& spill_for) {
    std::vector<llm::ToolResultBlock*> blocks;
    std::vector<std::size_t> sizes;
    std::size_t total = 0;
    for (auto& block : results) {
        if (auto* result = std::get_if<llm::ToolResultBlock>(&block)) {
            blocks.push_back(result);
            sizes.push_back(ResultTextBytes(*result));
            total += sizes.back();
        }
    }
    const auto room = static_cast<std::size_t>(std::max<std::int64_t>(room_bytes, 0));
    if (blocks.empty() || total <= room) return 0;

    // Water-filling: the smallest results keep everything while they fit
    // under an even split of what is left; the rest share the remainder.
    std::vector<std::size_t> sorted = sizes;
    std::sort(sorted.begin(), sorted.end());
    std::size_t remaining = room;
    std::size_t share = 0;
    for (std::size_t i = 0; i < sorted.size(); ++i) {
        const std::size_t even = remaining / (sorted.size() - i);
        if (sorted[i] > even) {
            share = even;
            break;
        }
        remaining -= sorted[i];
    }
    const auto cap = std::max<std::size_t>(share, static_cast<std::size_t>(kMinFittedResultBytes));

    std::size_t cut = 0;
    for (std::size_t i = 0; i < blocks.size(); ++i) {
        if (sizes[i] <= cap) continue;
        // The per-call ceiling or the tool may have saved the full text
        // already: ResultSpill points at that file rather than overwrite it
        // with this cut-down copy.
        tools::ToolOutputSpill spill = spill_for(*blocks[i]);
        CapToolResult(*blocks[i], static_cast<std::int64_t>(cap), &spill);
        ++cut;
    }
    return cut;
}

std::size_t CapToolDisplay(llm::ToolResultBlock& block, std::int64_t max_bytes) {
    if (max_bytes <= 0 || block.display.is_null()) return 0;
    const std::size_t size =
        block.display.dump(-1, ' ', false, nlohmann::json::error_handler_t::replace).size();
    if (size <= static_cast<std::size_t>(max_bytes)) return 0;
    block.display = nullptr;
    return size;
}

std::optional<int> FitOutputCap(std::optional<int> cap, std::optional<std::int64_t> window,
                                std::int64_t input_tokens) {
    if (!cap || !window || *window <= 0) return cap;
    const std::int64_t margin =
        std::max(kOutputCapMinMarginTokens, common::PercentOf(*window, kOutputCapMarginPercent));
    const std::int64_t room = std::max(kOutputCapFloorTokens, *window - input_tokens - margin);
    return static_cast<int>(std::min<std::int64_t>(*cap, room));
}

bool FitsWindow(std::optional<std::int64_t> window, std::int64_t input_tokens) {
    if (!window || *window <= 0) return true;
    const std::int64_t margin =
        std::max(kOutputCapMinMarginTokens, common::PercentOf(*window, kOutputCapMarginPercent));
    return input_tokens + margin + kOutputCapFloorTokens <= *window;
}

bool ElideLargestToolResult(std::vector<llm::Message>& history) {
    llm::ToolResultBlock* largest = nullptr;
    std::size_t largest_size = 0;
    for (auto& message : history) {
        for (auto& block : message.content) {
            auto* result = std::get_if<llm::ToolResultBlock>(&block);
            if (result == nullptr) continue;
            std::size_t size = 0;
            for (const auto& item : result->content) {
                if (const auto* text = std::get_if<llm::TextBlock>(&item)) size += text->text.size();
            }
            if (size > largest_size) {
                largest_size = size;
                largest = result;
            }
        }
    }
    if (largest == nullptr || static_cast<std::int64_t>(largest_size) <= kElisionMinBytes) {
        return false;
    }
    CapToolResult(*largest, kElisionTargetBytes);
    largest->display = nullptr;   // it described the full result, not the stub
    return true;
}

}  // namespace minimal::agent
