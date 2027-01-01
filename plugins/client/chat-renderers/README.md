# chat-renderers

How each kind of chat row and display payload looks.

## What it adds

A renderer for every chat row kind -- your messages and the assistant's
(markdown, through the markdown engine), thinking, tool activity, attached
files, system notes, agent/model switches, compactions, delivered signals --
and for every display payload kind a tool can send: diffs and files (syntax
highlighted), processes, markdown. Long rows split into chunks so they scroll
smoothly.
Tool output, commands, diff and file lines keep their spacing (columns stay
aligned), and a line too long for the row continues on the next under a `↪`
marker instead of being cut at the edge. An expanded tool row -- or process --
shows at most 12 lines (2 KiB) of what was run, then how many more.

A delivered signal -- a schedule's prompt, another session's message, an
MCP channel event -- is not "you": it reads as a labelled notice, a bold
`↯ scheduler · prompt` header in the system colour with the signal's details
muted beside it, and what it said under it, as markdown:

```
↯ scheduler · prompt  due 2026-12-31 17:42 · schedule sch-3
(This scheduled prompt is late: it was due at 2026-12-31 17:42.)

Late check: say whether you were late.
```

Every one is registered as a fallback: a plugin that claims one kind (say,
its own look for tool activity) replaces just that one, with no conflict.
Disabled, a row with no renderer reads as its plain text.

## Configuration

None.
