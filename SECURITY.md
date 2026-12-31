# Security Policy

## Reporting a vulnerability

Please do not open a public issue for security problems. Use GitHub's private
reporting instead: the **Security** tab of this repository, then
**Report a vulnerability**.

Include the affected version or commit, reproduction steps, and the impact you
expect. This is a single-maintainer project; expect an initial response within
about a week.

## Scope

`minimal` runs a local, single-user server that executes tools (including shell
commands) on the user's behalf, gated by per-plugin permission rules
(`plugins.d/<plugin>.json` `"permissions"`, agent presets, each plugin's
`permission.hpp` defaults). In scope: permission or confinement bypasses,
sandbox/path-escape bugs, credential leakage (config, logs, session storage),
and memory-safety issues in the server, client, or bundled plugins. Out of scope: behavior that requires the user to
disable permissions (`--dangerously-bypass`) or to install an untrusted plugin,
and the helpers a repository configures git to run (below).

## Repository content

A cloned repository can ship its own agents, skills and commands. By default
(`project_local.mode: "trusted"` in `settings.json`) these are **not loaded**
until the user runs `/trust-directory` for that repository; project-local
presets that do load can only narrow permissions, never widen them. Setting the
mode to `"all"` removes this gate and is the user's explicit choice. See
`docs/CONFIGURATION.md`, `project_local.*`.

## Reviewing an untrusted repository

The read-only presets (`explore`, `plan`, `review`, `review-lead`,
`review-node`) run repository-confined `git` through bash, with git's options
that run another program (`--ext-diff`, `--textconv`, …) denied. Git still
runs the helpers a repository configures for itself, with no option at all:
`core.fsmonitor`, `diff.external`, textconv and filter drivers (chosen per path
by `.gitattributes`), and hooks. They run as the user. This is git's design,
and the bash permission rules are not a sandbox (`docs/CONFIGURATION.md`,
"Defaults, per plugin"): review an untrusted repository in an isolated
environment (a container or VM, or a throwaway user).
