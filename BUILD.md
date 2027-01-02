# Building and installing minimal

minimal is a C++20 CMake project with all third-party dependencies resolved
through **vcpkg manifest mode** (`vcpkg.json`) — a fresh checkout plus a vcpkg
checkout is the whole setup. The tree-sitter grammars, which vcpkg does not
package, are vendored via `FetchContent`, pinned, and fetched automatically.

## Quick start

```sh
./configure && make build && sudo make install
```

`./configure` checks prerequisites, resolves vcpkg (see below), configures the
default preset, and records the choice in `build/config.mk`; the `make` targets
replay that state and auto-configure first if the build tree is missing (a
bare `make` is `make build`).
Options: `--prefix=DIR`, `--debug`, `--server-only`, `--asan`, `--tsan`,
`--vcpkg-root=DIR`, `--no-state` (configure without recording the preset).
Re-running `./configure` with different flags switches the preset `make build`
uses. The per-preset `make debug` / `make asan` / `make asan-test` / ...
targets build (and test) that preset WITHOUT switching it: they configure with
`--no-state`, so `make build` keeps building the recorded one.

`sudo make install` seeds the invoking user's config dir (not root's). `make
clean` removes build trees but keeps `.vcpkg/`; `make distclean` removes that
too. The rest of this document describes what runs underneath.

## Prerequisites

| Tool | Version | Notes |
|---|---|---|
| CMake | ≥ 3.28 | needed for `EXCLUDE_FROM_ALL` on FetchContent |
| Ninja | any recent | all presets use the Ninja generator |
| C++ compiler | C++20 | Clang or GCC; macOS and Linux. Native Windows is not supported (use WSL) |
| vcpkg | current | optional: `$VCPKG_ROOT` or `--vcpkg-root` names a checkout; else `./configure` bootstraps one |

On Linux, vcpkg itself also needs `curl`, `zip`, `unzip`, `tar`, and
`pkg-config` (on Debian/Ubuntu, with `build-essential`, `git`, `ninja-build`, and
`cmake`).

All C/C++ dependencies come from the vcpkg manifest: `grpc`, `protobuf`,
`curl`, `sqlite3`, `nlohmann-json`, `yaml-cpp`, `spdlog`, `tree-sitter`, `re2`,
`json-schema-validator`, `inja` — plus `ftxui` and `md4c` for the client and `catch2` and `cpp-httplib` for tests (vcpkg
features, on by default). The per-language tree-sitter grammars (bash, C++,
Python, JS/TS, JSON, YAML, Rust, Go) are vendored via FetchContent as well.

`VCPKG_ROOT` is optional: if it is not set, `./configure` bootstraps a vcpkg
checkout into `./.vcpkg` (pinned to the `builtin-baseline` commit in
`vcpkg.json`) on first run. Exporting it is only needed to use an existing
checkout:

```sh
export VCPKG_ROOT=/path/to/vcpkg   # optional; ./configure bootstraps one otherwise
```

The bootstrapped `./.vcpkg` belongs to its checkout, so every clone or
`git worktree` bootstraps its own (a full vcpkg clone). To share one, point
the new tree at the first's: `VCPKG_ROOT=/path/to/main/.vcpkg ./configure`
(or `--vcpkg-root=`). `./configure` pins and updates only this tree's own
`./.vcpkg`, so the shared checkout stays at the baseline its owning tree
pinned: that works while both trees' `vcpkg.json` name the same
`builtin-baseline`. A branch that changes the baseline builds with its own
`./.vcpkg` (leave `VCPKG_ROOT` unset).

If `vcpkg install` fails with "failed to unpack tree object" / "cloned as a
shallow repository", the vcpkg checkout in use is missing history that a
pinned port version needs. If `$VCPKG_ROOT` is set, check that it points at
a full (non-shallow) clone synced to this repo's `builtin-baseline`; for the
auto-bootstrapped `./.vcpkg`, `./configure` now always ensures full history
(`git -C .vcpkg rev-parse --is-shallow-repository` should print `false`) --
delete `.vcpkg/` and re-run `./configure` if it's stuck shallow from an
older `./configure`.

### Dependency linkage

Dependencies are built as **shared libraries**. When `VCPKG_TARGET_TRIPLET` is
not set, the top-level `CMakeLists.txt` picks `<arch>-<os>-dynamic`
(`arm64-osx-dynamic`, `x64-linux-dynamic`, ...) rather than vcpkg's static
default. This is a correctness requirement, not a preference. A static
protobuf/gRPC/abseil is copied into every shared object that links it: both
cores, every plugin, the tests. On Linux those copies share one descriptor
pool, and the server aborts at startup with `File already exists in database`.
macOS survives only because its two-level namespace keeps the copies apart.

And they install **outside `<prefix>/lib` itself** -- into
`<libdir>/minimal/runtime` (`MINIMAL_RUNTIME_DEP_INSTALL_DIR`) -- for the same
class of reason. `ldconfig` indexes `<prefix>/lib` (Debian/Ubuntu's `libc.conf`
lists it) but not its subdirectories, and our gathered libraries keep distro
sonames: vcpkg's curl installs as `libcurl.so.4.8.0`, the exact name every
distro binary requests. In `lib/` itself it would win the ld.so cache and be
loaded machine-wide: every distro curl consumer would then print
`/usr/local/lib/libcurl.so.4: no version information available`, and -- the
dangerous part, because the warning is only cosmetic -- silently run against
vcpkg's curl and OpenSSL instead of the OS's. From `minimal/runtime/` no
loader's default search can ever pick them up; the binaries, cores and plugins
reach them through an extra RPATH hop (`minimal/runtime`), and the curl overlay
(above) gives our copy the `CURL_OPENSSL_4` version node so a mistaken foreign
bind fails loudly instead of substituting. Our own cores stay in `lib/`
proper -- no distro ships `libminimal_*`.

- Configure **fails** if protobuf or gRPC resolves to a static library,
  including when you pass `-DVCPKG_TARGET_TRIPLET=<static triplet>`.
- A build tree that cached the old static default is migrated automatically on
  its next configure. vcpkg then rebuilds the dependency tree once under the
  new triplet.
- The sanitizer overlay triplets (`cmake/triplets/`) are dynamic too.
- On macOS, `cmake/triplets/{arm64,x64}-osx-dynamic.cmake` shadow vcpkg's
  community triplets of the same name. They use the same settings, plus
  per-port workarounds for SDKs newer than the deployment target (currently
  c-ares's `pipe2` probe).
- `vcpkg.json` requests `protobuf[libprotoc]`. On a dynamic triplet, grpc always
  builds a shared `libgrpc_plugin_support` that needs libprotoc, and macOS's
  linker refuses to leave those symbols unresolved. Nothing here links
  libprotoc, so it is not installed.
- abseil comes from an overlay port, `cmake/ports/abseil/`: the baseline port
  with its static-only restriction (outside Windows) removed, so
  it builds shared like Homebrew's and Debian's. A static abseil gets embedded
  separately in libprotobuf, libgrpc, libgpr, ..., and on macOS a gRPC server
  shutdown then waits forever on a CondVar belonging to one copy while another
  copy signals it. When bumping `builtin-baseline`, refresh the overlay from the
  new baseline's `ports/abseil/` and keep the one-line portfile change.
- curl comes from an overlay port too, `cmake/ports/curl/`: the baseline port
  plus, on Linux only, `-DCURL_LIBCURL_VERSIONED_SYMBOLS=ON`. Upstream's CMake
  build defaults to unversioned symbols, so vcpkg's `libcurl.so.4` would carry
  no `CURL_OPENSSL_4` node -- distro libcurls have one, and every binary they
  link records it. See "Dependency linkage" below. When bumping
  `builtin-baseline`, refresh the overlay from the new baseline's `ports/curl/`
  and keep the guarded `list(APPEND OPTIONS ...)` splice.
- ftxui comes from an overlay port too, `cmake/ports/ftxui/`: the stock 7.0.3
  port plus three patches (applied in this order):
  - `minimal-ftxui-frame-diff.patch` — one requirement pass per frame
    instead of two, identical-frame write skip, dirty-region write;
  - `minimal-ftxui-event-loop.patch` — the event loop blocks in `poll()`
    on terminal input / posted tasks / due delayed tasks instead of
    waking at ~60 Hz, and the unconditional 15 ms animation self-repost
    is gated (removed: a constant ~1.5% CPU burn whenever a session was
    open, idle or not);
  - `minimal-ftxui-dirty-rows.patch` — per-row cell hashing; only rows
    whose content changed are serialized (`Screen::ToStringRow`) and
    written. Net effect measured: streaming CPU ~3% → ~0.2%, silent tool
    run ~1.9% → ~0.3%, idle-with-session ~0.4% → ~0.2%, terminal write
    bandwidth −99%.
  All three only change WHAT is written and how often the loop wakes,
  never WHAT is composed. `MINIMAL_FTXUI_DIFF=0` in the client's
  environment restores upstream write-everything behavior. When bumping
  `builtin-baseline`, refresh the overlay from the new baseline's
  `ports/ftxui/` and rebase the patches (they apply in the order above).
- Disk usage: vcpkg cleans each port's transient `buildtrees/` and
  `packages/` entries right after it installs (`VCPKG_INSTALL_OPTIONS`,
  set in `CMakeLists.txt`), so `.vcpkg/` stays small instead of accumulating
  ~25 GiB. What persists is the binary cache (`~/.cache/vcpkg` — compressed
  per-port packages that make rebuilds free) and the installed tree
  (`build/vcpkg_installed/`). A **failed** port keeps its buildtree for log
  inspection — cleanup only happens on success. The flags are appended to
  `VCPKG_INSTALL_OPTIONS` only when absent, so you can manage them yourself by
  passing `-DVCPKG_INSTALL_OPTIONS=...` explicitly; `make vcpkg-clean` reclaims
  leftovers from older runs (pre-flag checkouts can hold ~20 GiB of them).

## Build

```sh
cmake --preset default          # configure (vcpkg toolchain, RelWithDebInfo)
cmake --build --preset default  # build
```

or, equivalently, `make build` (see the root `Makefile`, which only wraps the
presets). First configure takes a while — vcpkg builds the whole dependency
tree. Subsequent builds are incremental.

### Presets

| Preset | Binary dir | Description |
|---|---|---|
| `default` | `build/` | vcpkg toolchain, RelWithDebInfo, client + tests |
| `debug` | `build-debug/` | Debug build |
| `server-only` | `build-server/` | `MINIMAL_BUILD_CLIENT=OFF` — no TUI client, and no tests (the suite covers the client) |
| `asan` | `build-asan/` | AddressSanitizer, first-party code *and* dependencies instrumented (`arm64-osx-asan` overlay triplet in `cmake/triplets/`) |
| `tsan` | `build-tsan/` | ThreadSanitizer, same approach (`arm64-osx-tsan`) |

Every preset inherits `default`, so all of them need a vcpkg checkout — via
`$VCPKG_ROOT` or the one `./configure` bootstraps into `./.vcpkg`.

### CMake options

| Option | Default | Description |
|---|---|---|
| `MINIMAL_BUILD_CLIENT` | `ON` | Build the FTXUI TUI client (`minimal`) |
| `MINIMAL_BUILD_TESTS` | `ON` | Configure the Catch2 test suite (its binaries are excluded from the default target; build `minimal_test_binaries`). Needs `MINIMAL_BUILD_CLIENT`: the suite covers the client |
| `MINIMAL_PLUGIN_INSTALL_DIR` | `<libdir>/minimal/plugins/server` | Install location for bundled server plugins |
| `MINIMAL_CLIENT_PLUGIN_INSTALL_DIR` | `<libdir>/minimal/plugins/client` | Install location for bundled client plugins |
| `MINIMAL_RUNTIME_DEP_INSTALL_DIR` | `<libdir>/minimal/runtime` | Install location for the gathered vcpkg runtime libraries (never `<libdir>` itself -- see "Dependency linkage") |
| `MINIMAL_WERROR` | `OFF` | Treat warnings in minimal's own code as errors (`-Werror`). CI builds with it `ON`; see "Warnings" |

### Warnings

minimal's own targets -- core, bundled plugins, tests and their fixtures --
build with `-Wall -Wextra`, and the tree is kept at zero warnings under both
Clang and GCC. CI enforces it: its builds configure with
`-DMINIMAL_WERROR=ON` (Linux on every push and PR; macOS too on pushes to
main, the weekly run and a manual run), so a new warning fails the PR. To build the same way locally:

```sh
cmake --preset default -DMINIMAL_WERROR=ON
```

The flag never reaches dependencies (vcpkg ports, the FetchContent'd
tree-sitter grammars, the protoc-generated sources) or user plugins
(`minimal_add_user_plugin` gives them the warnings without `-Werror`). It is
off by default because a newer compiler can add a warning class, and that
must not stop anyone building a release.

CI's compiler is GCC 13 (Ubuntu 24.04), which warns where Clang does not:
`-Wmissing-field-initializers` also for designated initializers (give the
member a default -- `std::string name{};` -- rather than spelling every field
at the call site), and, in the test binary's precompiled-header TUs, a false
`-Warray-bounds` on `"literal" + std::string(n, c)` with a constant `n` past
the small-string size (start from `std::string("literal")` instead).

## Tests

Test binaries are not in the default build target, so `make build` skips them.

```sh
make test                # builds the test binaries, then runs ctest
make build-tests         # build everything including tests (= make build TESTS=1)
# by hand:
cmake --build --preset default --target all minimal_test_binaries
ctest --preset default
```

The configure step uses ccache when it is installed. The test binary compiles
with a precompiled header, and ccache caches the TUs that use one only with
`sloppiness = pch_defines,time_macros` in its config (`ccache --set-config
sloppiness=pch_defines,time_macros`, or `CCACHE_SLOPPINESS` in the
environment); without it they still build, uncached. CI sets it.

Use `ctest --preset asan` / `ctest --preset tsan` with the sanitizer builds.
The asan test preset sets
`ASAN_OPTIONS=detect_leaks=0:detect_stack_use_after_return=1`: the second
catches a callback a background thread still holds after the frame it points
into returned, every run instead of only when that stack is reused. Sanitizer
presets instrument dependencies too, so the first configure is slow; that is
the point — leaks and races inside a dependency are still bugs that bite the
harness.

## Install

```sh
make install                       # installs the default (build/) tree
# or directly:
cmake --install build --prefix /usr/local
```

`DESTDIR` is honored for staged packaging. **A non-empty `DESTDIR` skips config
seeding** (below): a staging root has no user whose home it should write into.
Seed on the target machine by running the server once, or by hand.

### What gets installed

```
<prefix>/bin/minimal                              TUI + headless client (one binary)
<prefix>/bin/minimal-server                       the server
<prefix>/lib/libminimal_server_core.0.dylib|.so.0   shared core, plugins link it
<prefix>/lib/libminimal_client_core.0.dylib|.so.0
<prefix>/lib/libminimal_proto.0.dylib|.so.0         generated protobuf/gRPC bindings
<prefix>/lib/minimal/runtime/                       vcpkg dependencies (shared, see above)
<prefix>/lib/minimal/plugins/server/                bundled server plugins (*.so|*.dylib)
<prefix>/lib/minimal/plugins/client/              bundled client plugins
```

Binaries, cores, plugins, and the vcpkg libraries carry RPATHs relative to
their own location (`@loader_path` / `$ORIGIN`), so the installed tree is
relocatable — no `ldconfig`, no install-name fixing. The dependency libraries
are gathered by the `minimal_runtime_deps` runtime-dependency set. Only files
from the vcpkg installed tree are copied; system libraries are never bundled.

**Plugins a release drops are removed.** `cmake --install` otherwise never
uninstalls, and a bundled plugin left behind by an upgrade would fail its ABI
check, which is fatal at server startup. So every install ends by deleting
the modules in `<prefix>/lib/minimal/plugins/{server,client}/` that this
build does not produce (and any stale `.disabled-by-default` marker), and
every build does the same in the build tree's `plugins/`
(`cmake/PruneBundledPlugins.cmake`). A server-only build installs no client,
so it leaves the client plugin dir to the client that owns it. The user
plugin dir (`<config>/plugins/`) is never touched. On the next start, the server drops such a plugin's
`plugins.json` entry and says so once (the client likewise in
`client-plugins.json`); entries for user plugins stay. Both files carry
`"retire_missing_bundled": true`, written on every rewrite. When several
builds share one config dir — an installed server and a build-tree one with
different plugin sets — set it to `false` in each file: each build would
otherwise drop the other's entries, and a plugin you disabled would come
back enabled. Deleting the stale modules is not affected.

One-time cleanup on a machine that ran an install of a tree older than the
`minimal/runtime` split: `cmake --install` never uninstalls, so the libraries
the old layout dropped into `<prefix>/lib` are still there and still shadow the
system ones once `ldconfig` runs. Remove them by hand, then refresh the cache:

```sh
sudo rm /usr/local/lib/libcurl.so.4*   # and any other vcpkg-era lib* leftovers
sudo ldconfig                          # Linux only
```

## Config seeding

At install time, `cmake/SeedConfig.cmake` copies `bundled/` — default
`settings.json`, `providers.json` + example, `hooks.json` + example,
`keybindings.json`, `ui.json`, `themes/`, `agents/`, `prompts/`, `skills/`,
`cost-rates.json`, `decision-advisor.json` — into the user's config dir, resolved in the same order the
server uses at runtime:

1. `$MINIMAL_CONFIG_DIR`
2. `$XDG_CONFIG_HOME/minimal`
3. `$HOME/.config/minimal`

**Seeding never overwrites an existing file** — once seeded, a file is
the user's. Seeding records each file's sha256 in `<config dir>/.bundled.sha256`;
a bundled file's version *is* its content hash. On a later install, seeding
lists the files this release changed and leaves them alone -- unless the
config dir needs migrating (below), when the install applies the update
first. To pick them up:

```bash
cmake --build build --target check-config    # report only
cmake --build build --target update-config   # apply
```

`update-config` replaces a file only when its hash still matches the recorded
one (you never touched it). A file you edited is left as is, and the new default
is written beside it as `<file>.bundled-new` for you to merge by hand. It's
offered once and then stays quiet until a later release changes the file again.
A config dir seeded before the record existed has no baseline, so every file
that differs from the bundle is offered once. Files the bundle no longer ships
are reported and never deleted. `providers.json` is never offered because its
bundled copy is only a placeholder.

### Migrating a config dir from an earlier release

A release that changes a config shape refuses the old one, naming the
conversion: `minimal-server --migrate-config`. What 1.2 changed, and what it
converts, is in `docs/CONFIGURATION.md`, "Upgrading to 1.2"; the earlier move
from `permissions.json` to per-plugin permissions is in its "Upgrading from
`permissions.json`".

**`make install` runs it** (`cmake/MigrateConfig.cmake`), once the new
binaries are in place: it asks `minimal-server --migrate-config --dry-run`
whether anything would change, and only then (1) applies `update-config`,
so the bundled files you never edited become the new release's instead of
being converted -- a file the migration rewrote no longer counts as
unedited, and could then only be offered as `<file>.bundled-new` -- and (2)
runs the migration on what remains, as the config dir's owner under `sudo`.
A config dir with nothing to convert is left as it is. The same steps by
hand, in the same order, for a config dir that is not the installing user's
(another account, another `MINIMAL_CONFIG_DIR`):

```bash
cmake --build build --target update-config   # first: refresh the bundled files you never edited
minimal-server --migrate-config --dry-run      # show what would change
minimal-server --migrate-config                # rewrite
```

The migration rewrites the resolved config dir (run it with
`MINIMAL_CONFIG_DIR` set for another one), backing each file it rewrites up as
`<file>.pre-migrate` (a file it renames is moved, not copied); anything that cannot be carried exactly is reported, and
a project's own files are reported, never rewritten. It never opens the data
dir's stores, so a server already running does not block it.

Runtime state (SQLite session store, logs, plugin data) lives in the
data dir: `$XDG_DATA_HOME/minimal` or `$HOME/.local/share/minimal`.

Seeding tells you when `providers.json` is still empty — that is the one thing
it cannot do for you; see `providers.example.json` and
`docs/CONFIGURATION.md` for the format.

## Rebuilding plugins

Plugins are **source-compatible, not binary-compatible**: they are rebuilt
together with the harness, and both host and plugin bake the same ABI tag,
`<compiler-id>-<compiler-version>-cxx20-<system>-<processor>-<build-type>-<git-revision>`.
A mismatched tag refuses to load — after pulling a new revision, rebuild rather
than reusing plugin artifacts from an old build tree.

The same tag guards the client/server boundary. Every client asks the server
for its build (`GetServerInfo`) right after connecting and refuses a different
one; the refusal names both builds and the way out. Because the tag carries the
git revision and the build type, a refusal follows:

- any new commit or branch checkout, once the client is rebuilt and a server
  from before is still idling (stop it with the `kill <pid>` the refusal
  prints, or wait for its idle exit);
- a Debug and a Release tree sharing the default socket;
- a client that spawned a `minimal-server` that was not rebuilt with it (a
  stale sibling binary, or `MINIMAL_SERVER_BIN` pointing at another build) —
  the refusal names the binary to rebuild, and stops the server it started.

`--allow-version-mismatch` connects anyway. A failure to *ask* (a timeout, an
auth refusal) is not a mismatch: the client warns and connects, and the first
real call reports its own error. Bundled plugins fail the server's startup
sanity check if they do not load; user plugins only warn.

## User plugins

Plugins developed outside this repo (your own, or cloned third-party ones)
are registered under `user-plugins/{server,client}/<name>` — a gitignored
tree of plugin directories, symlinks into your own plugin repos, or clones.
The harness build compiles them with the same toolchain and ABI tag and
deploys every rebuild into the config dir (`<config>/plugins/`,
`<config>/client-plugins/`); they start disabled and are enabled in
`plugins.json` / `client-plugins.json`.

```sh
scripts/new-plugin.sh my-plugin        # scaffold (add --client for client side)
scripts/new-plugin.sh --link ../my-plugins/server/my-plugin   # register an existing dir
```

See `docs/PLUGINS.md`, section "User plugins", for the full story, including
the `MINIMAL_USER_PLUGIN_DEPLOY_DIR` override for CI.
