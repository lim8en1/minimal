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
# And a plugins.d file 1.2's tool shapes refuse (config_migration.cpp
# RemovedKeys and ToolSplits -- keep the three in step): the timeouts
# tools-bash and tools-python no longer read (the plugin does not load), and
# a "permissions" rule on a tool that was split (refused). Kept names --
# wait_tasks, python_output, python_interrupt, grep -- still load, so only
# the removed timeouts and `checklist` are matched.
if(NOT _pending)
    foreach(_plugin tools-bash tools-python checklist)
        set(_file "${_config_dir}/plugins.d/${_plugin}.json")
        if(NOT EXISTS "${_file}")
            continue()
        endif()
        file(READ "${_file}" _plugin_json)
        set(_gone "timeout_s|max_timeout_s|background_max_timeout_s|sync_wait_ceiling_s")
        string(APPEND _gone "|background_max_runtime_s|checklist")
        if(_plugin_json MATCHES "\"(${_gone})\"[ \t\r\n]*:")
            set(_pending ON)
        endif()
    endforeach()
endif()
# And the TUI's keybindings.json naming an action the tab per unit of work
# removed (config_migration.cpp MigrateKeybindingsJson and keybindings.cpp
# RemovedActions -- keep the three in step): its lines do nothing until
# renamed or removed.
if(NOT _pending AND EXISTS "${_config_dir}/keybindings.json")
    file(READ "${_config_dir}/keybindings.json" _keybindings_json)
    if(_keybindings_json MATCHES "\"(group\\.next|group\\.previous|tab\\.filter_group|tab\\.filter_agents)\"")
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
