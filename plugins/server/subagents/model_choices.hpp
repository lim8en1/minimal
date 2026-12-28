#pragma once

// /subagent-model: the model a session's spawned children run when a spawn
// names none -- the session's own choice, kept in the plugin's storage keyed
// by session id, so it survives a server restart and a resume (not a fork:
// the fork is a new id). Bare /subagent-model opens the client's picker
// (view "subagent-models"), whose "same as parent" row sends "inherit".

#include <map>
#include <memory>
#include <mutex>
#include <optional>
#include <string>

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

}  // namespace minimal::subagents
