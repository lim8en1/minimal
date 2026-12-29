# minimal_git_revision(<out_var> <source_dir>)
#
# Sets <out_var> to the short HEAD revision of the checkout at <source_dir>,
# and makes the CALLING directory reconfigure when HEAD moves: a checkout or
# commit changes the git state without touching any CMakeLists.txt, and
# without the dependency ninja would rebuild against a stale cached revision.
#
# Every git path comes from `git rev-parse --git-path`, never a literal
# `.git/...`: in a linked worktree `.git` is a FILE naming the real gitdir
# (<common>/.git/worktrees/<name>), where HEAD and its reflog live, while the
# branch refs live in the common dir. Git resolves both.
#
# No git, or no revision: a configure timestamp, NOT a shared "unknown" --
# two builds from different sources would both tag "unknown", and a stale
# plugin from one tree would load into the other. A timestamp makes every
# build tree distinct, the fail-closed direction (plugins rebuild, always).
function(minimal_git_revision out_var source_dir)
    find_package(Git QUIET)
    set(_revision "")
    set(_result 1)
    if(Git_FOUND)
        execute_process(
            COMMAND "${GIT_EXECUTABLE}" rev-parse --short=12 HEAD
            WORKING_DIRECTORY "${source_dir}"
            OUTPUT_VARIABLE _revision
            OUTPUT_STRIP_TRAILING_WHITESPACE
            ERROR_QUIET
            RESULT_VARIABLE _result)
    endif()
    if(NOT _result EQUAL 0 OR _revision STREQUAL "")
        string(TIMESTAMP _revision "nogit-%Y%m%d%H%M%S")
        set(${out_var} "${_revision}" PARENT_SCOPE)
        return()
    endif()
    set(${out_var} "${_revision}" PARENT_SCOPE)

    # Only this tree's own checkout: a source tree unpacked inside some other
    # repository takes that repository's revision, but does not track it.
    if(NOT EXISTS "${source_dir}/.git")
        return()
    endif()

    # HEAD moves on a checkout and on a detached commit; the branch ref it
    # names moves on a commit; the reflog (logs/HEAD) records both, and is
    # what catches a commit to a branch whose ref is still packed -- no loose
    # ref file to depend on until git writes one. Only existing files: what
    # CMake makes of a missing one (ignore it, or rerun on every build)
    # depends on its version.
    set(_names HEAD logs/HEAD)
    execute_process(
        COMMAND "${GIT_EXECUTABLE}" symbolic-ref -q HEAD
        WORKING_DIRECTORY "${source_dir}"
        OUTPUT_VARIABLE _symbolic_ref
        OUTPUT_STRIP_TRAILING_WHITESPACE
        ERROR_QUIET)
    if(NOT _symbolic_ref STREQUAL "")
        list(APPEND _names "${_symbolic_ref}")
    endif()
    foreach(_name IN LISTS _names)
        execute_process(
            COMMAND "${GIT_EXECUTABLE}" rev-parse --git-path "${_name}"
            WORKING_DIRECTORY "${source_dir}"
            OUTPUT_VARIABLE _path
            OUTPUT_STRIP_TRAILING_WHITESPACE
            ERROR_QUIET
            RESULT_VARIABLE _path_result)
        if(NOT _path_result EQUAL 0 OR _path STREQUAL "")
            continue()
        endif()
        # Relative to the checkout (".git/HEAD" in a plain clone).
        cmake_path(ABSOLUTE_PATH _path BASE_DIRECTORY "${source_dir}" NORMALIZE)
        if(EXISTS "${_path}")
            set_property(DIRECTORY APPEND PROPERTY CMAKE_CONFIGURE_DEPENDS "${_path}")
        endif()
    endforeach()
endfunction()
