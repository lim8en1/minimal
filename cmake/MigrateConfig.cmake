# Migrates the user's config dir to per-plugin permissions at `cmake --install`
# time, once the new binaries are in place (installed last; SeedConfig.cmake
# runs before the binaries exist). A no-op for a config dir with nothing to
# migrate -- a fresh one, or one already migrated.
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
if(_config_dir STREQUAL "")
    return()
endif()
# Also a bundled plugin this release renamed (config_migration.cpp
# kPluginRenames -- keep the two in step): its settings file and plugins.json
# entry move to the new name here, before a server of this release would
# retire the old entry -- and with it the user's choice to enable the plugin.
set(_pending OFF)
if(EXISTS "${_config_dir}/permissions.json" OR
   EXISTS "${_config_dir}/plugins.d/session-titler.json")
    set(_pending ON)
elseif(EXISTS "${_config_dir}/plugins.json")
    file(READ "${_config_dir}/plugins.json" _plugins_json)
    if(_plugins_json MATCHES "\"session-titler\\.(so|dylib)\"")
        set(_pending ON)
    endif()
endif()
# And a settings.json holding a key the server refuses for the migration to
# convert: the `memory` section (now `compaction`), context_contributors
# .disabled, small_model, server.idle_shutdown_seconds,
# server.discovery_warmup_timeout_seconds, max_concurrent_subagents and
# default_subagent_model (config_migration.cpp -- keep the two in step). A
# match elsewhere in the file only costs a migration run that changes nothing.
if(NOT _pending AND EXISTS "${_config_dir}/settings.json")
    file(READ "${_config_dir}/settings.json" _settings_json)
    set(_refused "memory|disabled|small_model|idle_shutdown_seconds")
    string(APPEND _refused "|discovery_warmup_timeout_seconds|max_concurrent_subagents")
    string(APPEND _refused "|default_subagent_model")
    if(_settings_json MATCHES "\"(${_refused})\"[ \t\r\n]*:")
        set(_pending ON)
    endif()
endif()
if(NOT _pending)
    return()
endif()

set(_server "${CMAKE_INSTALL_PREFIX}/bin/minimal-server")
set(_command env "MINIMAL_CONFIG_DIR=${_config_dir}" "${_server}" --migrate-config)
execute_process(COMMAND id -u OUTPUT_VARIABLE _uid OUTPUT_STRIP_TRAILING_WHITESPACE)
if(_uid STREQUAL "0" AND NOT "$ENV{SUDO_UID}" STREQUAL "" AND NOT "$ENV{SUDO_UID}" STREQUAL "0")
    set(_command sudo -H -u "#$ENV{SUDO_UID}" ${_command})
endif()

message(STATUS "minimal: migrating ${_config_dir}")
execute_process(COMMAND ${_command} RESULT_VARIABLE _rc OUTPUT_VARIABLE _out
                ERROR_VARIABLE _err)
string(REGEX REPLACE "\n$" "" _out "${_out}")
if(NOT _out STREQUAL "")
    string(REPLACE "\n" "\n   " _out "${_out}")
    message(STATUS "   ${_out}")
endif()
if(NOT _rc EQUAL 0)
    message(WARNING "minimal: migrating ${_config_dir} failed (${_rc}): ${_err}\n"
                    "A file it could not migrate is left as it was. Fix what is named, "
                    "then run:\n"
                    "  MINIMAL_CONFIG_DIR=${_config_dir} ${_server} --migrate-config")
endif()
