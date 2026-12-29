#pragma once

#include <cstddef>
#include <string>
#include <string_view>
#include <vector>

namespace minimal::net {

struct SseFrame {
    std::string event = "message";
    std::string data;
    std::string id;
};

// Incremental Server-Sent-Events frame parser. Feed() accepts arbitrarily-sized
// chunks -- including a chunk that splits a line, or a whole frame, at any byte
// offset, which is what libcurl's write callback does in practice -- and returns
// any frames the chunk completed. Partial line/frame state carries across calls.
class SseParser {
public:
    std::vector<SseFrame> Feed(std::string_view chunk);

private:
    std::string line_buffer_;         // partial last line, carried across Feed() calls
    std::size_t scanned_ = 0;         // its leading bytes known to hold no terminator
    bool bom_checked_ = false;        // one leading UTF-8 BOM stripped per stream
    std::string bom_prefix_;          // bytes latched until a BOM-sized prefix exists
    std::string pending_event_ = "message";
    std::string pending_data_;
    std::string pending_id_;
    bool pending_has_data_ = false;
};

}  // namespace minimal::net
