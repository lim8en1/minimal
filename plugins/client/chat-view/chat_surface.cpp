#include "chat_surface.hpp"

#include <algorithm>
#include <charconv>
#include <chrono>
#include <cstdint>
#include <functional>
#include <utility>

#include <ftxui/component/event.hpp>
#include <ftxui/component/mouse.hpp>

#include "code_blocks.hpp"
#include "minimal/client/sdk/utf8.hpp"
#include "minimal/common/config_reader.hpp"
#include "minimal/common/logger.hpp"
#include "minimal/common/plugin_config_label.hpp"

namespace minimal::client::chat_view {

namespace {

constexpr const char* kFoldThinkingKey = "fold_thinking";
constexpr const char* kFoldToolsKey = "fold_tools";
// Saved beside each toggle: the configured value it was made over.
constexpr const char* kConfiguredSuffix = ".configured";

const char* FoldName(int fold) {
    return fold == kFoldCollapsed ? "collapsed" : fold == kFoldExpanded ? "expanded" : "auto";
}

std::optional<int> FoldFrom(const std::string& name) {
    if (name == "auto") return kFoldDefaultAuto;
    if (name == "expanded") return kFoldExpanded;
    if (name == "collapsed") return kFoldCollapsed;
    return std::nullopt;
}

}  // namespace

SurfaceConfig ParseSurfaceConfig(const nlohmann::json& config) {
    SurfaceConfig out;
    minimal::config::Reader reader(
        config, minimal::common::PluginConfigLabel(minimal::common::kClientPluginConfigDirName,
                                                   "chat-view"));
    for (const auto& [key, field] : {std::pair{kFoldThinkingKey, &out.fold_thinking},
                                     std::pair{kFoldToolsKey, &out.fold_tools}}) {
        // Reader's own enum: its location, its wording, and the recorded
        // choices /config offers -- the same as every other plugin's.
        *field = *FoldFrom(reader.Enum(key, "auto", {"auto", "expanded", "collapsed"}));
    }
    reader.Finish();
    return out;
}

// --- Surface --------------------------------------------------------------------

Surface::Surface(SurfaceConfig config, plugins::HostUi* ui, std::shared_ptr<SurfaceLink> link,
                 CopyFn copy)
    : ui_(ui),
      copy_(copy ? std::move(copy)
                 : CopyFn([ui](const std::string& text) { return CopyToClipboard(text, ui); })),
      link_(std::move(link)),
      config_(config),
      fold_thinking_(config.fold_thinking),
      fold_tools_(config.fold_tools) {
    if (link_) link_->surface = this;
}

void Surface::LoadSavedFolds() const {
    if (folds_loaded_) return;
    folds_loaded_ = true;
    // A toggle saved last session wins over the configured start -- while
    // the configuration is still the one it was made over. A config edited
    // since (here or in /config) wins: two sources of truth, and the newer
    // one decides, instead of a state file nobody knows of overriding the
    // config forever.
    const nlohmann::json state = ui_ != nullptr ? ui_->LoadState() : nlohmann::json();
    if (!state.is_object()) return;
    // A value of another type (a hand-edited state file) is no saved fold:
    // value() would throw out of the pane's construction.
    const auto string_at = [&state](const std::string& key) {
        const auto it = state.find(key);
        return it != state.end() && it->is_string() ? it->get<std::string>() : std::string();
    };
    const auto restore = [&string_at](const char* key, int configured, int& fold) {
        if (string_at(std::string(key) + kConfiguredSuffix) != FoldName(configured)) return;
        if (const auto saved = FoldFrom(string_at(key))) fold = *saved;
    };
    restore(kFoldThinkingKey, config_.fold_thinking, fold_thinking_);
    restore(kFoldToolsKey, config_.fold_tools, fold_tools_);
}

Surface::~Surface() {
    if (link_ && link_->surface == this) link_->surface = nullptr;
}

std::vector<plugins::DeclaredAction> Surface::Actions() const {
    return {
        // Not ctrl+up/down: macOS takes those systemwide. alt+shift+k/j pair
        // with the row cursor's alt+k/j as their coarser variant. Not
        // ctrl+alt+j: that is ESC LF, one of alt+enter's (prompt.newline)
        // encodings, so it scrolled instead of inserting a newline.
        {"chat.scroll_up", "alt+shift+k", "scroll up"},
        {"chat.scroll_down", "alt+shift+j", "scroll down"},
        // Not "end": global keys run before the editor, which needs End.
        // PageDown pairs with chat.load_older's PageUp.
        {"chat.scroll_bottom", "pagedown", "jump to the newest message"},
        // Not shift+up/down: no distinct encoding; alt+j/k are.
        {"chat.row_up", "alt+k", "row cursor up"},
        {"chat.row_down", "alt+j", "row cursor down"},
        {"chat.toggle_collapse", "alt+c", "expand / collapse the row"},
        {"chat.toggle_collapse_all", "ctrl+alt+c", "expand / collapse every row"},
        // The fold preferences: kept across restarts (the plugin's state).
        {"chat.toggle_thinking_fold", "ctrl+alt+t", "auto-fold / unfold thinking rows"},
        {"chat.toggle_tool_fold", "ctrl+alt+o", "auto-fold / unfold tool rows"},
        {"chat.toggle_timestamps", "alt+t", "show / hide timestamps"},
        // y for yank. No cursor: the newest reply, the copy wanted most.
        {"chat.copy", "alt+y", "copy the focused row (or the newest reply)"},
        {"chat.copy_code", "ctrl+alt+y", "copy a code block of it (again: the next)"},
    };
}

std::unique_ptr<plugins::ChatPane> Surface::Make(plugins::ChatHost& host, const std::string& tab_id,
                                                 const Theme& theme) {
    return std::make_unique<Pane>(*this, host, tab_id, theme);
}

void Surface::Attach(Pane* pane) { panes_.push_back(pane); }

void Surface::Detach(Pane* pane) { std::erase(panes_, pane); }

void Surface::ShowOnly(const std::string& view_id) {
    for (Pane* pane : panes_) {
        if (pane->tab_id() != view_id) pane->Hide();
    }
}

Pane* Surface::PaneFor(const std::string& tab_id) const {
    for (Pane* pane : panes_) {
        if (pane->tab_id() == tab_id) return pane;
    }
    return nullptr;
}

void Surface::ToggleFold(Pane& origin, bool thinking) {
    // A preference for every tab: the toggled tab decides the value (from
    // what IT shows), every other tab takes that value, tabs opened later
    // start from it, and it is kept for the next launch. Each tab flipping
    // on its own disagreed whenever their collapse-all differed -- and the
    // last tab's answer was the one saved and announced.
    const int next =
        thinking ? origin.view().ToggleThinkingFold() : origin.view().ToggleToolFold();
    for (Pane* pane : panes_) {
        if (pane == &origin) continue;
        if (thinking) {
            pane->view().SetThinkingFold(next);
        } else {
            pane->view().SetToolFold(next);
        }
    }
    LoadSavedFolds();   // the other fold's saved value is written back below
    (thinking ? fold_thinking_ : fold_tools_) = next;
    const bool saved = ui_ != nullptr &&
                       ui_->SaveState(
                           {{kFoldThinkingKey, FoldName(fold_thinking_)},
                            {std::string(kFoldThinkingKey) + kConfiguredSuffix,
                             FoldName(config_.fold_thinking)},
                            {kFoldToolsKey, FoldName(fold_tools_)},
                            {std::string(kFoldToolsKey) + kConfiguredSuffix,
                             FoldName(config_.fold_tools)}});
    origin.Notice(std::string(thinking ? "thinking rows: " : "tool rows: ") +
                  (next == kFoldCollapsed ? "collapsed" : "expanded") +
                  (saved ? " (saved)" : " -- NOT saved for the next start"));
}

// --- Pane -----------------------------------------------------------------------

Pane::Pane(Surface& surface, plugins::ChatHost& host, std::string tab_id, const Theme& theme)
    : surface_(surface),
      host_(host),
      tab_id_(std::move(tab_id)),
      theme_(theme),
      view_(theme, host.MessageRenderers(), host.ToolRenderers(), host.DisplayRenderers(),
            host.KeyFor("chat.toggle_collapse"), host.KeyFor("chat.load_older")) {
    view_.SetFoldDefaults(surface_.fold_thinking(), surface_.fold_tools());
    // Click-to-cancel for a QUEUED message row of this tab.
    view_.SetCancelPendingHandler(
        [this](std::uint64_t turn_id) { host_.CancelQueued(tab_id_, turn_id); });
    surface_.Attach(this);
}

Pane::~Pane() { surface_.Detach(this); }

void Pane::Notice(const std::string& text) { host_.Notice(tab_id_, text); }

void Pane::Copy(const std::optional<ChatView::CopySource>& source, const std::string& missing,
                const std::string& hint) {
    if (!source) {
        Notice(missing);
        return;
    }
    const std::string& text = source->text;
    std::size_t lines = static_cast<std::size_t>(std::count(text.begin(), text.end(), '\n'));
    if (!text.empty() && text.back() != '\n') ++lines;
    const std::string what =
        "the " + source->what + " (" + std::to_string(lines) + (lines == 1 ? " line)" : " lines)");
    using Route = ClipboardResult::Route;
    const ClipboardResult outcome = surface_.Copy(text);
    switch (outcome.route) {
        case Route::kCommand:
            Notice("copied " + what + hint);
            break;
        case Route::kTerminal:
            // Nothing confirms it: say where it went, so a terminal that
            // ignores OSC 52 is recognisable as the reason.
            Notice("sent " + what + " to the terminal's clipboard (OSC 52) -- unconfirmed: "
                   "some terminals ignore it" + hint);
            break;
        case Route::kFailed:
            Notice("could not copy " + what + ": " + outcome.detail);
            break;
    }
}

void Pane::CopyCode(std::optional<std::size_t> number) {
    const auto source = view_.FocusedCopySource();
    if (!source) {
        Notice("nothing to copy code from here");
        return;
    }
    const std::vector<CodeBlock> blocks = FencedCodeBlocks(source->text);
    if (blocks.empty()) {
        Notice("no code block in the " + source->what);
        return;
    }
    // Pressed again on the same row: the next block, wrapping. Keyed on the
    // row, so a new reply or another row -- even one with the same text --
    // starts at its first, and a reply still streaming (its text grows with
    // every delta) keeps its place. A source with no id is keyed on its text.
    const std::size_t key =
        std::hash<std::string>{}(source->id.empty() ? source->text : source->id);
    std::size_t index = 0;
    if (number) {
        if (*number < 1 || *number > blocks.size()) {
            Notice("the " + source->what + " has " + std::to_string(blocks.size()) +
                   (blocks.size() == 1 ? " code block" : " code blocks"));
            return;
        }
        index = *number - 1;
    } else if (code_cycle_ && code_cycle_->first == key) {
        index = (code_cycle_->second + 1) % blocks.size();
    }
    code_cycle_ = {key, index};
    const CodeBlock& block = blocks[index];
    std::string what = "code block";
    if (blocks.size() > 1) {
        what += " " + std::to_string(index + 1) + " of " + std::to_string(blocks.size());
    }
    if (!block.language.empty()) what += ", " + block.language;
    // An empty fence pair: copying it would only wipe the clipboard.
    if (block.code.empty()) {
        Notice("the " + what + " is empty");
        return;
    }
    std::string hint;
    if (blocks.size() > 1 && !number) {
        const std::string key_name = host_.KeyFor("chat.copy_code");
        if (!key_name.empty()) hint = " -- " + key_name + " again: the next";
    }
    Copy(ChatView::CopySource{block.code, what}, "", hint);
}

ftxui::Element BreadcrumbRow(const plugins::MemberPath& path, const Theme& theme) {
    using namespace ftxui;
    const auto label = [&path](std::size_t i, std::size_t columns) {
        const plugins::MemberCrumb& crumb = path[i];
        if (crumb.title.empty()) {
            return i == 0 ? std::string(plugins::kUnnamedSessionLabel)
                          : crumb.session_id.substr(0, kBreadcrumbIdChars);
        }
        return TruncateUtf8Columns(StripControlChars(crumb.title), columns);
    };
    // The way there, root first, muted: one piece that gives way first on a
    // narrow pane, so the shown member -- the place, bold -- stays in view.
    std::string way;
    for (std::size_t i = 0; i + 1 < path.size(); ++i) {
        way += label(i, kBreadcrumbCrumbColumns) + " › ";
    }
    Elements parts{text(" ")};
    if (!way.empty()) parts.push_back(text(way) | color(MutedColor(theme)) | flex_shrink);
    if (!path.empty()) parts.push_back(text(label(path.size() - 1, kBreadcrumbShownColumns)) | bold);
    parts.push_back(filler());
    return hbox(std::move(parts)) | size(HEIGHT, EQUAL, 1);
}

ftxui::Element Pane::Render(const plugins::ChatFrame& frame) {
    using namespace ftxui;
    MaintainStreams(frame);
    // The view wraps its own ScrollRegion (explicit line-offset scrolling);
    // flex is the only outer decoration.
    Element body = view_.Render(frame, streams_) | flex;
    // A member of the unit other than its root: the row above the chat says
    // whose conversation this is, root first.
    if (!frame.breadcrumb.empty()) {
        body = vbox({BreadcrumbRow(frame.breadcrumb, theme_), std::move(body) | flex});
    }
    // Scrolled up (or parked on a row) while the turn is still producing,
    // or after output landed below the viewport: nothing else says so.
    if (!view_.IsScrolledAway() || !(frame.turn_busy || view_.HasUnseenBelow())) return body;
    // The key only when one is bound: an unbound action read " ·  to follow".
    const std::string key = host_.KeyFor("chat.scroll_bottom");
    return vbox({std::move(body),
                 text(" ↓ new output below" + (key.empty() ? "" : " · " + key + " to follow")) |
                     color(theme_.ColorFor("attention"))});
}

void Pane::OnAction(std::string_view action) {
    if (action == "chat.scroll_up") view_.ScrollBy(1);   // toward older
    else if (action == "chat.scroll_down") view_.ScrollBy(-1);
    else if (action == "chat.scroll_bottom") view_.ScrollToBottom();
    else if (action == "chat.row_up") view_.MoveRowFocus(1);   // toward older
    else if (action == "chat.row_down") view_.MoveRowFocus(-1);
    else if (action == "chat.toggle_collapse") view_.ToggleCollapseFocused();
    else if (action == "chat.toggle_collapse_all") view_.ToggleCollapseAll();
    else if (action == "chat.toggle_timestamps") view_.ToggleTimestamps();
    else if (action == "chat.toggle_thinking_fold") surface_.ToggleFold(*this, /*thinking=*/true);
    else if (action == "chat.toggle_tool_fold") surface_.ToggleFold(*this, /*thinking=*/false);
    else if (action == "chat.copy") Copy(view_.FocusedCopySource(), "nothing to copy here");
    else if (action == "chat.copy_code") CopyCode(std::nullopt);
}

bool Pane::OnMouse(const ftxui::Event& event) {
    using ftxui::Mouse;
    ftxui::Event copy = event;   // mouse() is not const-qualified upstream
    const auto& mouse = copy.mouse();
    // Only over the chat: the wheel or a click over a panel, a side view
    // beside it or the editor is theirs -- the row hit-tests below go by the
    // screen row alone.
    if (!view_.ViewportContains(mouse.x, mouse.y)) return false;
    if (mouse.button == Mouse::WheelUp || mouse.button == Mouse::WheelDown) {
        // WheelUp reveals older content. One tick per event: the view turns
        // it into a few lines and gates the momentum flood.
        view_.ScrollWheelBy(mouse.button == Mouse::WheelUp ? 1 : -1);
        // The rows moved under the pointer: a click after this is a first.
        last_click_.reset();
        return true;
    }
    if (mouse.button == Mouse::Left && mouse.motion == Mouse::Pressed) {
        // A queued message row cancels it; a collapsible row toggles.
        if (view_.CancelPendingAt(mouse.y) || view_.ToggleCollapseAt(mouse.y)) {
            last_click_.reset();
            return true;
        }
        // A second click on the same line, soon after a first that did
        // nothing else: copies the row under it.
        const auto now = std::chrono::steady_clock::now();
        const bool second = last_click_ && last_click_->second == mouse.y &&
                            now - last_click_->first <= kDoubleClickWindow;
        if (second) {
            last_click_.reset();   // a third click starts over
            if (auto source = view_.CopySourceAt(mouse.y)) {
                Copy(source, "");
                return true;
            }
            return false;
        }
        // A miss falls through (text selection, the editor).
        last_click_ = {now, mouse.y};
        return false;
    }
    return false;
}

void Pane::OnSubmitted() {
    // The message is about to show at the bottom: follow it, and drop a row
    // cursor left over from browsing.
    view_.ScrollToBottom();
    view_.ClearRowFocus();
}

void Pane::Hide() {
    view_.DropRenderCaches();
    // Whatever the slots had parsed and finalized, a new slot replays from
    // the segment's whole text, and finalizes a block that ended meanwhile.
    std::vector<LiveTextStreamSlot>().swap(streams_);
}

void Pane::MaintainStreams(const plugins::ChatFrame& frame) {
    const auto make_stream = [&] { return host_.Markdown().MakeStream(); };

    // One stream slot per live TEXT segment (track C4), keyed by the
    // segment's stable id (ChatLiveSegment::segment_id) -- NOT its vector
    // index. The old index-aligned vector assumed "segments only ever APPEND
    // within a turn", but three paths REMOVE without bumping turn_seq:
    // LiveTurnBuffer::Retire (a mid-turn page apply), the count cap's
    // trim, and ClearStreamingIfCurrentTurn. The survivors shift down, an
    // index-keyed slot's `seen` watermark then named a DIFFERENT segment,
    // and AppendDelta(text.substr(seen)) spliced the tail of one segment
    // onto another segment's buffered view -- corrupted for the rest of the
    // turn ("random unrelated text" at the end of long thinking blocks;
    // self-healing only because the next turn's turn_seq bump cleared the
    // whole vector). Ids are never reused, and removals are permanent
    // within a turn, so a slot whose id is absent from this pass's snapshot
    // is dead -- the GC below retires it, which also replaces the old
    // wholesale turn-boundary clear.
    std::vector<uint64_t> live_text_ids;
    live_text_ids.reserve(frame.live_segments.size());
    for (const auto& segment : frame.live_segments) {
        if (segment.kind != plugins::ChatLiveSegment::Kind::Text) continue;
        live_text_ids.push_back(segment.segment_id);
        LiveTextStreamSlot* slot = nullptr;
        for (auto& candidate : streams_) {
            if (candidate.segment_id == segment.segment_id) {
                slot = &candidate;
                break;
            }
        }
        if (slot == nullptr) {
            streams_.push_back(
                LiveTextStreamSlot{.segment_id = segment.segment_id});
            slot = &streams_.back();
        }
        // The snapshot's copy-on-publish view (state.hpp LiveTurnSegment) --
        // shared with every other consumer of this segment's current text;
        // only the actively-appending segment republishes per delta.
        const std::string& text = *segment.text;
        // Capped since the last pass: the cap rewrote the text's tail (cut
        // at a UTF-8 boundary, then its marker), which `seen` may reach into
        // -- replayed whole, once, so the marker arrives intact.
        if (segment.text_truncated && !slot->truncated) {
            slot->truncated = true;
            if (slot->seen > 0) {
                slot->view.reset();
                slot->seen = 0;
            }
        }
        // A plugin MarkdownEngine is not trusted to return normally: a
        // throw here used to kill the whole TUI mid-turn. MakeStream()
        // throwing leaves slot.view null -- the guard above naturally
        // retries next pass, since nothing below has consumed `text` yet.
        if (!slot->view) {
            try {
                slot->view = make_stream();
            } catch (const std::exception& error) {
                common::DefaultLogger().warn("markdown engine MakeStream threw: {}",
                                             error.what());
            } catch (...) {
                common::DefaultLogger().warn(
                    "markdown engine MakeStream threw a non-standard exception");
            }
        }
        if (slot->view && text.size() > slot->seen) {
            try {
                slot->view->AppendDelta(std::string_view(text).substr(slot->seen));
                slot->seen = text.size();
                // New text on an ALREADY-finalized segment means a re-arm at
                // the engine level (the engine stream's AppendDelta, track
                // A1) -- mirror that here too, so this segment gets its own
                // fresh authoritative reparse when it next finalizes, exactly
                // like the engine's own re-arm.
                slot->finalized_for_turn = false;
            } catch (const std::exception& error) {
                common::DefaultLogger().warn("markdown stream AppendDelta threw: {}",
                                             error.what());
                // Discard the (possibly now-corrupted) stream rather than
                // keep feeding it every frame; slot.seen resets too, so the
                // fresh stream MakeStream() builds next pass replays the
                // FULL accumulated text from scratch instead of missing the
                // span this call was trying to append.
                slot->view.reset();
                slot->seen = 0;
            } catch (...) {
                common::DefaultLogger().warn(
                    "markdown stream AppendDelta threw a non-standard exception");
                slot->view.reset();
                slot->seen = 0;
            }
        }
    }
    // GC: slots whose segment is gone. Safe against a transient absence
    // because segments never reappear: every removal path (retirement,
    // trim, turn-aware clear) is permanent, and ids are never reused.
    streams_.erase(
        std::remove_if(streams_.begin(), streams_.end(),
                       [&](const LiveTextStreamSlot& slot) {
                           return std::find(live_text_ids.begin(), live_text_ids.end(),
                                            slot.segment_id) == live_text_ids.end();
                       }),
        streams_.end());
    // The authoritative reparse (the engine contract: Finalize replaces
    // artifacts from mid-stream unclosed spans), once per text segment.
    // is_streaming_finalized fires once per BLOCK boundary, and blocks are
    // strictly sequential (never interleaved with each other -- only with
    // tool activity, which is what live_segments itself now records), so it
    // names the LAST text segment in the timeline. A text segment with any
    // segment after it (more text, thinking, a tool call) has ended too: a
    // block that ended while this pane was not drawn missed its flag, so it
    // is finalized here on sight.
    const auto finalize = [](LiveTextStreamSlot& slot) {
        if (!slot.view || slot.finalized_for_turn) return;
        try {
            slot.view->Finalize();
            slot.finalized_for_turn = true;
        } catch (const std::exception& error) {
            common::DefaultLogger().warn("markdown stream Finalize threw: {}", error.what());
            slot.view.reset();
            slot.seen = 0;
        } catch (...) {
            common::DefaultLogger().warn("markdown stream Finalize threw a non-standard exception");
            slot.view.reset();
            slot.seen = 0;
        }
    };
    const plugins::ChatLiveSegment* newest =
        frame.live_segments.empty() ? nullptr : &frame.live_segments.back();
    for (auto& slot : streams_) {
        const bool open = newest != nullptr &&
                          newest->kind == plugins::ChatLiveSegment::Kind::Text &&
                          newest->segment_id == slot.segment_id;
        if (!open || frame.streaming_finalized) finalize(slot);
    }
}

// --- CopyCommand ----------------------------------------------------------------

bool CopyCommand::Run(const std::vector<std::string>& positional, const std::string&) {
    Surface* surface = link_ ? link_->surface : nullptr;
    if (surface == nullptr || focus_ == nullptr) return true;
    const auto tabs = focus_->Tabs();   // focused first
    Pane* pane = tabs.empty() ? nullptr : surface->PaneFor(tabs.front().view_id);
    if (pane == nullptr) return true;   // no frame drawn yet: nothing shown to copy
    if (positional.empty()) {
        pane->Copy(pane->view().FocusedCopySource(), "nothing to copy yet");
        return true;
    }
    const auto number = [](const std::string& arg) -> std::optional<int> {
        int n = 0;
        const auto [end, error] = std::from_chars(arg.data(), arg.data() + arg.size(), n);
        if (error != std::errc() || end != arg.data() + arg.size() || n < 1) return std::nullopt;
        return n;
    };
    const auto usage = [pane] {
        pane->Notice(
            "usage: /copy [N | code [N]] -- the focused row (or newest reply); N: the N-th newest "
            "reply; code: its code blocks in turn, or the N-th");
    };
    if (positional.front() == "code") {
        if (positional.size() == 1) {
            pane->CopyCode(std::nullopt);
        } else if (const auto n = number(positional[1]); n && positional.size() == 2) {
            pane->CopyCode(static_cast<std::size_t>(*n));
        } else {
            usage();
        }
        return true;
    }
    const std::string& arg = positional.front();
    const auto n = number(arg);
    if (positional.size() > 1 || !n) {
        usage();
        return true;
    }
    pane->Copy(pane->view().ReplyCopySource(*n),
               *n == 1 ? "no reply to copy yet" : "there are fewer than " + arg + " replies loaded");
    return true;
}

}  // namespace minimal::client::chat_view
