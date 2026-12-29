# Tests for cmake/GitRevision.cmake -- the git revision in the plugin ABI tag,
# and the configure dependencies that make a build follow HEAD. The logic is
# CMake, so its test is CMake (same reasoning as seed_config_test.cmake).
#
# A scratch repository with a linked worktree, and a two-line project that
# includes the module: each checkout is configured once, then gets a commit,
# and a plain build must rerun CMake and pick up the new revision. In the
# worktree `.git` is a file naming the real gitdir; HEAD lives there and the
# branch ref in the common dir.
#
# Invoked via add_test with:
#   -DMODULE=<repo>/cmake/GitRevision.cmake
#   -DGIT=<git executable>
#   -DGENERATOR=<the outer build's generator>
#   -DMAKE_PROGRAM=<its build tool, may be empty>
#   -DWORK_DIR=<tests binary dir>/git_revision_work

foreach(_var MODULE GIT GENERATOR WORK_DIR)
    if(NOT DEFINED ${_var})
        message(FATAL_ERROR "git_revision_test: ${_var} is required")
    endif()
endforeach()

cmake_minimum_required(VERSION 3.24)

function(run)
    execute_process(COMMAND ${ARGN} RESULT_VARIABLE _rv OUTPUT_VARIABLE _out ERROR_VARIABLE _err)
    if(NOT _rv EQUAL 0)
        message(FATAL_ERROR "failed (${_rv}): ${ARGN}\n${_out}${_err}")
    endif()
endfunction()

# The scratch repositories must not see the user's or CI's git config: no
# signing hooks, templates or init.defaultBranch surprises.
set(ENV{GIT_CONFIG_GLOBAL} "/dev/null")
set(ENV{GIT_CONFIG_NOSYSTEM} "1")
set(ENV{GIT_AUTHOR_NAME} "test")
set(ENV{GIT_AUTHOR_EMAIL} "test@example.invalid")
set(ENV{GIT_COMMITTER_NAME} "test")
set(ENV{GIT_COMMITTER_EMAIL} "test@example.invalid")

function(git dir)
    run("${GIT}" -C "${dir}" ${ARGN})
endfunction()

function(head_of dir out_var)
    execute_process(COMMAND "${GIT}" -C "${dir}" rev-parse --short=12 HEAD
                    OUTPUT_VARIABLE _head OUTPUT_STRIP_TRAILING_WHITESPACE)
    set(${out_var} "${_head}" PARENT_SCOPE)
endfunction()

function(built_revision build_dir out_var)
    file(READ "${build_dir}/revision.txt" _revision)
    set(${out_var} "${_revision}" PARENT_SCOPE)
endfunction()

function(build build_dir)
    run("${CMAKE_COMMAND}" --build "${build_dir}")
endfunction()

function(commit dir message)
    file(APPEND "${dir}/file.txt" "${message}\n")
    git("${dir}" add file.txt)
    git("${dir}" commit -q -m "${message}")
endfunction()

# Configure, build, commit, build: the second build must follow the commit.
function(expect_follows_commits label source_dir build_dir)
    set(_generator_args -G "${GENERATOR}")
    if(NOT MAKE_PROGRAM STREQUAL "")
        list(APPEND _generator_args "-DCMAKE_MAKE_PROGRAM=${MAKE_PROGRAM}")
    endif()
    run("${CMAKE_COMMAND}" -S "${source_dir}" -B "${build_dir}" ${_generator_args})
    build("${build_dir}")
    head_of("${source_dir}" _head)
    built_revision("${build_dir}" _built)
    if(NOT _built STREQUAL _head)
        message(FATAL_ERROR "${label}: configured '${_built}', HEAD is '${_head}'")
    endif()
    commit("${source_dir}" "${label} moves")
    build("${build_dir}")
    head_of("${source_dir}" _moved)
    built_revision("${build_dir}" _rebuilt)
    if(_moved STREQUAL _head OR NOT _rebuilt STREQUAL _moved)
        message(FATAL_ERROR
                "${label}: after a commit the build has '${_rebuilt}', HEAD is '${_moved}'")
    endif()
endfunction()

file(REMOVE_RECURSE "${WORK_DIR}")
set(_main "${WORK_DIR}/main")
set(_linked "${WORK_DIR}/linked")
file(MAKE_DIRECTORY "${_main}")
file(WRITE "${_main}/CMakeLists.txt" "\
cmake_minimum_required(VERSION 3.24)
project(git_revision_probe NONE)
include(\"${MODULE}\")
minimal_git_revision(REVISION \"\${CMAKE_CURRENT_SOURCE_DIR}\")
file(WRITE \"\${CMAKE_BINARY_DIR}/revision.txt\" \"\${REVISION}\")
file(APPEND \"\${CMAKE_BINARY_DIR}/configures.txt\" \"x\")
")
git("${_main}" init -q -b main)
git("${_main}" add CMakeLists.txt)
commit("${_main}" "first")
git("${_main}" worktree add -q -b linked "${_linked}")
if(IS_DIRECTORY "${_linked}/.git")
    message(FATAL_ERROR "the linked worktree's .git should be a file")
endif()

expect_follows_commits("plain checkout" "${_main}" "${WORK_DIR}/build-main")
expect_follows_commits("linked worktree" "${_linked}" "${WORK_DIR}/build-linked")

# A packed branch ref has no loose file to depend on; the commit still
# moves the reflog, and git writes the loose ref only then.
git("${_linked}" pack-refs --all)
build("${WORK_DIR}/build-linked")  # the pack itself may rerun CMake once
commit("${_linked}" "packed")
build("${WORK_DIR}/build-linked")
head_of("${_linked}" _packed_head)
built_revision("${WORK_DIR}/build-linked" _packed_built)
if(NOT _packed_built STREQUAL _packed_head)
    message(FATAL_ERROR "packed ref: after a commit the build has '${_packed_built}', "
                        "HEAD is '${_packed_head}'")
endif()

# Nothing moved: no rerun.
function(configure_count build_dir out_var)
    file(READ "${build_dir}/configures.txt" _configures)
    string(LENGTH "${_configures}" _count)
    set(${out_var} "${_count}" PARENT_SCOPE)
endfunction()
configure_count("${WORK_DIR}/build-linked" _before)
build("${WORK_DIR}/build-linked")
build("${WORK_DIR}/build-linked")
configure_count("${WORK_DIR}/build-linked" _after)
if(NOT _after EQUAL _before)
    message(FATAL_ERROR "an idle build reran CMake (${_before} -> ${_after} configures)")
endif()

# A checkout in the worktree moves HEAD without a commit.
git("${_linked}" checkout -q --detach main)
build("${WORK_DIR}/build-linked")
head_of("${_linked}" _detached_head)
built_revision("${WORK_DIR}/build-linked" _detached_built)
if(NOT _detached_built STREQUAL _detached_head)
    message(FATAL_ERROR "checkout: the build has '${_detached_built}', HEAD is '${_detached_head}'")
endif()
