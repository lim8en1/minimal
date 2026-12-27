# Removes the bundled plugins this build no longer produces from a BUNDLED
# plugin dir: the installed one at `cmake --install` time, and the build
# tree's before the host binaries load it.
#
#   cmake -DPLUGIN_DIR=<dir> -DSHIPS=<name,name,...> [-DDISABLED=<name,...>]
#         [-DRECURSE=ON] -P PruneBundledPlugins.cmake
#
# The lists are comma-separated: a ';' would have to survive a shell and an
# install(CODE) string on its way here.
#
# Without it a plugin dropped in an upgrade stays behind: the server finds
# its module, its ABI tag no longer matches, and a bundled plugin failing is
# fatal at startup. Nobody runs a cleanup by hand, so it runs on every install
# and every build.
#
#   - a module (<name>.so or <name>.dylib, the files discovery loads) whose
#     name is not in SHIPS goes;
#   - so does a <name>.disabled-by-default marker whose plugin no longer
#     ships, or no longer ships disabled -- left, it would keep a plugin off
#     that its build now turns on.
#
# Only files of those two shapes, and only under PLUGIN_DIR. NEVER the user
# plugin dir (<config>/plugins): that is the drop location for by-hand
# installs, and DeployUserPlugin.cmake never prunes it either. RECURSE is for
# the build tree, where each plugin builds into its own subdirectory; the
# installed layout is flat. Nothing in SHIPS means nothing is known to ship:
# the script refuses rather than empty the dir.

# -P runs with every policy unset (OLD): IN_LIST (CMP0057) below needs it set,
# or the keep-list test is not understood and a shipped module goes too. The
# same floor SeedConfig.cmake sets.
cmake_minimum_required(VERSION 3.28)

if(NOT DEFINED PLUGIN_DIR OR NOT DEFINED SHIPS)
    message(FATAL_ERROR "PruneBundledPlugins.cmake: PLUGIN_DIR and SHIPS are required")
endif()
if(SHIPS STREQUAL "")
    message(FATAL_ERROR "PruneBundledPlugins.cmake: SHIPS is empty; refusing to prune "
                        "${PLUGIN_DIR}")
endif()
if(NOT IS_DIRECTORY "${PLUGIN_DIR}")
    return()  # nothing installed or built there yet
endif()
if(NOT DEFINED DISABLED)
    set(DISABLED "")
endif()
string(REPLACE "," ";" _ships "${SHIPS}")
string(REPLACE "," ";" _disabled "${DISABLED}")

if(RECURSE)
    set(_glob GLOB_RECURSE)
else()
    set(_glob GLOB)
endif()
file(${_glob} _candidates LIST_DIRECTORIES false
     "${PLUGIN_DIR}/*.so" "${PLUGIN_DIR}/*.dylib" "${PLUGIN_DIR}/*.disabled-by-default")
list(REMOVE_DUPLICATES _candidates)

foreach(_file IN LISTS _candidates)
    cmake_path(GET _file FILENAME _filename)
    if(_filename MATCHES "^(.+)\\.disabled-by-default$")
        set(_name "${CMAKE_MATCH_1}")
        set(_keep_list "${_disabled}")
    elseif(_filename MATCHES "^(.+)(\\.so|\\.dylib)$")
        set(_name "${CMAKE_MATCH_1}")
        set(_keep_list "${_ships}")
    else()
        continue()
    endif()
    # A plugin module's name has no dot: anything else (a debug sidecar's
    # inner copy, a versioned library) is not ours to judge.
    if(_name MATCHES "\\.")
        continue()
    endif()
    if(NOT _name IN_LIST _keep_list)
        message(STATUS "minimal: removing ${_file} (no longer shipped by this build)")
        file(REMOVE "${_file}")
    endif()
endforeach()
