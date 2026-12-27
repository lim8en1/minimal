# Tests for cmake/PruneBundledPlugins.cmake -- the build- and install-time
# removal of bundled plugins this build no longer ships. The step is CMake, so
# its test is CMake (same reasoning as deploy_user_plugin_test.cmake).
#
# Invoked via add_test with:
#   -DPRUNE_SCRIPT=<repo>/cmake/PruneBundledPlugins.cmake
#   -DWORK_DIR=<tests binary dir>/prune_bundled_plugins_work

if(NOT DEFINED PRUNE_SCRIPT OR NOT DEFINED WORK_DIR)
    message(FATAL_ERROR "prune_bundled_plugins_test: PRUNE_SCRIPT and WORK_DIR are required")
endif()

cmake_minimum_required(VERSION 3.28)

# Run exactly as the install step and the build target run it: `cmake -P`,
# where every policy starts unset -- so a policy the script forgets to set
# (IN_LIST's) shows here.
function(prune_run expected_result dir ships disabled recurse)
    execute_process(
        COMMAND "${CMAKE_COMMAND}" "-DPLUGIN_DIR=${dir}" "-DSHIPS=${ships}"
                "-DDISABLED=${disabled}" "-DRECURSE=${recurse}" -P "${PRUNE_SCRIPT}"
        RESULT_VARIABLE _rv OUTPUT_VARIABLE _out ERROR_VARIABLE _err)
    if(NOT _rv EQUAL expected_result)
        message(FATAL_ERROR "prune exit ${_rv}, expected ${expected_result}\n${_out}${_err}")
    endif()
endfunction()

function(expect_exists path)
    if(NOT EXISTS "${path}")
        message(FATAL_ERROR "expected to survive the prune: ${path}")
    endif()
endfunction()

function(expect_gone path)
    if(EXISTS "${path}")
        message(FATAL_ERROR "expected the prune to remove: ${path}")
    endif()
endfunction()

# --- 1. Installed layout (flat) --------------------------------------------------

set(_flat "${WORK_DIR}/flat")
file(REMOVE_RECURSE "${WORK_DIR}")
file(MAKE_DIRECTORY "${_flat}")
foreach(_name IN ITEMS tools-fs.so opencode-compat.so old-mac.dylib
                       titler.disabled-by-default tools-fs.disabled-by-default
                       gone.disabled-by-default notes.txt libdep.so.4 lib.with.dots.so)
    file(WRITE "${_flat}/${_name}" "x")
endforeach()
prune_run(0 "${_flat}" "tools-fs,titler" "titler" OFF)
expect_exists("${_flat}/tools-fs.so")
expect_gone("${_flat}/opencode-compat.so")
expect_gone("${_flat}/old-mac.dylib")
expect_exists("${_flat}/titler.disabled-by-default")
# Ships, but no longer disabled: the marker would keep it off.
expect_gone("${_flat}/tools-fs.disabled-by-default")
expect_gone("${_flat}/gone.disabled-by-default")
# Not a plugin module's shape: never ours to judge.
expect_exists("${_flat}/notes.txt")
expect_exists("${_flat}/libdep.so.4")
expect_exists("${_flat}/lib.with.dots.so")

# --- 2. Build tree (one subdirectory per plugin), recursive ---------------------

set(_tree "${WORK_DIR}/tree")
file(MAKE_DIRECTORY "${_tree}/tools-fs" "${_tree}/opencode-compat/CMakeFiles")
file(WRITE "${_tree}/tools-fs/tools-fs.so" "x")
file(WRITE "${_tree}/opencode-compat/opencode-compat.so" "x")
file(WRITE "${_tree}/opencode-compat/CMakeFiles/keep.o" "x")
prune_run(0 "${_tree}" "tools-fs" "" OFF)
expect_exists("${_tree}/opencode-compat/opencode-compat.so")   # not recursed
prune_run(0 "${_tree}" "tools-fs" "" ON)
expect_exists("${_tree}/tools-fs/tools-fs.so")
expect_gone("${_tree}/opencode-compat/opencode-compat.so")
expect_exists("${_tree}/opencode-compat/CMakeFiles/keep.o")

# --- 3. Refusals and no-ops --------------------------------------------------------

# Nothing known to ship: refused, nothing removed.
prune_run(1 "${_flat}" "" "" OFF)
expect_exists("${_flat}/tools-fs.so")
# No dir or no ship list given at all: refused.
foreach(_missing IN ITEMS PLUGIN_DIR SHIPS)
    if(_missing STREQUAL "PLUGIN_DIR")
        set(_args "-DSHIPS=tools-fs")
    else()
        set(_args "-DPLUGIN_DIR=${_flat}")
    endif()
    execute_process(COMMAND "${CMAKE_COMMAND}" ${_args} -P "${PRUNE_SCRIPT}"
                    RESULT_VARIABLE _rv OUTPUT_QUIET ERROR_QUIET)
    if(_rv EQUAL 0)
        message(FATAL_ERROR "prune without ${_missing} was accepted")
    endif()
endforeach()
expect_exists("${_flat}/tools-fs.so")

# Only PLUGIN_DIR: a stale-looking module beside it -- the user plugin dir,
# say -- is not the bundled dir's to judge.
set(_user "${WORK_DIR}/user-plugins")
file(MAKE_DIRECTORY "${_user}")
file(WRITE "${_user}/my-plugin.so" "x")
prune_run(0 "${_flat}" "tools-fs" "" ON)
expect_exists("${_user}/my-plugin.so")
# A dir that does not exist yet (a first install): nothing to do.
prune_run(0 "${WORK_DIR}/no-such-dir" "tools-fs" "" OFF)

message(STATUS "prune_bundled_plugins_test: all cases passed")
