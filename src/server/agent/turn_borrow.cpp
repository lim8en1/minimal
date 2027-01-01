#include "minimal/agent/turn_borrow.hpp"

#include <exception>
#include <stdexcept>

namespace minimal::agent {

TurnBorrow::~TurnBorrow() {
    if (!active_) return;
    // Unconditional, provider included, so a borrow can never leak into the next
    // turn. The run mode is read AT RESTORE TIME, not snapshotted at pop: a
    // snapshot races the reader-side switch in both directions (a SetRunMode
    // landing DURING a borrowed turn would be reverted by a pop-time snapshot),
    // and read and applied under SetRunMode's lock, so one landing during the
    // restore is not overwritten by the value read just before it.
    // Each restore on its own, and neither may throw out of a destructor
    // (std::terminate): a failed rebind must not also skip the run mode's.
    // Nothing to report to -- the turn is already unwinding or done.
    try {
        deps_.apply(deps_.session_preset, *deps_.session_provider);
    } catch (...) {
    }
    try {
        deps_.apply_run_mode(std::nullopt);
    } catch (...) {
    }
}

std::optional<std::string> TurnBorrow::Begin(const QueuedTurn* overrides) {
    if (overrides == nullptr || (overrides->model.empty() && overrides->agent_preset.empty())) {
        return std::nullopt;
    }
    try {
        // active before ANY mutation, and kept set on failure: a borrow that
        // throws mid-way (after SetRunMode/SetPreset, during provider
        // construction) must still unwind to the pre-borrow state, not leave a
        // half-applied borrow behind. On a fully-failed borrow the restore is a
        // harmless no-op rebind.
        active_ = true;
        // The ref is split here (pop time), so a malformed one fails the turn by
        // name instead of being dropped reader-side.
        std::optional<common::ModelRef> model;
        if (!overrides->model.empty()) {
            model = common::SplitModelRef(overrides->model);
            if (!model) {
                throw std::runtime_error("malformed model '" + overrides->model +
                                         "'; expected \"<provider>/<model>\"");
            }
        } else {
            model = deps_.model_override;
        }
        AgentPreset transient = deps_.session_preset;
        if (!overrides->agent_preset.empty()) {
            if (deps_.presets == nullptr) {
                throw std::runtime_error("no preset registry wired; cannot resolve agent '" +
                                         overrides->agent_preset + "'");
            }
            // A borrowed preset brings its prompt and policy, not a model: the
            // turn stays on the session's model unless it borrows one too.
            transient = deps_.presets->Resolve(
                overrides->agent_preset, deps_.project_root, false,
                model ? model : std::optional<common::ModelRef>(deps_.session_preset.model_ref));
        }
        if (model) {
            if (deps_.provider_resolver == nullptr) {
                throw std::runtime_error("no provider resolver wired; cannot resolve model '" +
                                         model->str() + "'");
            }
            transient = deps_.provider_resolver->ResolveModel(std::move(transient), model);
        }
        // A different instance only when the borrowed preset is served by a
        // different connection; the cache makes a known entry a hit.
        if (!ProviderResolver::SameConnection(transient, deps_.session_preset)) {
            if (deps_.provider_resolver == nullptr) {
                throw std::runtime_error("no provider resolver wired; cannot switch provider "
                                         "for the per-turn override");
            }
            borrowed_provider_ = deps_.provider_resolver->Acquire(transient);
        }
        // The borrowed preset's gates govern the borrowed turn. Its run mode can
        // only narrow the session's CURRENT posture, never the default from
        // params/preset. A model-only borrow brings no preset, so no ceiling:
        // the session's own preset's run_mode is the settings default stamped
        // at resolve, and clamping to it demoted a Bypass session's turn.
        deps_.apply(transient, borrowed_provider_ ? *borrowed_provider_ : *deps_.session_provider);
        deps_.apply_run_mode(overrides->agent_preset.empty()
                                 ? std::nullopt
                                 : std::optional<tools::PermissionRunMode>(transient.run_mode));
    } catch (const std::exception& error) {
        return std::string(error.what());
    }
    return std::nullopt;
}

}  // namespace minimal::agent
