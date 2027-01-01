#pragma once

// A component rebuilt from scratch whenever it is marked stale -- a view
// that reads the host afresh on every open (OnShow marks it; the build reads
// HostUi and makes a new widget, filter and cursor reset). The rebuild
// happens at the start of the next render or event, never mid-frame: ftxui
// asks ActiveChild() while drawing, and freeing the child being drawn there
// would leave the frame writing into freed memory.

#include <atomic>
#include <exception>
#include <functional>
#include <memory>
#include <utility>

#include <ftxui/component/component.hpp>
#include <ftxui/component/component_base.hpp>

#include "minimal/client/sdk/widget_types.hpp"
#include "minimal/common/logger.hpp"

namespace minimal::client {

class RebuildingComponent final : public ftxui::ComponentBase, public EscapeAware {
public:
    // `stale` starts true in the usual case: the first frame builds.
    // `wants_escape` (optional): claims Escape while it says so -- a nested
    // step's "cancel" (a confirmation), which would otherwise close the whole
    // view (the host owns Escape for a plugin modal).
    RebuildingComponent(std::shared_ptr<std::atomic<bool>> stale,
                        std::function<ftxui::Component()> build,
                        std::function<bool()> wants_escape = {})
        : stale_(std::move(stale)), build_(std::move(build)), wants_escape_(std::move(wants_escape)) {}

    // Its own claim, or the built child's: a kit menu claims Escape while a
    // filter is typed, and wrapped here the host never asked it. Not a stale
    // child's: the rebuild comes first, and the claim was the old filter's.
    bool WantsEscape() const override {
        if (wants_escape_ && wants_escape_()) return true;
        if (stale_->load()) return false;
        const auto* inner = dynamic_cast<const EscapeAware*>(child_.get());
        return inner != nullptr && inner->WantsEscape();
    }

private:
    // One exchange takes the mark: a worker marking it again from here on
    // (data landing mid-build) is the next frame's rebuild, never erased. A
    // build that throws leaves the mark set and the old child in place, so
    // the next frame tries again.
    void Sync() {
        const bool stale = stale_->exchange(false);
        // `built_`, not `child_`: a build that made nothing is built too, and
        // is not run again until marked.
        if (built_ && !stale) return;
        ftxui::Component next;
        try {
            next = build_();
        } catch (...) {
            stale_->store(true);
            throw;
        }
        built_ = true;
        failing_ = false;
        if (child_) DetachAllChildren();
        child_ = std::move(next);
        if (child_) Add(child_);   // a null build draws nothing and takes no keys
    }
    ftxui::Element OnRender() override {
        // Kept in here: a throw out of a render leaves FTXUI's re-entry latch
        // set, and no later frame would run this again. The old child draws;
        // the mark stands, so the next frame (or event) tries again. Logged
        // once per run of failures, not per frame.
        try {
            Sync();
        } catch (const std::exception& error) {
            if (!failing_) {
                minimal::common::DefaultLogger().warn("a view's rebuild threw: {}", error.what());
            }
            failing_ = true;
        } catch (...) {
            if (!failing_) minimal::common::DefaultLogger().warn("a view's rebuild threw");
            failing_ = true;
        }
        return child_ ? child_->Render() : ftxui::emptyElement();
    }
    bool OnEvent(ftxui::Event event) override {
        Sync();
        const ftxui::Component target = child_;  // a callback may mark it stale
        return target != nullptr && target->OnEvent(std::move(event));
    }
    bool Focusable() const override { return true; }
    ftxui::Component ActiveChild() override { return child_; }  // no side effects

    std::shared_ptr<std::atomic<bool>> stale_;
    std::function<ftxui::Component()> build_;
    std::function<bool()> wants_escape_;
    ftxui::Component child_;
    bool built_ = false;     // a build has returned (null included)
    bool failing_ = false;   // the last render's build threw (logged)
};

}  // namespace minimal::client
