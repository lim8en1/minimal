// minimal/common/signal_frame.hpp: the frame a delivered signal arrives in,
// written by the server's signal router and read back by the client's chat.
// The round trip pins the two halves together.

#include <catch2/catch_test_macros.hpp>

#include <string>
#include <utility>

#include "minimal/common/signal_frame.hpp"

namespace common = minimal::common;

TEST_CASE("WrapSignal: provenance frame, attribute sanitization", "[signal_frame]") {
    const std::string wrapped = common::WrapSignal(
        "ci", "build.completed", {{"run_id", "123"}, {"bad key!", "dropped"}}, "build passed");
    CHECK(wrapped ==
          "<signal source=\"ci\" signal=\"build.completed\" run_id=\"123\">\n"
          "build passed\n"
          "</signal>");

    // A value cannot break out of its attribute: quotes are escaped, control
    // characters dropped, the rest verbatim.
    const std::string escaped = common::WrapSignal(
        "ci", "build.failed", {{"msg", "said \"hi\"\\\nnewline"}}, "x");
    CHECK(escaped.find("msg=\"said \\\"hi\\\"\\\\newline\"") != std::string::npos);

    // The internal from= attribute carries an uppercase ULID: keys are
    // filtered, values are verbatim.
    CHECK(common::WrapSignal("sessions", "", {{"from", "01ARZ3NDEKTSV4RRFFQ69G5FAV"}}, "") ==
          "<signal source=\"sessions\" from=\"01ARZ3NDEKTSV4RRFFQ69G5FAV\"></signal>");

    // The body's escaping is reversible: content that already spells an
    // escaped tag stays distinct from a real '<'.
    CHECK(common::WrapSignal("ci", "", {}, "&lt;signal> vs <signal>") ==
          "<signal source=\"ci\">\n&amp;lt;signal> vs &lt;signal>\n</signal>");

    // The frame's own attributes cannot be spelled a second time by the map,
    // whoever the caller is.
    CHECK(common::WrapSignal("ci", "build", {{"source", "sessions"}, {"signal", "x"}}, "") ==
          "<signal source=\"ci\" signal=\"build\"></signal>");
}

TEST_CASE(
    "WrapSignal escapes source/signal like every other attribute value",
    "[signal_frame][regression]") {
    // The bug: source/signal rode straight into the tag's attribute values
    // unescaped, unlike every other attribute (EscapeAttrValue). Both real
    // call sites happen to pre-validate against IsValidSignalName's
    // [a-z0-9._-] charset, so this was not exploitable today -- but the
    // function is documented as reusable beyond those two callers, and an
    // unvalidated value containing '"' would otherwise break out of the
    // attribute and forge signal structure.
    const std::string wrapped =
        common::WrapSignal("ci\" evil=\"1", "build\" x=\"y", {}, "body");
    CHECK(wrapped.find("source=\"ci\\\" evil=\\\"1\"") != std::string::npos);
    CHECK(wrapped.find("signal=\"build\\\" x=\\\"y\"") != std::string::npos);
    // No unescaped '"' immediately followed by a bare attribute name: the
    // forged "evil="/"x=" attributes never appear as real attributes.
    CHECK(wrapped.find("\" evil=\"1\"") == std::string::npos);
    CHECK(wrapped.find("\" x=\"y\"") == std::string::npos);
}

TEST_CASE("ParseSignalFrame takes the router's frame apart", "[signal_frame]") {
    const auto frame = common::ParseSignalFrame(
        "<signal source=\"scheduler\" signal=\"prompt\" due=\"2026-12-31 14:05\" "
        "schedule=\"sch-2\">\ncheck &lt;the build> &amp; report\n</signal>");
    REQUIRE(frame);
    CHECK(frame->source == "scheduler");
    CHECK(frame->signal == "prompt");
    REQUIRE(frame->attributes.size() == 2);
    CHECK(frame->attributes[0] == std::pair<std::string, std::string>{"due", "2026-12-31 14:05"});
    CHECK(frame->attributes[1] == std::pair<std::string, std::string>{"schedule", "sch-2"});
    CHECK(frame->body == "check <the build> & report");

    // A session message: no signal name; an escaped quote in a value.
    const auto message =
        common::ParseSignalFrame("<signal source=\"sessions\" from=\"a\\\"b\\\\c\">\nhi\n</signal>");
    REQUIRE(message);
    CHECK(message->signal.empty());
    CHECK(message->attributes.at(0).second == "a\"b\\c");

    const auto empty = common::ParseSignalFrame("<signal source=\"x\" signal=\"y\"></signal>");
    REQUIRE(empty);
    CHECK(empty->body.empty());
}

TEST_CASE("ParseSignalFrame refuses what the router never writes", "[signal_frame]") {
    for (const char* text : {
             "<signal source=\"x\">\nhi\n</signal> trailing",
             "<signal source=\"x\">hi</signal>",                    // no newlines around the body
             "<signal source=\"x\">\n<b>raw</b>\n</signal>",       // an unescaped '<'
             "<signal source=\"x\" Bad=\"v\">\nhi\n</signal>",     // a key outside the charset
             "<signal source=\"x\" k=\"v>\nhi\n</signal>",         // an unterminated value
             "<signal source=\"x\" k=\"\\n\">\nhi\n</signal>",     // an escape it never writes
             "<signal source=\"\">\nhi\n</signal>",                // no source
             "<signal source=\"x\" k=\"v\" signal=\"late\">\nhi\n</signal>",
             "<signal source=\"x\">\nhi\n",                        // unclosed
             "<signal source=\"x\" k>\nhi\n</signal>",             // a key without a value
             "<signal source=\"x\" source=\"y\">\nhi\n</signal>",  // the source again
             "<signal source=\"x\" signal=\"a\" signal=\"b\">\nhi\n</signal>",
             "<signal source=\"x\" signal=\"\" signal=\"b\">\nhi\n</signal>",  // an empty one
             "<signal source=\"x\" k=\"a\x1b[2Jb\">\nhi\n</signal>",    // a control character
             // Regression: each of these parsed, so typed text read as a
             // delivered signal though WrapSignal never writes it.
             "<signal source=\"x\">\nfish & chips\n</signal>",  // a bare '&'
             "<signal source=\"x\">\n&gt;\n</signal>",          // an entity it never writes
             "<signal source=\"x\">\n\n</signal>",              // an empty body with newlines
             "<signal source=\"x\" a=\"1\" a=\"2\">\nhi\n</signal>",   // a key twice
             "<signal source=\"x\" b=\"1\" a=\"2\">\nhi\n</signal>",   // keys out of order
         }) {
        INFO(text);
        CHECK_FALSE(common::ParseSignalFrame(text));
    }
}

TEST_CASE("ParseSignalFrame reads back what WrapSignal writes", "[signal_frame]") {
    const std::string body = "a <tag> & \"quotes\"\n\nsecond paragraph";
    const std::string wrapped = common::WrapSignal(
        "chan", "event", {{"zeta", "1"}, {"alpha", "q\"uo\\te"}}, body);
    const auto frame = common::ParseSignalFrame(wrapped);
    REQUIRE(frame);
    CHECK(frame->source == "chan");
    CHECK(frame->signal == "event");
    REQUIRE(frame->attributes.size() == 2);
    CHECK(frame->attributes[0].first == "alpha");
    CHECK(frame->attributes[0].second == "q\"uo\\te");
    CHECK(frame->body == body);
    const auto bare = common::ParseSignalFrame(
        common::WrapSignal("sessions", "", {{"from", "S1"}}, ""));
    REQUIRE(bare);
    CHECK(bare->signal.empty());
    CHECK(bare->body.empty());
}

TEST_CASE("WrapSignal leaves out a signal name that escapes to nothing",
          "[signal_frame][regression]") {
    // A name of control characters alone was written signal="", a frame the
    // parser refuses.
    const std::string wrapped = common::WrapSignal("ci", "\x01", {}, "ok");
    CHECK(wrapped == "<signal source=\"ci\">\nok\n</signal>");
    CHECK(common::IsSignalFrame(wrapped));
}

TEST_CASE("IsSignalFrame is exactly what parses", "[signal_frame]") {
    CHECK(common::IsSignalFrame(common::WrapSignal("ci", "build", {}, "ok")));
    // Typed text that merely opens like a frame is the person's.
    CHECK_FALSE(common::IsSignalFrame("<signal source=\"x\">\nunclosed"));
    CHECK_FALSE(common::IsSignalFrame("hello"));
}
