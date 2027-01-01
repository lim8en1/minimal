#include "md4c_engine.hpp"

#include <chrono>
#include <cstdint>
#include <memory>
#include <optional>
#include <string_view>
#include <utility>

#include "markdown_renderer.hpp"
#include "streaming_markdown_view.hpp"

namespace minimal::client::markdown_md4c {

namespace {

using ftxui::Element;

class Md4cEngine final : public plugins::MarkdownEngine {
public:
    Md4cEngine(const CodeHighlighter* highlighter, plugins::HostUi* ui)
        : highlighter_(highlighter), ui_(ui) {}

    Element Render(std::string_view markdown_text, const Theme& theme) const override {
        return RendererFor(theme).Render(markdown_text);
    }
    Element RenderWith(std::string_view markdown_text, const Theme& theme,
                       const plugins::MarkdownOptions& options) const override {
        return RendererFor(theme).Render(markdown_text, options);
    }
    std::unique_ptr<Stream> MakeStream() const override {
        return std::make_unique<Md4cStream>(*this);
    }

    // The renderer, bound to the host's theme. The host swaps a theme's
    // CONTENTS in place (/theme), so its address is stable and the renderer
    // reads the new palette on its next call; a different address (a test's
    // own theme) gets a renderer of its own.
    const MarkdownRenderer& RendererFor(const Theme& theme) const {
        if (!renderer_ || bound_ != &theme) {
            renderer_.emplace(&theme, highlighter_);
            bound_ = &theme;
        }
        return *renderer_;
    }

    plugins::HostUi* ui() const { return ui_; }

private:
    class Md4cStream final : public Stream {
    public:
        explicit Md4cStream(const Md4cEngine& engine)
            : engine_(engine),
              view_([this](std::string_view text) { return engine_.RendererFor(*theme_).Render(text); },
                    std::chrono::steady_clock::now,
                    [ui = engine.ui()](std::chrono::milliseconds delay) {
                        if (ui != nullptr) ui->RequestRedrawAfter(delay);
                    }) {}

        void AppendDelta(std::string_view text) override {
            // Text after a Finalize re-arms the stream (StreamingMarkdownView).
            // A Finalize still pending stays so: its reparse at the next
            // Render covers this text too, and the one after it debounces.
            view_.AppendDelta(text);
        }
        // The authoritative reparse runs at the next Render, under the theme
        // that Render is handed: the last one seen need not still exist.
        void Finalize() override { finalize_pending_ = true; }
        Element Render(const Theme& theme) const override {
            // The host swaps a theme's contents in place, and the cached
            // element has the old palette baked in. By its epoch, which every
            // load stamps anew -- never by the last call's address, which
            // need not still be a theme.
            if (rendered_epoch_ && *rendered_epoch_ != theme.epoch()) view_.Invalidate();
            rendered_epoch_ = theme.epoch();
            theme_ = &theme;
            if (finalize_pending_) {
                view_.Finalize();   // a throw keeps it pending for the next frame
                finalize_pending_ = false;
            }
            return view_.Render();
        }

    private:
        const Md4cEngine& engine_;
        // The render's own, for the reparse; only read inside Render.
        mutable const Theme* theme_ = nullptr;
        mutable std::optional<std::uint64_t> rendered_epoch_;
        mutable bool finalize_pending_ = false;
        mutable StreamingMarkdownView view_;
    };

    const CodeHighlighter* highlighter_;
    plugins::HostUi* ui_;
    mutable std::optional<MarkdownRenderer> renderer_;
    mutable const Theme* bound_ = nullptr;
};

}  // namespace

void RegisterEngine(plugins::MarkdownEngineRegistry& registry, const CodeHighlighter* highlighter,
                    plugins::HostUi* ui) {
    registry.Register(std::make_unique<Md4cEngine>(highlighter, ui));
}

}  // namespace minimal::client::markdown_md4c
