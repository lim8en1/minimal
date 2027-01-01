#pragma once

// The in-tree fakes of core internals: commands that record how the
// dispatcher ran them, a tool that parks mid-round, and an in-memory history
// store. Hand-written, deliberately without a mocking framework, like the
// published fakes this header also brings in (the test SDK,
// tests/sdk/include/minimal/testing/server/), which plugins outside this tree
// may use; these stay in-tree because they fake what no plugin implements.
//
// Shared across the in-tree suites, server and plugin tests alike (the
// minimal::test_support target, tests/CMakeLists.txt); neither installed nor
// exported.

#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cstdint>
#include <functional>
#include <mutex>
#include <optional>
#include <stdexcept>
#include <string>
#include <thread>
#include <utility>
#include <vector>

#include "minimal/commands/command.hpp"
#include "minimal/commands/command_context.hpp"
#include "minimal/session/history_store.hpp"
#include "minimal/testing/server/fake_provider.hpp"
#include "minimal/testing/server/fake_tool.hpp"
#include "minimal/testing/server/permission_fakes.hpp"
#include "minimal/tools/tool.hpp"

namespace minimal::testing {

// Runs beside a turn, so the dispatcher must answer it beside a live one.
class BlockingBesideTurnCommand : public commands::HarnessCommand {
public:
    std::string_view Name() const override { return "peek"; }
    std::string_view Summary() const override { return "answers during a turn"; }
    std::string_view Usage() const override { return "/peek"; }
    bool RunsBesideTurn() const override { return true; }
    commands::CommandResult Execute(commands::CommandContext&,
                                     const commands::CommandArgs&) override {
        return commands::CommandResult::Ok("peeked");
    }
};

// Does NOT run beside a turn, so it must be queued for the worker and land at
// a turn boundary rather than mid-cycle.
// An LLMCommand, which is a DIFFERENT rule from "not beside a turn": a mutating
// HarnessCommand is meant to queue and run at the next turn boundary, while an
// LLMCommand needs the provider and the history to itself and must be refused
// while a turn is in flight. Only the type distinguishes them.
class RecordingLlmCommand : public commands::LLMCommand {
public:
    std::string_view Name() const override { return "llmrecord"; }
    std::string_view Summary() const override { return "an LLM command that records"; }
    std::string_view Usage() const override { return "/llmrecord"; }
    commands::CommandResult Execute(commands::CommandContext&,
                                     const commands::CommandArgs&) override {
        return commands::CommandResult::Ok("llm recorded");
    }
};

// A fencing command that is not an LLMCommand (/reload's shape).
class RecordingFencedCommand : public commands::HarnessCommand {
public:
    std::string_view Name() const override { return "fencerecord"; }
    std::string_view Summary() const override { return "a fencing command that records"; }
    std::string_view Usage() const override { return "/fencerecord"; }
    bool FencesTurn() const override { return true; }
    commands::CommandResult Execute(commands::CommandContext&,
                                    const commands::CommandArgs&) override {
        return commands::CommandResult::Ok("fence recorded");
    }
};

class RecordingCommand : public commands::HarnessCommand {
public:
    std::string_view Name() const override { return "record"; }
    std::string_view Summary() const override { return "records that it ran"; }
    std::string_view Usage() const override { return "/record"; }
    commands::CommandResult Execute(commands::CommandContext&,
                                     const commands::CommandArgs&) override {
        return commands::CommandResult::Ok("recorded");
    }
};

// Parks inside execute() until the test releases it or the turn's cancel
// token fires -- the deterministic rendezvous for "pause/cancel landed
// MID-TOOL" tests: while parked, the worker is provably inside Phase 2, so
// whatever the test does next cannot race the loop's provider call.
class GatedTool : public tools::Tool {
public:
    explicit GatedTool(std::string name, std::atomic<bool>& started) : started_(started) {
        spec_.name = std::move(name);
        spec_.definition.name = spec_.name;
        spec_.definition.description = "parks until released or cancelled";
        spec_.definition.input_schema = nlohmann::json::object();
    }

    const tools::ToolSpec& spec() const override { return spec_; }

    tools::ToolResult execute(const nlohmann::json&, tools::ToolContext& ctx) override {
        started_.store(true, std::memory_order_release);
        std::unique_lock<std::mutex> lock(mu_);
        // wait_for in a polling loop, not a bare wait: Cancel fires the TURN'S
        // cancel token (whose cv this tool does not wait on), so the predicate
        // must be re-polled on the tool's own clock. A bare wait would sleep
        // through the cancel's notify and deadlock the join.
        while (!released_.load(std::memory_order_acquire) &&
               !(ctx.cancel_token != nullptr && ctx.cancel_token->IsCancelled())) {
            cv_.wait_for(lock, std::chrono::milliseconds(5));
        }
        return tools::ToolResult{false, "gated result"};
    }

    void Release() {
        released_.store(true, std::memory_order_release);
        std::lock_guard<std::mutex> lock(mu_);
        cv_.notify_all();
    }

private:
    std::atomic<bool>& started_;
    std::atomic<bool> released_{false};
    std::mutex mu_;
    std::condition_variable cv_;
    tools::ToolSpec spec_;
};

class InMemoryHistoryStore : public session::HistoryStore {
public:
    // Token counts are a persistence concern; the in-memory fake ignores them.
    // Attributions are recorded, parallel to `messages`, so loop tests can
    // assert what a persisted row would carry.
    //
    // MUTEXED, like the real store: a session's worker thread appends while
    // the test's main thread polls `messages` directly (WaitForInTranscript
    // and friends). The unlocked version was a TSan-clean fake that lied --
    // every test racing a live session's appends against a plain vector read
    // reported a data race whose fix belonged in the fake, not the test.
    // Readers copy under the lock (Snapshot) so a concurrent Append cannot
    // invalidate an iteration; a test wanting live contention semantics can
    // still lock mu_ itself.
    void Append(const llm::Message& message, std::optional<int> output_tokens,
                const session::MessageAttribution& attribution) override {
        (void)output_tokens;
        std::lock_guard<std::mutex> lock(mu_);
        if (fail_append_at && messages.size() == *fail_append_at) {
            throw std::runtime_error("simulated store failure");
        }
        messages.push_back(message);
        attributions.push_back(attribution);
    }
    // When set, the append that would become row N throws, as a failed
    // SQLite write does.
    std::optional<std::size_t> fail_append_at;
    // The fake starts empty and never compacts, so position is seq.
    std::int64_t last_appended_seq() const override {
        std::lock_guard<std::mutex> lock(mu_);
        return static_cast<std::int64_t>(messages.size()) - 1;
    }
    // Checkpoint tracking mirrors the real store, so compaction tests can
    // assert what a resume would consume.
    session::CompactionStamp SaveCompactionCheckpoint(
        std::int64_t boundary_seq, const llm::Message& summary,
        const session::CompactionMeta& meta) override {
        std::lock_guard<std::mutex> lock(mu_);
        checkpoint_meta = meta;
        const session::CompactionStamp stamp{static_cast<std::int64_t>(messages.size()) - 1,
                                             ++checkpoint_stamp_ms};
        if (meta.skipped) return stamp;   // a guard's notice, never a checkpoint (as in SQLite)
        checkpoint_boundary = boundary_seq;
        checkpoint_summary = summary;
        checkpoint_cleared = false;
        return stamp;
    }
    void ClearCompactionCheckpoint() override {
        std::lock_guard<std::mutex> lock(mu_);
        checkpoint_cleared = true;
        checkpoint_boundary.reset();
        checkpoint_summary = llm::Message{};
    }
    // The row's run record and pause, as SessionDatabase would take them:
    // each write recorded, so a test can tell one write from two.
    struct Outcome {
        std::string stop_reason;
        session::PauseState pause_state = session::PauseState::kNotPaused;
    };
    void RecordOutcome(std::string_view stop_reason, std::string_view failure,
                       std::string_view result_json, session::PauseState pause_state) override {
        (void)failure;
        (void)result_json;
        std::lock_guard<std::mutex> lock(mu_);
        if (fail_row_writes) throw std::runtime_error("simulated store failure");
        outcomes_.push_back({std::string(stop_reason), pause_state});
        stored_pause_ = pause_state;
    }
    void PersistPauseState(session::PauseState pause_state) override {
        // Outside the lock: a test holds the write here to order it.
        if (during_pause_write) during_pause_write();
        std::lock_guard<std::mutex> lock(mu_);
        pause_writes_.push_back(pause_state);   // attempted, even when it fails
        pause_writers_.push_back(std::this_thread::get_id());
        if (fail_pause_writes) throw std::runtime_error("simulated store failure");
        stored_pause_ = pause_state;
    }
    // Runs inside each PersistPauseState before it records. Set before the
    // session starts.
    std::function<void()> during_pause_write;
    // The thread each PersistPauseState ran on, parallel to PauseWrites.
    std::vector<std::thread::id> PauseWriters() const {
        std::lock_guard<std::mutex> lock(mu_);
        return pause_writers_;
    }
    // When set, RecordOutcome / PersistPauseState throw, as a failed UPDATE
    // does. Set before the session starts.
    bool fail_row_writes = false;
    bool fail_pause_writes = false;
    std::vector<Outcome> Outcomes() const {
        std::lock_guard<std::mutex> lock(mu_);
        return outcomes_;
    }
    std::vector<session::PauseState> PauseWrites() const {
        std::lock_guard<std::mutex> lock(mu_);
        return pause_writes_;
    }
    // What the row holds now, by either write.
    session::PauseState StoredPause() const {
        std::lock_guard<std::mutex> lock(mu_);
        return stored_pause_;
    }

    // Copy-out read: iteration over the live vector races Append; tests
    // polling for a message to land must snapshot instead.
    std::vector<llm::Message> Snapshot() const {
        std::lock_guard<std::mutex> lock(mu_);
        return messages;
    }
    // Direct access is retained for tests that construct the store before any
    // session exists (no concurrency yet); synchronize with mu_ when a session
    // may be running.
    std::vector<llm::Message> messages;
    std::vector<session::MessageAttribution> attributions;   // parallel to messages
    std::optional<std::int64_t> checkpoint_boundary;
    llm::Message checkpoint_summary;
    session::CompactionMeta checkpoint_meta;
    bool checkpoint_cleared = false;
    std::int64_t checkpoint_stamp_ms = 0;   // the fake's created_at clock: strictly increasing
    mutable std::mutex mu_;

private:
    std::vector<Outcome> outcomes_;
    std::vector<session::PauseState> pause_writes_;
    std::vector<std::thread::id> pause_writers_;
    session::PauseState stored_pause_ = session::PauseState::kNotPaused;
};

}  // namespace minimal::testing
