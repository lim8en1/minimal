#include <catch2/catch_test_macros.hpp>

#include <fstream>
#include <string>

#include "minimal/testing/temp_dir.hpp"
#include "minimal/tools/file_access.hpp"

using namespace minimal;
using minimal::testing::TempDir;

namespace {

std::filesystem::path WriteFile(const TempDir& dir, const std::string& name,
                                 const std::string& content) {
    const auto path = dir.path() / name;
    std::ofstream out(path, std::ios::binary);
    out << content;
    return path;
}

}  // namespace

TEST_CASE("reads a whole small file", "[file_access]") {
    TempDir dir;
    const auto path = WriteFile(dir, "a.txt", "one\ntwo\nthree\n");

    const auto window = tools::read_window(path, 1, 100, 2000);

    REQUIRE(window.ok);
    CHECK(window.lines == std::vector<std::string>{"one", "two", "three"});
    CHECK(window.start_line == 1);
    CHECK(window.end_line == 3);
    CHECK(window.total_lines == 3);
    CHECK_FALSE(window.truncated);
}

TEST_CASE("windows by offset and limit, reporting an accurate total", "[file_access]") {
    TempDir dir;
    std::string content;
    for (int i = 1; i <= 100; ++i) content += "line" + std::to_string(i) + "\n";
    const auto path = WriteFile(dir, "big.txt", content);

    const auto window = tools::read_window(path, 10, 5, 2000);

    REQUIRE(window.ok);
    CHECK(window.lines.size() == 5);
    CHECK(window.lines.front() == "line10");
    CHECK(window.lines.back() == "line14");
    CHECK(window.start_line == 10);
    CHECK(window.end_line == 14);
    // The full count is what makes the pagination hint truthful -- it costs a
    // full pass, and reporting a partial total would be worse than useless.
    CHECK(window.total_lines == 100);
    CHECK(window.truncated);
}

TEST_CASE("a window reaching the end is not marked truncated", "[file_access]") {
    TempDir dir;
    const auto path = WriteFile(dir, "a.txt", "one\ntwo\nthree\n");

    const auto window = tools::read_window(path, 2, 2, 2000);

    REQUIRE(window.ok);
    CHECK(window.lines == std::vector<std::string>{"two", "three"});
    CHECK_FALSE(window.truncated);
}

TEST_CASE("an offset past EOF is an empty window, not an error", "[file_access]") {
    // The natural end of paging; treating it as failure would make the model
    // think something went wrong when it simply finished.
    TempDir dir;
    const auto path = WriteFile(dir, "a.txt", "one\ntwo\n");

    const auto window = tools::read_window(path, 99, 10, 2000);

    REQUIRE(window.ok);
    CHECK(window.lines.empty());
    CHECK(window.total_lines == 2);
    CHECK(window.start_line == 0);
}

TEST_CASE("an empty file reads as zero lines", "[file_access]") {
    TempDir dir;
    const auto path = WriteFile(dir, "empty.txt", "");

    const auto window = tools::read_window(path, 1, 10, 2000);

    REQUIRE(window.ok);
    CHECK(window.lines.empty());
    CHECK(window.total_lines == 0);
}

TEST_CASE("a missing trailing newline still yields the last line", "[file_access]") {
    TempDir dir;
    const auto path = WriteFile(dir, "a.txt", "one\ntwo");

    const auto window = tools::read_window(path, 1, 10, 2000);

    REQUIRE(window.ok);
    CHECK(window.lines == std::vector<std::string>{"one", "two"});
    CHECK(window.total_lines == 2);
}

TEST_CASE("CRLF line endings do not leak a stray carriage return", "[file_access]") {
    // Otherwise a control character lands verbatim in the model's context.
    TempDir dir;
    const auto path = WriteFile(dir, "crlf.txt", "one\r\ntwo\r\n");

    const auto window = tools::read_window(path, 1, 10, 2000);

    REQUIRE(window.ok);
    CHECK(window.lines == std::vector<std::string>{"one", "two"});
}

TEST_CASE("over-long lines are truncated visibly", "[file_access]") {
    TempDir dir;
    const auto path = WriteFile(dir, "long.txt", std::string(500, 'x') + std::string("\nshort\n"));

    const auto window = tools::read_window(path, 1, 10, 100);

    REQUIRE(window.ok);
    REQUIRE(window.lines.size() == 2);
    CHECK(window.lines[0].size() > 100);  // marker appended
    CHECK(window.lines[0].find("truncated") != std::string::npos);
    CHECK(window.lines[1] == "short");
}

TEST_CASE("an over-long line a NUL cut short is not padded with NULs", "[file_access]") {
    // Past the 8 KiB binary sniff, an over-long line with an early NUL reads
    // back as its first few bytes. Cutting it "to" the maximum used to grow
    // it with NUL padding, sent to the model with both markers.
    TempDir dir;
    std::string content(9000, 'a');
    content += "\n";
    content += std::string("ab") + '\0' + std::string(500, 'x') + "\n";
    const auto path = WriteFile(dir, "late_nul.txt", content);

    const auto window = tools::read_window(path, 2, 1, 100);

    REQUIRE(window.ok);
    REQUIRE(window.lines.size() == 1);
    CHECK(window.lines[0].find('\0') == std::string::npos);
    // Both markers, the overlong one first and nothing between them.
    CHECK(window.lines[0] == "ab" + tools::LineTruncatedMarker() + tools::NulTruncatedMarker());
}

TEST_CASE("a NUL as the file's last byte still marks its line", "[file_access]") {
    // Past the sniff and with no newline after it, the NUL's line read back
    // one byte short of getline's count -- the same shortfall a consumed
    // delimiter leaves -- so it lost the NUL silently, with no marker.
    TempDir dir;
    std::string content(9000, 'a');
    content += "\n";
    content += "tail";
    content += '\0';
    const auto path = WriteFile(dir, "nul_at_eof.txt", content);

    const auto window = tools::read_window(path, 2, 1, 100);

    REQUIRE(window.ok);
    REQUIRE(window.lines.size() == 1);
    std::string expected = "tail";
    expected += tools::NulTruncatedMarker();
    CHECK(window.lines[0] == expected);
}

TEST_CASE("a CRLF line exactly the maximum long is not marked truncated", "[file_access]") {
    // Its '\r' fills the line buffer, which reads like an overlong line; it
    // is not one once the '\r' is dropped.
    TempDir dir;
    const std::string line(100, 'x');
    const auto path = WriteFile(dir, "crlf.txt", line + "\r\n" + line + "y\r\n");

    const auto window = tools::read_window(path, 1, 2, 100);

    REQUIRE(window.ok);
    REQUIRE(window.lines.size() == 2);
    CHECK(window.lines[0] == line);
    CHECK(window.lines[1] == line + tools::LineTruncatedMarker());
}

TEST_CASE("an over-long line is cut on a character boundary", "[file_access]") {
    TempDir dir;
    std::string line = "x";
    for (int i = 0; i < 100; ++i) line += "\xC3\xA9";  // é, two bytes each
    const auto path = WriteFile(dir, "wide.txt", line + "\n");

    const auto window = tools::read_window(path, 1, 1, 100);

    REQUIRE(window.ok);
    REQUIRE(window.lines.size() == 1);
    // Byte 100 falls inside an é: the cut keeps 'x' and 49 whole ones.
    CHECK(window.lines[0].compare(0, 99, line, 0, 99) == 0);
    CHECK(static_cast<unsigned char>(window.lines[0][99]) < 0x80);
}

TEST_CASE("binary files are refused rather than dumped as mojibake", "[file_access]") {
    TempDir dir;
    // 12 content bytes; naming the length explicitly keeps the embedded NULs,
    // and getting it wrong is an out-of-bounds read that ASan reports.
    const auto path = WriteFile(dir, "bin.dat", std::string("PNG\x00\x01\x02binary", 12));

    const auto window = tools::read_window(path, 1, 10, 2000);

    CHECK_FALSE(window.ok);
    CHECK(window.is_binary);
    CHECK_FALSE(window.error.empty());
}

TEST_CASE("a directory is refused", "[file_access]") {
    TempDir dir;
    const auto window = tools::read_window(dir.path(), 1, 10, 2000);
    CHECK_FALSE(window.ok);
}

TEST_CASE("a missing file is an error, not a crash", "[file_access]") {
    TempDir dir;
    const auto window = tools::read_window(dir.path() / "nope.txt", 1, 10, 2000);
    CHECK_FALSE(window.ok);
    CHECK_FALSE(window.error.empty());
}

TEST_CASE("a large file is windowed without retaining it", "[file_access]") {
    // Memory proportional to `limit`, not file size -- the property that makes
    // reading a very large file safe at all.
    TempDir dir;
    std::string content;
    for (int i = 0; i < 200000; ++i) content += "some line of text here\n";
    const auto path = WriteFile(dir, "huge.txt", content);

    const auto window = tools::read_window(path, 100000, 10, 2000);

    REQUIRE(window.ok);
    CHECK(window.lines.size() == 10);
    CHECK(window.total_lines == 200000);
    CHECK(window.truncated);
}
