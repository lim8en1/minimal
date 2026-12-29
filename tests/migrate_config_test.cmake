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
    execute_process(COMMAND "${CMAKE_COMMAND}" -DMINIMAL_SEED_SOURCE=${bundle}
                            -DMINIMAL_SEED_CONFIG_DIR=${_dir} -P "${SEED_SCRIPT}"
                    RESULT_VARIABLE _rc OUTPUT_VARIABLE _out ERROR_VARIABLE _err)
    if(NOT _rc EQUAL 0)
        message(FATAL_ERROR "seeding ${name} failed (${_rc}):\n${_out}\n${_err}")
    endif()
    set(CONFIG "${_dir}" PARENT_SCOPE)
endfunction()

# install_step(<config>) -- the install's migration step on it, this release's
# bundle and server. Its output lands in INSTALL_OUTPUT.
function(install_step dir)
    execute_process(
        COMMAND "${CMAKE_COMMAND}" -E env --unset=MINIMAL_CONFIG_DIR --unset=DESTDIR
                "HOME=${_home}" "XDG_CONFIG_HOME=${_home}/.config"
                "XDG_DATA_HOME=${_home}/.local/share"
                "${CMAKE_COMMAND}" -DMINIMAL_SEED_SOURCE=${_new} -DMINIMAL_SEED_CONFIG_DIR=${dir}
                -DMINIMAL_MIGRATE_SERVER=${SERVER} -P "${MIGRATE_SCRIPT}"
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
expect_contains("${CONFIG}/agents/mine.md" "subagents")
expect_contains("${CONFIG}/agents/mine.md.pre-migrate" "allowed_subagents")
file(SHA256 "${_new}/agents/review-lead.md" _new_hash)
expect_contains("${CONFIG}/.bundled.sha256" "${_new_hash}  agents/review-lead.md")
# And again: nothing left to do.
file(GLOB_RECURSE _before "${CONFIG}/*")
install_step("${CONFIG}")
file(GLOB_RECURSE _after "${CONFIG}/*")
if(NOT _before STREQUAL _after)
    message(FATAL_ERROR "a second install changed the migrated config:\n${INSTALL_OUTPUT}")
endif()
string(FIND "${INSTALL_OUTPUT}" "needs migrating" _at)
if(NOT _at EQUAL -1)
    message(FATAL_ERROR "a migrated config was migrated again:\n${INSTALL_OUTPUT}")
endif()

# --- Every shape the migration converts triggers it -----------------------------
# One file each, in an otherwise current config: what the dry run lists, not a
# list of keys here.
set(_case_names subagents_preset hooks providers memory tools_web)
set(_case_subagents_preset_file "agents/mine.md")
set(_case_subagents_preset_text
    "---\nname: mine\ndescription: Mine.\nallowed_subagents: [explore]\n---\nMine.\n")
set(_case_subagents_preset_after "tool_config")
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
foreach(_case IN LISTS _case_names)
    config("trigger_${_case}" "${_new}")
    set(_file "${CONFIG}/${_case_${_case}_file}")
    file(WRITE "${_file}" "${_case_${_case}_text}")
    install_step("${CONFIG}")
    expect_contains("${_file}" "${_case_${_case}_after}")
    if(NOT EXISTS "${_file}.pre-migrate")
        message(FATAL_ERROR "${_case}: ${_file} was not migrated:\n${INSTALL_OUTPUT}")
    endif()
endforeach()

message(STATUS "migrate_config: all checks passed")
