# Drives cmake/MigrateConfig.cmake -- the install's last step -- against
# throwaway config dirs, with the real minimal-server of this build.
#
# CMake, like seed_config_test.cmake: the step is CMake, and what it decides
# on is the server's own dry run, so both are tested as they run. Run as:
#
#   cmake -DMIGRATE_SCRIPT=... -DSERVER=... -DBUNDLED_DIR=... -DWORK_DIR=...
#         -P migrate_config_test.cmake

foreach(_required MIGRATE_SCRIPT SERVER BUNDLED_DIR WORK_DIR)
    if(NOT DEFINED ${_required})
        message(FATAL_ERROR "MIGRATE_SCRIPT, SERVER, BUNDLED_DIR and WORK_DIR are all required")
    endif()
endforeach()
get_filename_component(_cmake_dir "${MIGRATE_SCRIPT}" DIRECTORY)
set(SEED_SCRIPT "${_cmake_dir}/SeedConfig.cmake")

file(REMOVE_RECURSE "${WORK_DIR}")
# The server's data dir and home: never the real ones.
set(_home "${WORK_DIR}/home")
file(MAKE_DIRECTORY "${_home}")

# "This release": the real bundle. "The last release": the same bundle with
# review-lead.md in a shape this release migrates (a split tool's old name),
# and one prompt the migration never reads changed too.
set(_new "${WORK_DIR}/bundled-new")
set(_old "${WORK_DIR}/bundled-old")
file(COPY "${BUNDLED_DIR}/" DESTINATION "${_new}")
file(COPY "${BUNDLED_DIR}/" DESTINATION "${_old}")
set(_old_review_lead "---\nname: review-lead\ndescription: Leads a review.\ntools: [checklist]\n---\nReview.\n")
file(WRITE "${_old}/agents/review-lead.md" "${_old_review_lead}")
file(GLOB _prompts RELATIVE "${_new}/prompts" "${_new}/prompts/*.md")
list(SORT _prompts)
list(GET _prompts 0 _prompt)
file(APPEND "${_old}/prompts/${_prompt}" "\nA sentence the last release had.\n")

# config(<name> <bundle>) -- a config dir seeded from <bundle>, as an install
# of that release left it. Sets CONFIG in the caller's scope.
function(config name bundle)
    set(_dir "${WORK_DIR}/${name}")
    execute_process(COMMAND "${CMAKE_COMMAND}" -E env --unset=DESTDIR
                            "${CMAKE_COMMAND}" -DMINIMAL_SEED_SOURCE=${bundle}
                            -DMINIMAL_SEED_CONFIG_DIR=${_dir} -P "${SEED_SCRIPT}"
                    RESULT_VARIABLE _rc OUTPUT_VARIABLE _out ERROR_VARIABLE _err)
    if(NOT _rc EQUAL 0)
        message(FATAL_ERROR "seeding ${name} failed (${_rc}):\n${_out}\n${_err}")
    endif()
    set(CONFIG "${_dir}" PARENT_SCOPE)
endfunction()

# install_step(<config> [server]) -- the install's migration step on it, this
# release's bundle and server (or the one given). Its output lands in
# INSTALL_OUTPUT. The step never fails the install, whatever it finds.
function(install_step dir)
    set(_server "${SERVER}")
    if(ARGC GREATER 1)
        set(_server "${ARGV1}")
    endif()
    set(_bundle "${_new}")
    if(DEFINED BUNDLE_OVERRIDE)
        set(_bundle "${BUNDLE_OVERRIDE}")
    endif()
    execute_process(
        COMMAND "${CMAKE_COMMAND}" -E env --unset=MINIMAL_CONFIG_DIR --unset=MINIMAL_DATA_DIR
                --unset=DESTDIR
                "HOME=${_home}" "XDG_CONFIG_HOME=${_home}/.config"
                "XDG_DATA_HOME=${_home}/.local/share"
                "${CMAKE_COMMAND}" -DMINIMAL_SEED_SOURCE=${_bundle} -DMINIMAL_SEED_CONFIG_DIR=${dir}
                -DMINIMAL_MIGRATE_SERVER=${_server} -P "${MIGRATE_SCRIPT}"
        RESULT_VARIABLE _rc OUTPUT_VARIABLE _out ERROR_VARIABLE _err)
    if(NOT _rc EQUAL 0)
        message(FATAL_ERROR "the migration step failed (${_rc}):\n${_out}\n${_err}")
    endif()
    set(INSTALL_OUTPUT "${_out}${_err}" PARENT_SCOPE)
endfunction()

function(expect_contains path needle)
    if(NOT EXISTS "${path}")
        message(FATAL_ERROR "expected ${path} to exist")
    endif()
    file(READ "${path}" _contents)
    string(FIND "${_contents}" "${needle}" _at)
    if(_at EQUAL -1)
        message(FATAL_ERROR "expected ${path} to contain '${needle}', got:\n${_contents}")
    endif()
endfunction()

function(expect_same a b)
    file(SHA256 "${a}" _a)
    file(SHA256 "${b}" _b)
    if(NOT _a STREQUAL _b)
        file(READ "${a}" _contents)
        message(FATAL_ERROR "expected ${a} to be ${b}, got:\n${_contents}")
    endif()
endfunction()

function(expect_output_contains needle)
    string(FIND "${INSTALL_OUTPUT}" "${needle}" _at)
    if(_at EQUAL -1)
        message(FATAL_ERROR "expected the step's output to contain '${needle}', got:\n"
                            "${INSTALL_OUTPUT}")
    endif()
endfunction()

# snapshot(<dir> <var>) -- every file under <dir> with its hash.
function(snapshot dir var)
    file(GLOB_RECURSE _files "${dir}/*")
    list(SORT _files)
    set(_out "")
    foreach(_file IN LISTS _files)
        file(SHA256 "${_file}" _hash)
        list(APPEND _out "${_file}=${_hash}")
    endforeach()
    set(${var} "${_out}" PARENT_SCOPE)
endfunction()

function(expect_no_backups dir)
    file(GLOB_RECURSE _backups "${dir}/*.pre-migrate" "${dir}/*.bundled-new")
    if(_backups)
        message(FATAL_ERROR "expected no migration in ${dir}, found: ${_backups}\n${INSTALL_OUTPUT}")
    endif()
endfunction()

# --- Nothing pending: nothing changes ------------------------------------------
# This release's own config is current; a stale default the migration does not
# read stays as it is -- the install only reports it (seeding's contract).
config(current "${_new}")
install_step("${CONFIG}")
expect_no_backups("${CONFIG}")
string(FIND "${INSTALL_OUTPUT}" "needs migrating" _at)
if(NOT _at EQUAL -1)
    message(FATAL_ERROR "a current config was migrated:\n${INSTALL_OUTPUT}")
endif()
config(stale_prompt "${_new}")
file(COPY_FILE "${_old}/prompts/${_prompt}" "${CONFIG}/prompts/${_prompt}")
file(SHA256 "${CONFIG}/prompts/${_prompt}" _old_hash)
file(STRINGS "${CONFIG}/.bundled.sha256" _record)
list(TRANSFORM _record REPLACE "^[0-9a-f]+  prompts/${_prompt}$" "${_old_hash}  prompts/${_prompt}")
list(JOIN _record "\n" _record)
file(WRITE "${CONFIG}/.bundled.sha256" "${_record}\n")
# The record now says the old prompt is what was seeded: untouched, stale.
expect_contains("${CONFIG}/.bundled.sha256" "${_old_hash}  prompts/${_prompt}")
install_step("${CONFIG}")
expect_same("${CONFIG}/prompts/${_prompt}" "${_old}/prompts/${_prompt}")
expect_no_backups("${CONFIG}")

# --- An upgrade: the untouched defaults are refreshed, then the rest migrated ----
# review-lead.md is the last release's, never edited: it becomes this
# release's, not a migrated copy of the old one (which would no longer match
# its record, and update-config could then only offer .bundled-new). The
# user's own preset is migrated; the stale prompt is refreshed with the rest.
config(upgrade "${_old}")
file(WRITE "${CONFIG}/agents/mine.md"
     "---\nname: mine\ndescription: Mine.\nallowed_subagents: [explore]\n---\nMine.\n")
install_step("${CONFIG}")
expect_same("${CONFIG}/agents/review-lead.md" "${_new}/agents/review-lead.md")
expect_same("${CONFIG}/prompts/${_prompt}" "${_new}/prompts/${_prompt}")
if(EXISTS "${CONFIG}/agents/review-lead.md.pre-migrate" OR
   EXISTS "${CONFIG}/agents/review-lead.md.bundled-new")
    message(FATAL_ERROR "review-lead.md was migrated, not refreshed:\n${INSTALL_OUTPUT}")
endif()
expect_contains("${CONFIG}/agents/mine.md" "    options:\n      allowed: [explore]")
expect_contains("${CONFIG}/agents/mine.md.pre-migrate" "allowed_subagents")
file(SHA256 "${_new}/agents/review-lead.md" _new_hash)
expect_contains("${CONFIG}/.bundled.sha256" "${_new_hash}  agents/review-lead.md")
# And again: nothing left to do.
snapshot("${CONFIG}" _before)
install_step("${CONFIG}")
snapshot("${CONFIG}" _after)
if(NOT _before STREQUAL _after)
    message(FATAL_ERROR "a second install changed the migrated config:\n${INSTALL_OUTPUT}")
endif()
string(FIND "${INSTALL_OUTPUT}" "needs migrating" _at)
if(NOT _at EQUAL -1)
    message(FATAL_ERROR "a migrated config was migrated again:\n${INSTALL_OUTPUT}")
endif()

# --- Every shape the migration converts triggers it -----------------------------
# One file each, in an otherwise current config: what the dry run lists, not a
# list of keys here. Per case: the file written, and what <check> (the file, or
# where a rename moves it) holds after.
set(_case_names subagents_preset hooks providers memory tools_web settings keybindings
    tools_bash session_titler client_plugin)
set(_case_subagents_preset_file "agents/mine.md")
set(_case_subagents_preset_text
    "---\nname: mine\ndescription: Mine.\nallowed_subagents: [explore]\n---\nMine.\n")
set(_case_subagents_preset_after "    options:\n      allowed: [explore]")
set(_case_hooks_file "hooks.json")
set(_case_hooks_text "{\"hooks\": [{\"on\": \"core.subagent_started\", \"command\": \"true\"}]}\n")
set(_case_hooks_after "subagents.started")
set(_case_providers_file "providers.json")
set(_case_providers_text
    "{\"providers\": {\"router\": {\"backend\": \"openai\", \"url\": \"https://openrouter.ai/api/v1\", \"openrouter_app_id\": true, \"models\": {\"glm\": {}}}}}\n")
set(_case_providers_after "dialect")
set(_case_memory_file "plugins.d/memory.json")
set(_case_memory_text "{\"writes_prompt\": false}\n")
set(_case_memory_after "permissions")
set(_case_tools_web_file "plugins.d/tools-web.json")
set(_case_tools_web_text
    "{\"search\": {\"api_url\": \"https://searx.example/search?format=json\", \"auth\": \"basic\"}}\n")
set(_case_tools_web_after "searxng")
set(_case_settings_file "settings.json")
set(_case_settings_text "{\"small_model\": \"local/tiny\"}\n")
set(_case_settings_after "compaction_model")
set(_case_keybindings_file "keybindings.json")
set(_case_keybindings_text "{\"group.next\": \"alt+right\"}\n")
set(_case_keybindings_after "\"member.next\": \"alt+.\"")
set(_case_tools_bash_file "plugins.d/tools-bash.json")
set(_case_tools_bash_text "{\"timeout_s\": 30, \"max_background_tasks\": 3}\n")
set(_case_tools_bash_after "max_background_tasks")
set(_case_session_titler_file "plugins.d/session-titler.json")
set(_case_session_titler_text "{}\n")
set(_case_session_titler_check "plugins.d/auto-naming.json")
set(_case_session_titler_after "{}")
set(_case_client_plugin_file "client-plugins.d/minimal_chat_view.json")
set(_case_client_plugin_text "{\"fold_tools\": \"collapsed\"}\n")
set(_case_client_plugin_check "client-plugins.d/chat-view.json")
set(_case_client_plugin_after "collapsed")
foreach(_case IN LISTS _case_names)
    config("trigger_${_case}" "${_new}")
    set(_file "${CONFIG}/${_case_${_case}_file}")
    get_filename_component(_dir "${_file}" DIRECTORY)
    file(MAKE_DIRECTORY "${_dir}")
    file(WRITE "${_file}" "${_case_${_case}_text}")
    install_step("${CONFIG}")
    if(DEFINED _case_${_case}_check)
        # A rename: moved, not copied.
        expect_contains("${CONFIG}/${_case_${_case}_check}" "${_case_${_case}_after}")
        if(EXISTS "${_file}")
            message(FATAL_ERROR "${_case}: ${_file} was not renamed:\n${INSTALL_OUTPUT}")
        endif()
    else()
        expect_contains("${_file}" "${_case_${_case}_after}")
        if(NOT EXISTS "${_file}.pre-migrate")
            message(FATAL_ERROR "${_case}: ${_file} was not migrated:\n${INSTALL_OUTPUT}")
        endif()
    endif()
endforeach()
# timeout_s is gone, not just something added.
file(READ "${WORK_DIR}/trigger_tools_bash/plugins.d/tools-bash.json" _bash)
if(_bash MATCHES "timeout_s")
    message(FATAL_ERROR "tools-bash.json kept timeout_s:\n${_bash}")
endif()

# A permissions.json alone: retiring it is the one change the dry run's file
# list does not carry.
config(trigger_permissions "${_new}")
file(WRITE "${CONFIG}/permissions.json" "{}\n")
install_step("${CONFIG}")
if(EXISTS "${CONFIG}/permissions.json" OR NOT EXISTS "${CONFIG}/permissions.json.pre-migrate")
    message(FATAL_ERROR "permissions.json was not retired:\n${INSTALL_OUTPUT}")
endif()

# --- What goes wrong is said, and the install goes on ---------------------------
# A file the migration cannot read: the dry run fails, the step migrates what
# it can and names the rest -- with the command to run by hand -- and the
# file is left as it was.
config(broken "${_new}")
file(WRITE "${CONFIG}/plugins.d/tools-web.json" "{not json\n")
install_step("${CONFIG}")
expect_output_contains("failed")
expect_output_contains("--migrate-config")
expect_contains("${CONFIG}/plugins.d/tools-web.json" "{not json")

# A server that cannot run: nothing is known, so nothing is touched -- not
# even the refresh, which only goes with a migration.
config(no_server "${_old}")
file(WRITE "${WORK_DIR}/not-a-server" "not a program\n")
snapshot("${CONFIG}" _before)
install_step("${CONFIG}" "${WORK_DIR}/not-a-server")
snapshot("${CONFIG}" _after)
if(NOT _before STREQUAL _after)
    message(FATAL_ERROR "an unrunnable server changed the config:\n${INSTALL_OUTPUT}")
endif()
expect_output_contains("could not ask")

# One that starts and fails before the migration runs (here: exit 2, as for
# an argument it does not know): no report, so the same.
file(WRITE "${WORK_DIR}/failing-server" "#!/bin/sh\necho 'minimal-server: no' >&2\nexit 2\n")
file(CHMOD "${WORK_DIR}/failing-server" PERMISSIONS OWNER_READ OWNER_WRITE OWNER_EXECUTE)
install_step("${CONFIG}" "${WORK_DIR}/failing-server")
snapshot("${CONFIG}" _after)
if(NOT _before STREQUAL _after)
    message(FATAL_ERROR "a server that failed to start changed the config:\n${INSTALL_OUTPUT}")
endif()
expect_output_contains("minimal-server: no")

# The refresh cannot run (no bundle where the build said): the migration
# would convert the very files it was to replace, so neither runs.
config(no_bundle "${_old}")
snapshot("${CONFIG}" _before)
set(BUNDLE_OVERRIDE "${WORK_DIR}/no-such-bundle")
install_step("${CONFIG}")
unset(BUNDLE_OVERRIDE)
snapshot("${CONFIG}" _after)
if(NOT _before STREQUAL _after)
    message(FATAL_ERROR "a failed refresh still migrated:\n${INSTALL_OUTPUT}")
endif()
expect_output_contains("nothing was migrated")

message(STATUS "migrate_config: all checks passed")
