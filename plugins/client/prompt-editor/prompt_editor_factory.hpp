#pragma once

// The bundled prompt editor as the prompt_editor slot's factory
// (registries.hpp PromptEditorFactory): one PromptEditorState and editor
// component per instance.

#include <memory>
#include <vector>

#include "minimal/client/sdk/host.hpp"
#include "minimal/client/sdk/prompt_editor.hpp"

namespace minimal::client::prompt_editor {

class Factory final : public plugins::PromptEditorFactory {
public:
    // `ui`: what the editors wrap at (HostUi::MainColumns); null = the
    // terminal's width.
    explicit Factory(const plugins::HostUi* ui = nullptr) : ui_(ui) {}
    std::vector<plugins::DeclaredAction> Actions() const override;
    std::unique_ptr<plugins::PromptEditor> Make(plugins::PromptEditorHost& host,
                                                const Theme& theme) const override;

private:
    const plugins::HostUi* ui_;
};

}  // namespace minimal::client::prompt_editor
