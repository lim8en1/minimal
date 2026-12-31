# commands-core

The built-in `/-commands`, as one plugin.

## What it adds

| Command | Usage | What it does |
| --- | --- | --- |
| `/help` | `/help [command]` | Lists all registered commands (including plugins loaded after this one), or explains one. Runs beside a turn; answers even on a sessionless tab. |
| `/compact` | `/compact [prompt]` | Summarizes the older half of the conversation into one message. The transcript is kept. With a name, uses `prompts/<name>.md` as the summarization prompt for this compaction only (auto-compaction and bare `/compact` keep the active preset's prompt). |
| `/clear` | `/clear` | Forgets the conversation so far (asks for confirmation). The transcript on disk is unchanged — what the model sees and what scrollback shows are different things. A later rewind or step back stays after the clear (one to an earlier message is refused), and redo brings back only what was discarded after it. |
| `/reload` | `/reload` | Re-reads this session's agent preset, its starter's prefix (a subagent's `prompts/subagent.md`), its context sections (project instructions, memory, ...), skills, commands and the compaction prompt from disk, and applies them all at once. Typed mid-turn, it pauses the turn at its next tool-call return, applies there, and the turn continues. The model is not told. The answer lists what changed and about how many tokens the next request re-sends without the provider's prompt cache, or says nothing changed (the cache is kept); what did not load; and the sessions this one launched, which it leaves alone (`/reload` in their tabs). A preset that no longer loads leaves the session unchanged and says why. Headless: `minimal run --resume <id> /reload`. |
| `/agent` | `/agent [name\|default]` | Bare form opens the agent-preset picker; with a name, switches the session's preset. `default` switches to the preset a new session would start on now (`settings.json` `default_agent_preset`, else the only preset). |
| `/model` | `/model [provider/model\|default]` | Bare form opens the model picker; with a `<provider>/<model>` reference, switches the session's model. The choice is recorded on the session, so a later `/agent` re-applies it rather than resolving it away. `default` clears that choice and returns to `settings.json` `default_model`. |
| `/sessions` | `/sessions` | Opens the session picker. Runs beside a turn; needs no session. |
| `/think` | `/think [variant\|off]` | Bare form lists the current model's reasoning-effort variants; with a name, switches to `<model>@<name>`; `off` returns to the base model. If a `/model` choice is in force the variant replaces it (recorded on the session); otherwise only the current preset's model changes. A later `/agent` carries the current model over either way. |
| `/subagents` | `/subagents` | Opens the subagent picker for this session's children. Runs beside a turn. |
| `/rename` | `/rename <name>` | Renames this session (the raw tail, spaces allowed); an explicit name is never overwritten by `auto-naming`. |
| `/retention` | `/retention [class]` | Bare: the retention class this session is kept under (a subagent: its own, which it took from its root when it was created), why, and the classes there are. With a class: sets it (`keep`, or one `settings.json` `sessions.retention_classes` defines); the status bar's `{retention}` follows. |
| `/permissions` | `/permissions [revoke <key>\|all] [check <tool> <json-input>]` | Shows this session's effective permission rules and grants; revokes grants; dry-runs a call through the gate. |
| `/trust-directory` | `/trust-directory` | Trusts this project's git root (asks for confirmation): its own agents, skills and commands load in every session under it (`project_local.mode: "trusted"`). Takes effect for what is resolved from now on. |
| `/untrust-directory` | `/untrust-directory` | Records "not trusted" for this project's git root: its own content stops loading, and the startup question is not asked again. |
| `/secret` | `/secret set <name> <value> [--host <host[:port]>]...` · `import [--type <format>] <path>` · `list` · `delete <name>` | Manages the named secrets in the data dir's `secrets.json` (mode 0600), referenced from any key field as `secret:<name>` (docs/CONFIGURATION.md § Secrets). `--host` binds where the value may be sent. `import` reads a key file a service handed out (at most 64 KiB; `~/` is home, a relative path is under the session's directory; JSON, or dotenv `KEY=VALUE` lines when it does not open with `{` or `[`) in a format a plugin provides (a `SecretImporter`, Provided as `core.secret_import.<type>`): detected when exactly one format claims the file, else named with `--type`; stored like `set`, with the format's hosts and next steps. Takes effect on the next request; no output shows a value. |

## Configuration

None. The plugin registers its commands at startup and nothing else.

## Notes

- `/secret import` resolves its importers when it runs, through the services
  pointer handed to the plugin at registration, so a format plugin loading
  after this one counts. With no format plugin loaded it says so and points
  at `/secret set`. A detection failure is answered with the exact
  `--type` command to run, naming the path as typed:

  ```
  Could not automatically detect the format of the file.
  The following formats were found compatible: a, b.
  Please use /secret import --type <selected-format> key.json to import this configuration
  ```

  With no match the middle line is `Known formats: <every format>.` instead.

- A file that does not open with `{` or `[` is read as dotenv (`dotenv.hpp`)
  into a flat JSON object of strings, so importers see one shape either way
  and the `SecretImporter` contract stays JSON. `KEY` is
  `[A-Za-z_][A-Za-z0-9_]*` after an optional `export `. Values may be single-
  or double-quoted; double quotes unescape `\"`, `\\` and `\n`. An unquoted
  value drops a ` #` comment. Blank lines and comments are skipped, and a
  repeated key's last value wins. Any other line refuses the file as
  `neither JSON nor dotenv`, naming the line number and the key only: a line
  that is not `KEY=VALUE` may be a bare key, so it is never quoted.

- `/restart-shell` is deliberately NOT here: it resets tools-bash's per-session
  state, so it belongs to tools-bash. Command placement follows ownership of
  the state a command touches.
- `/subagent-model` is not here for the same reason: the model a session's
  children run on is the `subagents` plugin's state (its storage), so the
  command is that plugin's (plugins/server/subagents/README.md).
- `/agent` never switches models: the session's current model (a `/model`
  choice, or the one it started on, at any `/think` effort) carries over. A
  preset's own `model:` applies only when it is spawned as a subagent.
