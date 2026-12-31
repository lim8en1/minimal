#pragma once

#include <condition_variable>
#include <cstddef>
#include <exception>
#include <functional>
#include <iterator>
#include <mutex>
#include <string_view>
#include <thread>

namespace minimal::net {

// Text that arrives in chunks -- a StreamGet() body -- read by a reader that
// pulls it (nlohmann::json::parse over an iterator pair), and never held
// whole. A pull parser cannot be fed chunk by chunk, so the reader runs on a
// thread of its own: Feed() hands it one chunk and returns once it has read
// all of it. The chunk may be the transport's own buffer; nothing is copied.
//
// One pipe, one text: Feed() each chunk in order, then Finish(), all from
// one thread -- never the reader's. A pipe destroyed unfinished -- the
// transfer failed, or answered with no body to feed -- ends the text where
// it stopped, waits for the reader, and drops what it made of that (a
// parser's "unexpected end of input"). The reader must return once the text
// ends: every wait here is on it.
class BodyPipe {
public:
    // A single-pass input iterator over the text, for the reader on its own
    // thread. A default-constructed one is the end.
    class Iterator {
    public:
        using iterator_category = std::input_iterator_tag;
        using value_type = char;
        using difference_type = std::ptrdiff_t;
        using pointer = const char*;
        using reference = const char&;

        Iterator() = default;
        reference operator*() const { return *pipe_->next_; }
        Iterator& operator++() {
            ++pipe_->next_;
            return *this;
        }
        void operator++(int) { ++*this; }
        // Blocks for the next chunk once the held one is read.
        friend bool operator==(const Iterator& a, const Iterator& b) { return a.AtEnd() == b.AtEnd(); }

    private:
        friend class BodyPipe;
        explicit Iterator(BodyPipe* pipe) : pipe_(pipe) {}
        bool AtEnd() const { return pipe_ == nullptr || (pipe_->next_ == pipe_->end_ && !pipe_->Pull()); }

        BodyPipe* pipe_ = nullptr;
    };

    using Reader = std::function<void(Iterator first, Iterator last)>;

    explicit BodyPipe(Reader reader);
    ~BodyPipe();
    BodyPipe(const BodyPipe&) = delete;
    BodyPipe& operator=(const BodyPipe&) = delete;

    // Hands `chunk` to the reader and returns once it has read all of it.
    // Throws what the reader threw, once it has stopped -- in a StreamGet()
    // sink, that ends the transfer and reaches its caller. Text past a reader
    // that returned is dropped.
    void Feed(std::string_view chunk);

    // Ends the text and waits for the reader; throws what it threw.
    void Finish();

private:
    // The reader's thread: lets the feeder go on from the chunk it holds and
    // waits for the next into [next_, end_); false at the end of the text.
    bool Pull();
    void Run();

    Reader reader_;
    bool finished_ = false;

    // The reader's cursor into the chunk it holds: touched only on its
    // thread, between handoffs.
    const char* next_ = nullptr;
    const char* end_ = nullptr;
    bool holding_ = false;

    std::mutex mutex_;
    std::condition_variable changed_;
    std::string_view offered_;
    bool has_offer_ = false;
    bool ended_ = false;
    bool stopped_ = false;
    std::exception_ptr error_;

    std::thread thread_;  // started by the first chunk
};

}  // namespace minimal::net
