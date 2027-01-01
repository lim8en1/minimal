# compaction-structured

The `structured` compaction strategy: when the context is compacted, the
summarizer answers through a strict `record_summary` tool call whose fields
become typed sections of the summary — `current_task`, `user_instructions`, `done`, `next_steps`,
`topics`, `important` (`{name, why, how}`; the strict schema requires all
three, and a blank `how` renders without its suffix), `lessons`, `future_tasks`.

## What it adds

`minimal_plugin_register_compaction_strategies` → `"structured"`: core's cut
selection, this summarizer, and `record_summary` as the strategy's request
tool. Core keeps that tool on every main request (the summarizer request is
the main request plus one instruction, so it stays a prompt-cache hit) and
answers a stray call outside a compaction with a no-op error.

A model that answers in text instead gets a framed free-text summary
(logged), and a missing or unparseable instruction file (logged) degrades to
core's free-text summarizer. A custom compression prompt (preset
`compression_prompt:` or `/compact <name>`) is sent in place of this plugin's
instruction, with the session's tools unchanged: its text reply, under the
same framing line, is the summary, and if the model calls `record_summary`
anyway, that call is. A blank custom prompt is refused, as core refuses it.
Text beside a call to another tool is the model carrying on with its task,
not a summary: the compaction is skipped and retried next turn.

## Configuration

- `settings.json` `compaction.compaction_strategy: "structured"` (what the seeded
  `settings.json` sets; the built-in default is `summarize`) or a preset's
  `compaction_strategy: structured`.
- `prompts/compression-structured.md` — the instruction and field guidance,
  read at load and again at every session start and `/reload` (the
  reloadable `compaction`), so an edit reaches the next compaction without
  a restart. Whether the strategy is on is fixed at load: a file that was
  blank (no strategy) or is blanked now takes a restart, and `/reload`
  says so; the text in use stays until then.

## Disabled

A setting or preset naming `structured` warns at startup and compacts with
core's `summarize`.
