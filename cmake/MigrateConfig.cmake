# Brings the user's config dir to this release at `cmake --install` time, once
# the new binaries are in place (installed last; SeedConfig.cmake runs before
# the binaries exist). A no-op for a config dir with nothing to migrate -- a
# fresh one, or one already migrated.
#
# WHETHER TO MIGRATE is the migration's own answer: `minimal-server
# --migrate-config --dry-run` lists every file it would write ("would write
# <path>"), so no list of old keys here has to be kept in step with
# config_migration.cpp. It changes nothing, takes no data dir lock and runs in
# well under a second. The one change it does not list, retiring a
# permissions.json, is looked for by name.
#
# IN THIS ORDER when something is pending:
#   1. the bundled files the user never edited are refreshed to this
#      release's (SeedConfig.cmake's update mode -- what `update-config`
#      does), so the migration does not convert them: a file it rewrote no
#      longer matches its seed record, and could then only be offered as
#      <file>.bundled-new, its old content left in place;
#   2. the migration runs on what remains -- the user's own files.
#
# Runs the just-installed server as the config's owner: under `sudo make
# install` that is the invoking user, so the rewritten files and their
# .pre-migrate backups stay theirs (SeedConfig.cmake hands its own writes
# back the same way). From /, never the install's working directory: run in
# a project, the migration reports on the project's files, and the build
# tree is usually inside one. A failure is reported with the command to run
# by hand; the install itself still succeeds -- the old files are untouched,
# and the server names the step when it starts.
#
# Test seams: MINIMAL_MIGRATE_SERVER (the server to run), and
# MINIMAL_SEED_SOURCE / MINIMAL_SEED_CONFIG_DIR, handed to SeedConfig.cmake.

if(DEFINED ENV{DESTDIR} AND NOT "$ENV{DESTDIR}" STREQUAL "")
    return()  # a packaging root: no user's config dir here
endif()

include("${CMAKE_CURRENT_LIST_DIR}/ConfigDir.cmake")
if(_config_dir STREQUAL "")
    return()
endif()
# As SeedConfig.cmake does: the server below runs from /.
get_filename_component(_config_dir "${_config_dir}" ABSOLUTE)
if(NOT IS_DIRECTORY "${_config_dir}")
    return()
endif()

if(DEFINED MINIMAL_MIGRATE_SERVER)
    set(_server "${MINIMAL_MIGRATE_SERVER}")
else()
    set(_server "${CMAKE_INSTALL_PREFIX}/bin/minimal-server")
endif()
if(NOT EXISTS "${_server}")
    return()  # a build without the server: nothing here can migrate
endif()

set(_command env "MINIMAL_CONFIG_DIR=${_config_dir}" "${_server}" --migrate-config)
execute_process(COMMAND id -u OUTPUT_VARIABLE _uid OUTPUT_STRIP_TRAILING_WHITESPACE)
if(_uid STREQUAL "0" AND NOT "$ENV{SUDO_UID}" STREQUAL "" AND NOT "$ENV{SUDO_UID}" STREQUAL "0")
    set(_command sudo -H -u "#$ENV{SUDO_UID}" ${_command})
endif()
set(_by_hand "MINIMAL_CONFIG_DIR='${_config_dir}' '${_server}' --migrate-config")

# --- Is anything pending? -----------------------------------------------------
execute_process(COMMAND ${_command} --dry-run WORKING_DIRECTORY /
                RESULT_VARIABLE _rc OUTPUT_VARIABLE _out ERROR_VARIABLE _err)
# Answered: exit 0, or exit 1 with the report's "error: " lines (a file it
# cannot migrate -- pending too: the real run converts what it can and names
# the rest). Anything else -- a crash at load, env's 126 / 127, a startup
# failure before the migration ran -- says nothing about the config, so
# nothing is changed.
if(NOT (_rc STREQUAL "0" OR (_rc STREQUAL "1" AND _err MATCHES "(^|\n)error: ")))
    message(WARNING "minimal: could not ask ${_server} whether ${_config_dir} needs migrating "
                    "(${_rc}): ${_err}\nRun by hand:\n  ${_by_hand}")
    return()
endif()
if(_rc STREQUAL "0" AND NOT _out MATCHES "(^|\n)would write " AND
   NOT EXISTS "${_config_dir}/permissions.json")
    return()
endif()

# --- 1. Refresh what the user never edited -------------------------------------
message(STATUS "minimal: ${_config_dir} needs migrating; first refreshing the bundled files "
               "you never edited")
set(_seed_args -DMINIMAL_SEED_MODE=update "-DMINIMAL_SEED_CONFIG_DIR=${_config_dir}")
if(DEFINED MINIMAL_SEED_SOURCE)
    list(APPEND _seed_args "-DMINIMAL_SEED_SOURCE=${MINIMAL_SEED_SOURCE}")
endif()
execute_process(COMMAND "${CMAKE_COMMAND}" ${_seed_args}
                        -P "${CMAKE_CURRENT_LIST_DIR}/SeedConfig.cmake"
                RESULT_VARIABLE _rc OUTPUT_VARIABLE _out ERROR_VARIABLE _err)
# Its report comes as STATUS messages, on stdout or stderr by CMake's version.
string(REGEX REPLACE "\n$" "" _seed_report "${_out}${_err}")
if(NOT _seed_report STREQUAL "")
    string(REPLACE "\n" "\n   " _seed_report "${_seed_report}")
    message(STATUS "   ${_seed_report}")
endif()
if(NOT _rc EQUAL 0)
    # Migrating anyway would convert the stale defaults this step was to
    # replace: stop here, with both steps to run by hand.
    message(WARNING "minimal: refreshing the bundled files in ${_config_dir} failed (${_rc}); "
                    "nothing was migrated. Run:\n"
                    "  MINIMAL_CONFIG_DIR='${_config_dir}' cmake --build <build dir> "
                    "--target update-config\n"
                    "  ${_by_hand}")
    return()
endif()

# --- 2. Migrate what remains ---------------------------------------------------
message(STATUS "minimal: migrating ${_config_dir}")
execute_process(COMMAND ${_command} WORKING_DIRECTORY /
                RESULT_VARIABLE _rc OUTPUT_VARIABLE _out ERROR_VARIABLE _err)
string(REGEX REPLACE "\n$" "" _out "${_out}")
if(NOT _out STREQUAL "")
    string(REPLACE "\n" "\n   " _out "${_out}")
    message(STATUS "   ${_out}")
endif()
if(NOT _rc EQUAL 0)
    message(WARNING "minimal: migrating ${_config_dir} failed (${_rc}): ${_err}\n"
                    "A file it could not migrate is left as it was. Fix what is named, "
                    "then run:\n"
                    "  ${_by_hand}")
endif()
