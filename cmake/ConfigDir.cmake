# The user's config dir, resolved the way the server resolves it
# (common::ConfigDir()), for the install-time scripts (SeedConfig.cmake,
# MigrateConfig.cmake). Sets _config_dir -- empty, with a warning, when there
# is no home to resolve it from (the includer then returns: a return() here
# would only leave this file).

# The same resolution order as common::ConfigDir(). Kept in step by hand, which
# is a real cost -- but the alternative is running the binary to ask it, and the
# binary may not be installed yet.
if(DEFINED MINIMAL_SEED_CONFIG_DIR)
    set(_config_dir "${MINIMAL_SEED_CONFIG_DIR}")   # test seam
elseif(DEFINED ENV{MINIMAL_CONFIG_DIR} AND NOT "$ENV{MINIMAL_CONFIG_DIR}" STREQUAL "")
    set(_config_dir "$ENV{MINIMAL_CONFIG_DIR}")
elseif(DEFINED ENV{XDG_CONFIG_HOME} AND NOT "$ENV{XDG_CONFIG_HOME}" STREQUAL "")
    set(_config_dir "$ENV{XDG_CONFIG_HOME}/minimal")
elseif(DEFINED ENV{HOME} AND NOT "$ENV{HOME}" STREQUAL "")
    set(_config_dir "$ENV{HOME}/.config/minimal")
else()
    message(WARNING "minimal: no HOME or XDG_CONFIG_HOME; no config dir to seed or migrate")
    set(_config_dir "")
endif()

