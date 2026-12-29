# session-status

The status bar's usual segments.

## What it adds

Status segments, each rendered from the focused tab's state the host hands
every segment (`plugins::TabStatus`) -- `{model_metadata}` from the server's
(`HostUi::ModelCatalog`):

| id | shows | gives way |
|---|---|---|
| `{permission_mode}` | the run mode; a staged change as `→ mode`; red for bypass | last |
| `{activity}` | thinking / running `<tool>` (with a spinner) / waiting / error / cancelling, tinted by state | |
| `{model_metadata}` | `fetching model metadata`, muted, while the server fetches a model listing, a metadata catalog or a price list; whichever tab is focused | |
| `{model}`, `{agent}` | what the session runs with; a staged choice as `→ value` | |
| `{tokens}` | context use, `62k/200k · 31%`, tinted as the window fills | |
| `{paused}` | `paused`, when the agent is suspended | |
| `{watching}` | `watching`, while the tab only watches a session another client drives (until its first input) | |
| `{retention}` | the session's retention class and how long after its last activity it is kept, when not forever: `runs · 7d`, `scratch · at end`. `nightly · ?`, tinted for attention: a class the server no longer defines, so the session is never purged. Nothing for `keep` | second |
| `{members}` | the tab's unit once it has runs besides its root: `5 in unit · 2 running · 1 waiting · 1 failed`, tinted for attention while one waits on you, else as an error while one failed | |
| `{session}` | the session's name; a value the bar may cut short | fourth |
| `{member}` | where the run the chat shows sits in its unit: the root and its launcher, any between as `…` (`in auth-refactor › … › explore-api`; nothing for the root); cut short like `{session}` | third |
| `{version}` | the build | first |

Each segment places itself (left: `version` 2, `session` 4, `member` 5, `watching` 6,
`activity` 10, `members` 15, `tokens` 20; right: `model_metadata` 5, `model` 10, `agent` 20,
`permission_mode` 30, `retention` 35, `paused` 40). `ui.json`'s
`status_segments` moves or hides any of them (docs/CONFIGURATION.md "The
status bar"); `version`, `retention`, `member` and `session` drop first when
the bar is too narrow.

## Configuration

None.
