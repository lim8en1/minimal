# Notes for coding agents

minimal is an extensible, plugin-based, general-purpose agent harness in
C++20: a gRPC server (`src/server`), an FTXUI terminal client (`src/client`),
shared code (`src/common`) and plugins (`plugins/server`, `plugins/client`).
Read [ARCHITECTURE.md](ARCHITECTURE.md) before structural changes and
[CONTRIBUTING.md](CONTRIBUTING.md) for the contribution rules.

## Build and test

```sh
make                 # configure (first run) + build; no test binaries
make test            # build test binaries + run ctest
cmake --build --preset default --target minimal_tests   # rebuild tests only
build/tests/minimal_tests "[tools_bash]"                 # one Catch2 tag
ctest --preset default -L user-plugin                    # only user plugins' tests (<name>-tests)
```

A git worktree's first `make` bootstraps its own `.vcpkg/` clone; set
`VCPKG_ROOT=<main checkout>/.vcpkg` to reuse the main checkout's instead
(once it has one, and while both pin the same vcpkg baseline; BUILD.md).

The test binaries are `EXCLUDE_FROM_ALL`: a plain build leaves
`build/tests/minimal_tests` stale. Rebuild it explicitly before running tests
you changed.

## Rules the build enforces

- **Plugins see only the SDK.** A plugin may include its own headers and
  those in `scripts/sdk_headers.txt` (server) or
  `scripts/client_sdk_headers.txt` (client). Needing anything else means a
  missing extension point -- add it deliberately, don't reach around it.
- **Server layering.** `src/server/<module>` may include only modules in its
  CMakeLists `DEPS` (`scripts/check_module_deps.py`).
- **No bare policy literals.** Limits, timeouts and sizes are named constants
  in the module's `policy.hpp`, or a topic `<topic>_policy.hpp` beside it
  where the module splits it by topic or a widely included header needs one
  (`policy_constants` test, needs clang-tidy).

## Conventions

- New capability goes in a plugin unless it is a mechanism the core must own;
  a capability built from core mechanisms is a plugin, and disabling it is its
  off switch. Each plugin owns its config schema (`plugins.d/<name>.json`),
  its permission policy and its UI. The placement rules and the non-goals are
  in ARCHITECTURE.md ("Core vs. plugin surface", "Non-goals").
- No speculative extension points: add one together with its first real
  consumer.
- Pre-2.0: remove obsolete code paths outright instead of keeping
  compatibility shims; an old config shape is converted by
  `--migrate-config` (ARCHITECTURE.md, "Bundled assets").
- Match the surrounding code's naming, comment density and idioms; comments
  say why. New behaviour comes with tests under `tests/`.
- User-facing config, commands or plugin surface changes update
  `docs/CONFIGURATION.md` / `docs/PLUGINS.md` in the same change.
- Commits: `area: what changed`, a body that says why, and a DCO sign-off
  (`git commit -s`).
