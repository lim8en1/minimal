#include <catch2/catch_test_macros.hpp>
#include <catch2/matchers/catch_matchers_string.hpp>

#include <atomic>
#include <cstddef>
#include <stdexcept>
#include <string>
#include <string_view>
#include <vector>

#include <nlohmann/json.hpp>

#include "minimal/net/body_pipe.hpp"

using minimal::net::BodyPipe;
using nlohmann::json;

namespace {

// json::parse over `text` handed to a pipe in `pieces` (their sizes, in
// order; the rest of the text is the last piece).
json ParsedThroughPipe(std::string_view text, const std::vector<std::size_t>& pieces) {
    json parsed;
    BodyPipe pipe([&parsed](BodyPipe::Iterator first, BodyPipe::Iterator last) {
        parsed = json::parse(first, last);
    });
    // Each chunk from one buffer, overwritten once Feed() returns -- as a
    // transport reuses its own: the reader must have read all of it by then.
    std::string buffer;
    const auto feed = [&](std::string_view chunk) {
        buffer.assign(chunk);
        pipe.Feed(buffer);
        buffer.assign(buffer.size(), '#');
    };
    std::size_t at = 0;
    for (const std::size_t size : pieces) {
        feed(text.substr(at, size));
        at += size;
    }
    feed(text.substr(at));
    pipe.Finish();
    return parsed;
}

// A string, a number and literals with multi-byte UTF-8 (2-, 3- and 4-byte
// sequences) and an escape: a split anywhere lands inside a token, a
// sequence, or both.
const std::string kDocument =
    R"({"name":"caf\u00e9 — ünïcødé 😀","n":-12.5e3,"ok":true,"none":null,"list":[1,2,{"k":"v"}]})";

}  // namespace

TEST_CASE("a pipe's text parses as the whole text does, split anywhere", "[body_pipe]") {
    const json whole = json::parse(kDocument);
    for (std::size_t split = 0; split <= kDocument.size(); ++split) {
        INFO("split at " << split);
        CHECK(ParsedThroughPipe(kDocument, {split}) == whole);
    }
    // A byte at a time: every boundary at once.
    CHECK(ParsedThroughPipe(kDocument, std::vector<std::size_t>(kDocument.size(), 1)) == whole);
}

TEST_CASE("a pipe's malformed text fails as json::parse fails, wherever the chunks end",
          "[body_pipe]") {
    const std::string text = R"({"a": [1, 2, tru, 4]})";
    std::string expected;
    try {
        [[maybe_unused]] const json parsed = json::parse(text);
    } catch (const json::parse_error& error) {
        expected = error.what();
    }
    REQUIRE_FALSE(expected.empty());
    for (std::size_t split = 0; split <= text.size(); ++split) {
        INFO("split at " << split);
        try {
            (void)ParsedThroughPipe(text, {split});
            FAIL("expected a parse error");
        } catch (const json::parse_error& error) {
            CHECK(std::string(error.what()) == expected);
        }
    }
}

TEST_CASE("a pipe's reader error reaches the feeder, and every call after", "[body_pipe]") {
    // The reader stops at its error, inside the chunk: Feed() throws it -- a
    // StreamGet() sink's throw ends the transfer -- and so does every later
    // call, the rest of the text unread.
    json parsed;
    BodyPipe pipe([&parsed](BodyPipe::Iterator first, BodyPipe::Iterator last) {
        parsed = json::parse(first, last);
    });
    CHECK_THROWS_AS(pipe.Feed("{\"a\": ] and more"), json::parse_error);
    CHECK_THROWS_AS(pipe.Feed("text that is never read"), json::parse_error);
    CHECK_THROWS_AS(pipe.Finish(), json::parse_error);
}

TEST_CASE("a pipe with no text fails as json::parse(\"\") fails", "[body_pipe]") {
    BodyPipe pipe([](BodyPipe::Iterator first, BodyPipe::Iterator last) {
        [[maybe_unused]] const json parsed = json::parse(first, last);
    });
    pipe.Feed("");  // an empty chunk is no text
    CHECK_THROWS_AS(pipe.Finish(), json::parse_error);
}

TEST_CASE("a pipe destroyed unfinished ends its reader's text there", "[body_pipe]") {
    // A transfer cancelled or failed mid-stream: the reader sees the end of
    // the text, its error is dropped, and the destructor returns.
    std::atomic<bool> reader_saw_end{false};
    {
        BodyPipe pipe([&reader_saw_end](BodyPipe::Iterator first, BodyPipe::Iterator last) {
            try {
                [[maybe_unused]] const json parsed = json::parse(first, last);
            } catch (const json::parse_error&) {
                reader_saw_end = true;
                throw;
            }
        });
        pipe.Feed("{\"a\": [1, 2,");
    }
    CHECK(reader_saw_end);
}

TEST_CASE("a pipe drops the text past a reader that returned", "[body_pipe]") {
    std::string read;
    BodyPipe pipe([&read](BodyPipe::Iterator first, BodyPipe::Iterator last) {
        for (int i = 0; i < 3 && first != last; ++i, ++first) read += *first;
    });
    pipe.Feed("ab");
    pipe.Feed("cdef");
    pipe.Feed("ghi");
    pipe.Finish();
    CHECK(read == "abc");
}
