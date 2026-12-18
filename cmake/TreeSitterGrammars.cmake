# Vendored tree-sitter grammars for the client's syntax highlighter.
#
# vcpkg packages the tree-sitter CORE library but not the per-language parsers
# (ARCHITECTURE.md "Dependency management"), so the curated grammar set is
# vendored with FetchContent, pinned. Each pin is the commit a release tag
# resolved to (the tag is recorded beside it), fetched as GitHub's source
# tarball of that commit and checked against its SHA-256. A tarball, not a
# git clone: FetchContent's shallow clone still fetches every branch tip and
# tag, which took minutes per grammar (cpp alone 78 s) against about a second
# for the tarball. The hash makes the pin exact either way.
#
# Each grammar is two files: src/parser.c (generated, self-contained) and
# optionally src/scanner.{c,cc} (the external scanner). Compiling them is one
# static library per grammar; none of them needs the tree-sitter core headers
# (parser.c includes only the repo's own src/tree_sitter/parser.h), so they
# carry no link dependency at all.
#
# SOURCE_SUBDIR points at a directory with no CMakeLists.txt on purpose:
# FetchContent then populates WITHOUT running the grammar repo's own CMakeLists
# (which would install its own targets into our prefix). We own the build.

include(FetchContent)

function(minimal_ts_grammar NAME REPO COMMIT SHA256 GRAMMAR_SUBDIR)
    FetchContent_Declare(tsgrammar_${NAME}
        URL            "https://github.com/${REPO}/archive/${COMMIT}.tar.gz"
        URL_HASH       "SHA256=${SHA256}"
        SOURCE_SUBDIR  "no-such-subdirectory"  # populate-only; see header
        EXCLUDE_FROM_ALL)
    FetchContent_MakeAvailable(tsgrammar_${NAME})

    set(_src "${tsgrammar_${NAME}_SOURCE_DIR}/${GRAMMAR_SUBDIR}src")
    if(NOT EXISTS "${_src}/parser.c")
        message(FATAL_ERROR "tree-sitter grammar ${NAME}: ${_src}/parser.c missing "
                            "(repo layout changed at ${COMMIT}?)")
    endif()

    add_library(tsgrammar_${NAME} STATIC "${_src}/parser.c")
    if(EXISTS "${_src}/scanner.cc")
        target_sources(tsgrammar_${NAME} PRIVATE "${_src}/scanner.cc")
    elseif(EXISTS "${_src}/scanner.c")
        target_sources(tsgrammar_${NAME} PRIVATE "${_src}/scanner.c")
    endif()
    target_include_directories(tsgrammar_${NAME} PRIVATE "${_src}")
    set_target_properties(tsgrammar_${NAME} PROPERTIES POSITION_INDEPENDENT_CODE ON)
    # Third-party generated C: the zero-warnings rule covers first-party code.
    target_compile_options(tsgrammar_${NAME} PRIVATE -w)
endfunction()

# Each entry: the release tag, then name, repo, the commit the tag resolved to,
# the tarball's SHA-256, and the grammar's subdirectory within the repo.
# v0.23.4
minimal_ts_grammar(cpp tree-sitter/tree-sitter-cpp
    f41e1a044c8a84ea9fa8577fdd2eab92ec96de02 ad4b9b56602e9b14082637988f0042521006819960ed8c308bc24ded9ceb9331 "")
# v0.25.0
minimal_ts_grammar(python tree-sitter/tree-sitter-python
    293fdc02038ee2bf0e2e206711b69c90ac0d413f b74d8ba6730535354175436208fe1452fd464f235263959ca40b8bf32cb23dc6 "")
# v0.25.0
minimal_ts_grammar(javascript tree-sitter/tree-sitter-javascript
    44c892e0be055ac465d5eeddae6d3e194424e7de a13fa28148e41bb939b2c2b8cd73c4b4295273b70cbac55a7a589020f52b9611 "")
# v0.23.2
minimal_ts_grammar(typescript tree-sitter/tree-sitter-typescript
    f975a621f4e7f532fe322e13c4f79495e0a7b2e7 4de2e82e557810eecb93cb3b31fbb3bd28ba4c91ba9a6c6164bcaa074125b7b5 "typescript/")
# v0.25.1
minimal_ts_grammar(bash tree-sitter/tree-sitter-bash
    a06c2e4415e9bc0346c6b86d401879ffb44058f7 879e8951ea2cc82455407e3eda0293319657ec53e83191e0fb5a67430d10d804 "")
# v0.24.8
minimal_ts_grammar(json tree-sitter/tree-sitter-json
    ee35a6ebefcef0c5c416c0d1ccec7370cfca5a24 9e4a7391cc3a9f4b87b382956dd01bc1f99fb1afcdc86b2c152c8a1bd14444d5 "")
# v0.7.2
minimal_ts_grammar(yaml tree-sitter-grammars/tree-sitter-yaml
    7708026449bed86239b1cd5bce6e3c34dbca6415 6e8cb69a4f7a05478b1143d38bd10df2163170a6678df1848f3be89c8b7c5f3b "")
# v0.24.2
minimal_ts_grammar(rust tree-sitter/tree-sitter-rust
    77a3747266f4d621d0757825e6b11edcbf991ca5 dee82ddfd01bfc3a8ed201cc03b56448107d3217a4b3a7a8fc7fa6bc32b2405b "")
# v0.25.0
minimal_ts_grammar(go tree-sitter/tree-sitter-go
    1547678a9da59885853f5f5cc8a99cc203fa2e2c a71543d63f82b917457f47a3f6dbecd8087592fabc49a757da82c3e00c0e93de "")
