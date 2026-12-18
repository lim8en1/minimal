#pragma once

// notice-line policy: judgment calls, each saying why. See ARCHITECTURE.md
// "Policy constants".

namespace minimal::client::notice_line {

// One notice's rows: a multi-line notice (/help's listing) scrolls inside
// this many rows instead of pushing the chat off the screen.
inline constexpr int kNoticeMaxHeight = 6;

}  // namespace minimal::client::notice_line
