#include "minimal/net/body_pipe.hpp"

#include <utility>

namespace minimal::net {

BodyPipe::BodyPipe(Reader reader) : reader_(std::move(reader)) {}

BodyPipe::~BodyPipe() {
    if (!thread_.joinable()) return;
    {
        const std::lock_guard<std::mutex> lock(mutex_);
        ended_ = true;
    }
    changed_.notify_all();
    thread_.join();
}

void BodyPipe::Run() {
    std::exception_ptr error;
    try {
        reader_(Iterator(this), Iterator());
    } catch (...) {
        error = std::current_exception();
    }
    const std::lock_guard<std::mutex> lock(mutex_);
    error_ = error;
    stopped_ = true;
    changed_.notify_all();
}

bool BodyPipe::Pull() {
    std::unique_lock<std::mutex> lock(mutex_);
    if (holding_) {
        holding_ = false;
        has_offer_ = false;
        changed_.notify_all();
    }
    changed_.wait(lock, [this] { return has_offer_ || ended_; });
    if (!has_offer_) return false;
    next_ = offered_.data();
    end_ = next_ + offered_.size();
    holding_ = true;
    return true;
}

void BodyPipe::Feed(std::string_view chunk) {
    if (finished_) return;
    if (!thread_.joinable()) {
        if (chunk.empty()) return;
        thread_ = std::thread([this] { Run(); });
    }
    std::unique_lock<std::mutex> lock(mutex_);
    if (!stopped_ && !chunk.empty()) {
        offered_ = chunk;
        has_offer_ = true;
        changed_.notify_all();
        changed_.wait(lock, [this] { return !has_offer_ || stopped_; });
        // A reader that stopped inside the chunk left it offered: the
        // feeder's buffer is not the pipe's past this call.
        has_offer_ = false;
        offered_ = {};
    }
    if (error_) std::rethrow_exception(error_);
}

void BodyPipe::Finish() {
    if (finished_) return;
    finished_ = true;
    if (!thread_.joinable()) {
        // No chunk came: the reader reads the empty text here.
        ended_ = true;
        reader_(Iterator(this), Iterator());
        return;
    }
    {
        const std::lock_guard<std::mutex> lock(mutex_);
        ended_ = true;
    }
    changed_.notify_all();
    thread_.join();
    if (error_) std::rethrow_exception(error_);
}

}  // namespace minimal::net
