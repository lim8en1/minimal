// chat-view's fenced-code extraction (chat.copy_code): what a reader would
// paste, from the markdown source.

#include <catch2/catch_test_macros.hpp>

#include "code_blocks.hpp"

using minimal::client::chat_view::FencedCodeBlocks;

TEST_CASE("code blocks: fences, languages, and no trailing newline", "[code_blocks]") {
    const auto blocks = FencedCodeBlocks(
        "Run:\n\n```bash\nmake\nmake test\n```\n\nthen\n\n~~~\nplain\n~~~\n");
    REQUIRE(blocks.size() == 2);
    CHECK(blocks[0].language == "bash");
    // No newline after the last line: pasted into a shell it must not run.
    CHECK(blocks[0].code == "make\nmake test");
    CHECK(blocks[1].language.empty());
    CHECK(blocks[1].code == "plain");
}

TEST_CASE("code blocks: a fence nested in a list keeps its content, unindented",
          "[code_blocks]") {
    const auto blocks = FencedCodeBlocks(
        "1. Build:\n    ```sh {.numberLineNumbers}\n    cd build\n      ninja\n    ```\n");
    REQUIRE(blocks.size() == 1);
    CHECK(blocks[0].language == "sh");
    CHECK(blocks[0].code == "cd build\n  ninja");
}

TEST_CASE("code blocks: closing rules", "[code_blocks]") {
    // A shorter run, another marker, or a run with an info string does not
    // close; a longer run of the same marker does.
    const auto blocks =
        FencedCodeBlocks("````md\n```\n~~~\n```js\n`````\nafter\n");
    REQUIRE(blocks.size() == 1);
    CHECK(blocks[0].language == "md");
    CHECK(blocks[0].code == "```\n~~~\n```js");

    // Unclosed: runs to the end (a reply cut off, or still streaming).
    const auto open = FencedCodeBlocks("```py\nprint(1)\r\nprint(2)");
    REQUIRE(open.size() == 1);
    CHECK(open[0].code == "print(1)\nprint(2)");

    // Not fences: two backticks, inline code, a backtick in the info.
    CHECK(FencedCodeBlocks("``\nx\n``\n").empty());
    CHECK(FencedCodeBlocks("use ```inline``` here\n").empty());
    CHECK(FencedCodeBlocks("``` a`b\nx\n").empty());
    CHECK(FencedCodeBlocks("").empty());
}

TEST_CASE("code blocks: a tab-indented fence, and no trailing blank lines", "[code_blocks]") {
    const auto tabbed = FencedCodeBlocks("\t```sh\n\tls -l\n\t```\n");
    REQUIRE(tabbed.size() == 1);
    CHECK(tabbed[0].language == "sh");
    CHECK(tabbed[0].code == "ls -l");

    // A block ending in a blank line still ends with no newline to run it.
    const auto blank = FencedCodeBlocks("```\nrm -rf build\n\n```\n");
    REQUIRE(blank.size() == 1);
    CHECK(blank[0].code == "rm -rf build");
}

TEST_CASE("code blocks: a space-indented fence keeps a content line's tab", "[code_blocks]") {
    // The tab counted as one indent character: a list item's fence stripped a
    // Makefile recipe's tab.
    const auto recipe = FencedCodeBlocks("  ```make\n  all:\n\tgcc -o a a.c\n  ```\n");
    REQUIRE(recipe.size() == 1);
    CHECK(recipe[0].code == "all:\n\tgcc -o a a.c");

    // Under a tab-indented fence a tab is the fence's indent, and so are four
    // spaces.
    const auto tabbed = FencedCodeBlocks("\t```\n\tx\n    y\n\t```\n");
    REQUIRE(tabbed.size() == 1);
    CHECK(tabbed[0].code == "x\ny");
}

TEST_CASE("code blocks: a last line of only spaces leaves no newline to run",
          "[code_blocks][regression]") {
    const auto blocks = FencedCodeBlocks("```sh\nrm -rf build\n   \n\t\n```\n");
    REQUIRE(blocks.size() == 1);
    CHECK(blocks[0].code == "rm -rf build");
    // All blank: empty, which copy reports instead of wiping the clipboard.
    CHECK(FencedCodeBlocks("```\n  \n```\n").at(0).code.empty());
}

TEST_CASE("code blocks: a fence indented past the opening one's reach is content",
          "[code_blocks][regression]") {
    const auto blocks = FencedCodeBlocks("```md\nbefore\n    ```\nafter\n```\n");
    REQUIRE(blocks.size() == 1);
    CHECK(blocks[0].code == "before\n    ```\nafter");
}
