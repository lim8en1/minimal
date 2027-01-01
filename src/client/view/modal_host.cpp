#include "minimal/client/view/modal_host.hpp"

#include <exception>
#include <functional>
#include <memory>
#include <utility>

#include <ftxui/component/component.hpp>
#include <ftxui/component/component_base.hpp>
#include <ftxui/component/event.hpp>
#include <ftxui/dom/elements.hpp>
#include <ftxui/dom/node.hpp>
#include <ftxui/screen/box.hpp>
#include <ftxui/screen/screen.hpp>

#include "minimal/common/logger.hpp"

namespace minimal::client {

namespace {

using namespace ftxui;

// The child as is, the ring of cells just outside its box marked not to
// merge: ftxui joins two neighbouring box-drawing cells only when both may
// merge, so a line running up to the modal stops at its border instead of
// joining it. The modal's own cells keep merging -- a separator inside a
// window still meets the window's sides.
class SealedEdgesNode : public Node {
public:
    explicit SealedEdgesNode(Element child) : Node(unpack(std::move(child))) {}

    void ComputeRequirement() override {
        Node::ComputeRequirement();
        requirement_ = children_[0]->requirement();
    }
    void SetBox(Box box) override {
        Node::SetBox(box);
        children_[0]->SetBox(box);
    }
    void Render(Screen& screen) override {
        Node::Render(screen);
        if (box_.x_min > box_.x_max || box_.y_min > box_.y_max) return;
        const Box ring{box_.x_min - 1, box_.x_max + 1, box_.y_min - 1, box_.y_max + 1};
        const auto seal = [&](int x, int y) {
            // Only cells on the screen: a modal flush with its edge has no
            // ring there.
            if (x < 0 || y < 0 || x >= screen.dimx() || y >= screen.dimy()) return;
            screen.CellAt(x, y).automerge = false;
        };
        for (int x = ring.x_min; x <= ring.x_max; ++x) {
            seal(x, ring.y_min);
            seal(x, ring.y_max);
        }
        for (int y = ring.y_min; y <= ring.y_max; ++y) {
            seal(ring.x_min, y);
            seal(ring.x_max, y);
        }
    }
};

// A plain Renderer+CatchEvent pair (the previous shape of this file) never
// registers the swapped-in child as a real ftxui child: Focusable() and
// ActiveChild() then fall back to ComponentBase's defaults, which see no
// children at all. ftxui::Modal() routes keyboard events through a
// Container::Tab, and ContainerBase::OnEvent refuses to forward anything
// until Focused() -- computed by walking Active()/ActiveChild() up to the
// root -- says the whole chain is active. With the child invisible to that
// walk, Focused() is false the instant a modal opens, and every keystroke
// (Escape, Enter, arrows, filter text) is dropped for as long as it's shown.
// Overriding Focusable()/ActiveChild() here to defer to the live slot is
// what makes this host, and therefore the modal above it, look active to
// ftxui's own machinery.
class ModalHostImpl : public ComponentBase {
public:
    ModalHostImpl(std::shared_ptr<Component> slot, const bool* show)
        : slot_(std::move(slot)), show_(show) {}

private:
    Element OnRender() override {
        return *slot_ ? SealedEdges((*slot_)->Render()) : emptyElement();
    }
    bool OnEvent(Event event) override {
        return *show_ && *slot_ && (*slot_)->OnEvent(std::move(event));
    }
    // Deliberately NOT `*slot_ && (*slot_)->Focusable()`: that would make a
    // modal invisible to Focused() again whenever its content isn't built
    // from an ftxui primitive that self-reports focusable (Menu, Input) --
    // e.g. a plain CatchEvent(Renderer(...), ...) modal, which is a real
    // shape (see the confirmation/permission modals). Being shown IS being
    // the active thing; that alone is what should make the host focusable.
    bool Focusable() const override { return *show_ && (bool)*slot_; }
    Component ActiveChild() override { return *show_ ? *slot_ : nullptr; }

    std::shared_ptr<Component> slot_;
    const bool* show_;
};

// Same focus overrides as ModalHostImpl (see there for why they are what
// makes keys reach the modal at all); the plugin modal used to be a plain
// Renderer+CatchEvent, so with it open every key -- Escape and ctrl+q
// included -- was dropped and the UI read as frozen.
class PluginModalHostImpl : public ComponentBase {
public:
    PluginModalHostImpl(std::shared_ptr<Component> slot, const bool* show,
                        std::function<void()> close)
        : slot_(std::move(slot)), show_(show), close_(std::move(close)) {}

private:
    Element OnRender() override {
        if (!*slot_) return emptyElement();
        // A view whose render threw is not asked again: FTXUI's re-entry
        // latch stays set on a throw, so from then on its Render() drew
        // "Not implemented component". A line says what happened, and Escape
        // still closes it. Per view: another one in the slot is asked.
        const auto cannot_draw = [] {
            return SealedEdges(text(" this view cannot draw (the client log says why) -- esc "
                                    "closes it "));
        };
        if (Faulted()) return cannot_draw();
        try {
            return SealedEdges((*slot_)->Render());
        } catch (const std::exception& error) {
            common::DefaultLogger().error("plugin modal threw: {}", error.what());
        } catch (...) {
            common::DefaultLogger().error("plugin modal threw a non-standard exception");
        }
        faulted_ = *slot_;
        return cannot_draw();   // this frame too: nothing may draw another
    }
    bool Faulted() const { return !faulted_.expired() && faulted_.lock() == *slot_; }
    bool OnEvent(Event event) override {
        if (!*show_ || !*slot_) return false;
        // A view that cannot draw acts on nothing it is not seen doing:
        // Escape closes it (it is not asked whether to claim it), every
        // other key is taken here.
        if (Faulted()) {
            if (event == Event::Escape && close_) close_();
            return true;
        }
        if (event == Event::Escape) {
            // dynamic_cast across the plugin boundary is sound: EscapeAware's
            // key function (its destructor) lives in client core, so there
            // is one typeinfo however many plugins implement it.
            const auto* aware = dynamic_cast<const EscapeAware*>(slot_->get());
            // Plugin code too: a throw here ended the TUI. One that throws
            // claims nothing, so Escape still closes the view.
            bool claimed = false;
            try {
                claimed = aware != nullptr && aware->WantsEscape();
            } catch (const std::exception& error) {
                common::DefaultLogger().warn("plugin modal view threw on WantsEscape: {}",
                                             error.what());
            } catch (...) {
                common::DefaultLogger().warn(
                    "plugin modal view threw on WantsEscape (non-standard exception)");
            }
            if (!claimed) {
                if (close_) close_();
                return true;
            }
        }

        // Plugin component code: a throw escaping into the ftxui loop would
        // std::terminate the process. Logged, and the event treated as
        // consumed.
        try {
            return (*slot_)->OnEvent(std::move(event));
        } catch (const std::exception& error) {
            common::DefaultLogger().warn("plugin modal view threw on event: {}", error.what());
        } catch (...) {
            common::DefaultLogger().warn("plugin modal view threw on event (non-standard exception)");
        }
        return true;
    }
    bool Focusable() const override { return *show_ && (bool)*slot_; }
    Component ActiveChild() override { return *show_ ? *slot_ : nullptr; }

    std::shared_ptr<Component> slot_;
    const bool* show_;
    std::function<void()> close_;
    // The view whose render threw. Weak: a view freed and another made at
    // its address is not that view.
    std::weak_ptr<ComponentBase> faulted_;
};

// A prompt's component, built by a plugin renderer, under core's fail-closed
// rule: a throw from its render or event handling is logged and answers the
// prompt through `on_fault` (once) instead of escaping into the ftxui loop,
// where it ended the TUI. Faulted, it draws nothing and takes no keys; the
// answer clears the request, and the modal with it.
class FailClosedModalImpl : public ComponentBase {
public:
    FailClosedModalImpl(Component inner, std::function<void()> on_fault,
                        std::shared_ptr<bool> touched)
        : inner_(std::move(inner)), on_fault_(std::move(on_fault)), touched_(std::move(touched)) {
        Add(inner_);
    }

private:
    Element OnRender() override {
        if (faulted_) return emptyElement();
        try {
            return inner_->Render();
        } catch (const std::exception& error) {
            Fault("render", error.what());
        } catch (...) {
            Fault("render", "a non-standard exception");
        }
        return emptyElement();
    }
    bool OnEvent(Event event) override {
        if (faulted_) return false;
        try {
            const bool taken = inner_->OnEvent(std::move(event));
            if (taken && touched_ != nullptr) *touched_ = true;
            return taken;
        } catch (const std::exception& error) {
            Fault("event", error.what());
        } catch (...) {
            Fault("event", "a non-standard exception");
        }
        return true;
    }
    // The host's rule (ModalHostImpl): being shown is being the active
    // thing, whatever the inner component reports.
    bool Focusable() const override { return !faulted_; }
    Component ActiveChild() override { return faulted_ ? nullptr : inner_; }

    void Fault(const char* where, const char* what) {
        common::DefaultLogger().error("prompt modal threw on {}: {} -- answering no", where, what);
        faulted_ = true;
        if (on_fault_) std::exchange(on_fault_, nullptr)();
    }

    Component inner_;
    std::function<void()> on_fault_;
    std::shared_ptr<bool> touched_;
    bool faulted_ = false;
};

}  // namespace

EscapeAware::~EscapeAware() = default;

ftxui::Element SealedEdges(ftxui::Element modal) {
    if (modal == nullptr) return ftxui::emptyElement();
    return std::make_shared<SealedEdgesNode>(std::move(modal));
}

ftxui::Component MakeFailClosedModal(ftxui::Component inner, std::function<void()> on_fault,
                                     std::shared_ptr<bool> touched) {
    if (inner == nullptr) return nullptr;
    return Make<FailClosedModalImpl>(std::move(inner), std::move(on_fault), std::move(touched));
}

ftxui::Component MakePluginModalHost(const std::shared_ptr<ftxui::Component>& child,
                                     const bool& show, std::function<void()> close) {
    return Make<PluginModalHostImpl>(child, &show, std::move(close));
}

ftxui::Component MakeModalHost(const std::shared_ptr<ftxui::Component>& child,
                               const bool& show) {
    // By value: the shared_ptr copy aliases the SAME slot the owner
    // reassigns per request; copying it decouples the handler's lifetime
    // from RunTui's locals while keeping the pointee shared.
    auto slot = child;
    // The flag travels as a pointer to the CALLER's bool -- the exact object
    // Modal(...) reads. A copied bool here is the bug this helper exists to
    // make unrepresentable (see the header).
    const bool* show_ptr = &show;
    return Make<ModalHostImpl>(std::move(slot), show_ptr);
}

}  // namespace minimal::client
