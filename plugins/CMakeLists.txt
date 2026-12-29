# Bundled plugin IMPLEMENTATIONS -- things the harness loads.
#
# Deliberately a top-level peer of src/, not a subdirectory of it: these are not
# part of the server or client binary. They are separate .so artifacts that happen
# to ship with us, categorically identical to a third-party plugin and differing
# only in who publishes them. The plugin HOST (loader, registries, ABI header)
# lives in src/server/plugins and src/client/plugins -- that machinery *is* harness
# code. Two different things, hence two different places.
#
# Provenance matters at load time: bundled plugins default to enabled, user plugins
# (dropped into the config dir) default to disabled. A failed *bundled* plugin is a
# fatal sanity-check result -- losing tools-fs or provider-openai is a useless
# harness, not a degraded one.
#
# LINKAGE:
# Plugins link minimal::server_core normally, because it is a SHARED library --
# one copy in memory, one set of globals, ordinary symbol resolution.
#
# This was not always so, and the history is worth keeping: while core was STATIC,
# plugins deliberately did NOT link it, because a static library linked into both
# the host and each plugin would give every plugin its own copy of every global --
# separate registries, separate logger. That reasoning was correct about static
# libraries, but it left a latent failure that only appears once something actually
# calls dlopen: an archive member is pulled into an executable only if referenced,
# so a plugin calling a core function the server itself never calls would find that
# symbol missing from the host image and fail at dlopen(RTLD_NOW). Making core
# shared dissolves both problems at once rather than working around either.
#
# The add_* functions (bundled pair here, user twin with its deploy-on-build
# semantics) live in cmake/MinimalPlugins.cmake, included from the top-level
# CMakeLists, so user-plugin trees registered under user-plugins/{server,client}
# can reach them too.

add_subdirectory(server)

# plugins/client/ -- the logo plugin is the first bundled client plugin (the
# start-view banner; deliberately the thinnest possible real plugin).
# E5 proved the host with test fixtures (tests/fixtures/client-*), which use
# minimal_add_client_fixture_plugin. The subtree exists so a bundled client
# plugin lands here the same way a server plugin lands in plugins/server/.
# Every client plugin links minimal::client_core, which a server-only build
# (MINIMAL_BUILD_CLIENT=OFF) never defines.
if(MINIMAL_BUILD_CLIENT)
    add_subdirectory(client)
endif()

# The aggregate both host binaries and the tests hang off: every target the
# add_* functions registered above. Bundled plugins are loaded at RUNTIME by
# directory, so without this target nothing orders their builds after (or at
# all alongside) the host binaries -- a partial build (`--target minimal_tests`,
# say) then pairs a fresh host with stale plugins, the exact state the ABI tag
# was baked to catch: the client loader refuses the plugin; the server's
# startup sanity check aborts outright. Consumers that load or dlopen plugins
# (minimal-server, minimal_tests) depend on this target, so "rebuilt the host"
# always means "rebuilt the plugins it will load".
get_property(_bundled_plugin_targets GLOBAL PROPERTY MINIMAL_BUNDLED_PLUGIN_TARGETS)
add_custom_target(bundled_plugins DEPENDS ${_bundled_plugin_targets})

# --- Plugins this build no longer ships ----------------------------------------
# A bundled plugin dropped in an upgrade leaves its module in the bundled
# plugin dir -- installed and in the build tree alike -- where discovery still
# finds it: its ABI tag no longer matches, and a bundled plugin that fails is
# fatal at server startup. So both dirs are pruned to what this build produces
# (cmake/PruneBundledPlugins.cmake), automatically: on every build of the
# aggregate above, and at the end of every install. The user plugin dir is
# never touched. plugins.json's entry for such a plugin is retired by
# discovery itself (common::DiscoverPluginFiles).
set(_prune_script "${CMAKE_SOURCE_DIR}/cmake/PruneBundledPlugins.cmake")
get_property(_server_ships GLOBAL PROPERTY MINIMAL_BUNDLED_SERVER_PLUGINS)
get_property(_server_disabled GLOBAL PROPERTY MINIMAL_BUNDLED_SERVER_DISABLED)
get_property(_client_ships GLOBAL PROPERTY MINIMAL_BUNDLED_CLIENT_PLUGINS)
string(REPLACE ";" "," _server_ships "${_server_ships}")
string(REPLACE ";" "," _server_disabled "${_server_disabled}")
string(REPLACE ";" "," _client_ships "${_client_ships}")

# A kind with nothing to ship is skipped, as the install step below skips it:
# the script refuses an empty ship list rather than empty the dir.
set(_prune_build_commands "")
if(NOT _server_ships STREQUAL "")
    list(APPEND _prune_build_commands
        COMMAND "${CMAKE_COMMAND}" "-DPLUGIN_DIR=${CMAKE_CURRENT_BINARY_DIR}/server"
                "-DSHIPS=${_server_ships}" "-DDISABLED=${_server_disabled}" -DRECURSE=ON
                -P "${_prune_script}")
endif()
if(NOT _client_ships STREQUAL "")
    list(APPEND _prune_build_commands
        COMMAND "${CMAKE_COMMAND}" "-DPLUGIN_DIR=${CMAKE_CURRENT_BINARY_DIR}/client"
                "-DSHIPS=${_client_ships}" -DRECURSE=ON -P "${_prune_script}")
endif()
if(_prune_build_commands)
    add_custom_target(prune_stale_bundled_plugins ${_prune_build_commands} VERBATIM)
else()
    add_custom_target(prune_stale_bundled_plugins)
endif()
add_dependencies(bundled_plugins prune_stale_bundled_plugins)

# Install: the flat installed dirs, under DESTDIR when packaging (a staging
# root holds only what this install put there, so the prune is a no-op).
function(_minimal_install_prune install_dir ships disabled)
    if(ships STREQUAL "")
        return()
    endif()
    if(IS_ABSOLUTE "${install_dir}")
        set(_dest "${install_dir}")
    else()
        set(_dest "\${CMAKE_INSTALL_PREFIX}/${install_dir}")
    endif()
    install(CODE "
        execute_process(
            COMMAND \"\${CMAKE_COMMAND}\" \"-DPLUGIN_DIR=\$ENV{DESTDIR}${_dest}\"
                    \"-DSHIPS=${ships}\" \"-DDISABLED=${disabled}\"
                    -P \"${_prune_script}\"
            COMMAND_ERROR_IS_FATAL ANY)")
endfunction()
_minimal_install_prune("${MINIMAL_PLUGIN_INSTALL_DIR}" "${_server_ships}" "${_server_disabled}")
_minimal_install_prune("${MINIMAL_CLIENT_PLUGIN_INSTALL_DIR}" "${_client_ships}" "")
