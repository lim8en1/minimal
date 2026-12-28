#pragma once

// /subagent-model: the model a session's spawned children run when a spawn
// names none -- the session's own choice, kept in the plugin's storage keyed
// by session id, so it survives a server restart and a resume (not a fork:
// the fork is a new id), and dropped when the session is deleted. Bare /subagent-model opens the client's picker
// (view "subagent-models"), whose "same as parent" row sends "inherit".

#include <map>
#include <memory>
#include <mutex>
#include <optional>
#include <string>
#include <utility>

#include "minimal/agent/session_observer.hpp"
#include "minimal/commands/command.hpp"
#include "minimal/common/model_ref.hpp"
#include "minimal/plugins/plugin_storage.hpp"

namespace minimal::subagents {

class ModelChoices {
public:
    // `storage` null (a host without the seam, a test): kept in memory for
    // the process.
    explicit ModelChoices(plugins::PluginStorage* storage) : storage_(storage) {}

    std::optional<common::ModelRef> Get(const std::string& session_id) const;
    // nullopt clears the choice. False when the storage refused it (logged):
    // the choice is unchanged.
    bool Set(const std::string& session_id, const std::optional<common::ModelRef>& ref);

private:
    plugins::PluginStorage* storage_;
    mutable std::mutex mu_;
    std::map<std::string, std::string> memory_;  // only without storage
};

std::unique_ptr<commands::Command> MakeSubagentModelCommand(std::shared_ptr<ModelChoices> choices);

// A deleted session's choice goes with it: kept across the session's end (a
// resume keeps it), there is nothing left to resume once it is gone.
class ModelChoicesObserver final : public agent::SessionObserver {
public:
    explicit ModelChoicesObserver(std::shared_ptr<ModelChoices> choices)
        : choices_(std::move(choices)) {}
    void OnSessionDeleted(const std::string& session_id) override {
        (void)choices_->Set(session_id, std::nullopt);  // a failure is logged there
    }

private:
    std::shared_ptr<ModelChoices> choices_;
};

}  // namespace minimal::subagents
