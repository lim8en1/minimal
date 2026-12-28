#pragma once

// What the client and the server share about handing a socket over from a
// server that is exiting to the next one (ARCHITECTURE.md, "Server
// lifetime").

#include <string_view>

namespace minimal::common {

// The status details (grpc::Status::error_details) of the UNAVAILABLE a
// draining server answers with: "this server is exiting; reach the next one".
inline constexpr std::string_view kServerDrainingDetail = "minimal.server.draining";

}  // namespace minimal::common
