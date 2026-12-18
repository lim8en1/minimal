# Migrates the user's config dir to per-plugin permissions at `cmake --install`
# time, once the new binaries are in place (installed last; SeedConfig.cmake
# runs before the binaries exist). A no-op for a config dir that has no
# permissions.json -- a fresh one, or one already migrated.
#
# Runs the just-installed `minimal-server --migrate-config` as the config's
# owner: under `sudo make install` that is the invoking user, so the rewritten
# files and their .pre-migrate backups stay theirs. It needs no data dir lock,
# so a server already running does not block it. A failure is reported with
# the command to run by hand; the install itself still succeeds -- the old
# files are untouched, and the server names the step when it starts.

if(DEFINED ENV{DESTDIR} AND NOT "$ENV{DESTDIR}" STREQUAL "")
    return()  # a packaging root: no user's config dir here
endif()

include("${CMAKE_CURRENT_LIST_DIR}/ConfigDir.cmake")
if(_config_dir STREQUAL "" OR NOT EXISTS "${_config_dir}/permissions.json")
    return()
endif()

set(_server "${CMAKE_INSTALL_PREFIX}/bin/minimal-server")
set(_command env "MINIMAL_CONFIG_DIR=${_config_dir}" "${_server}" --migrate-config)
execute_process(COMMAND id -u OUTPUT_VARIABLE _uid OUTPUT_STRIP_TRAILING_WHITESPACE)
if(_uid STREQUAL "0" AND NOT "$ENV{SUDO_UID}" STREQUAL "" AND NOT "$ENV{SUDO_UID}" STREQUAL "0")
    set(_command sudo -H -u "#$ENV{SUDO_UID}" ${_command})
endif()

message(STATUS "minimal: migrating ${_config_dir} to per-plugin permissions")
execute_process(COMMAND ${_command} RESULT_VARIABLE _rc OUTPUT_VARIABLE _out
                ERROR_VARIABLE _err)
string(REGEX REPLACE "\n$" "" _out "${_out}")
if(NOT _out STREQUAL "")
    string(REPLACE "\n" "\n   " _out "${_out}")
    message(STATUS "   ${_out}")
endif()
if(NOT _rc EQUAL 0)
    message(WARNING "minimal: migrating ${_config_dir} failed (${_rc}): ${_err}\n"
                    "Its files are untouched. Fix what is named, then run:\n"
                    "  MINIMAL_CONFIG_DIR=${_config_dir} ${_server} --migrate-config")
endif()
