# sdk-tools

Tools whose implementation lives in a connected SDK client (the Python SDK,
`minimal-sdk`, or any client speaking the protocol below). A client declares
**toolsets**; each is published as the tool group `sdk__<toolset>__` and is a
member of the tool source `sdk`. A preset opts in like it does for MCP, in
this plugin's entry's `options`:

```yaml
plugins:
  sdk-tools:
    options: {toolsets: [calc]}
```

Without `toolsets` a preset gets none; another key in the options, or a
toolset that is not a name, fails its resolve. The entry takes no
`enabled_tools`: its tools are its toolsets'.

The model then sees `sdk__calc__add` and friends. A call is pushed to the
client over the generic plugin channel, the client runs its function, and its
answer becomes the tool result. Nothing runs in the server process.

The plugin is inert until a client subscribes. A toolset no client serves has
an empty group: a session whose preset names it gets a notice at start, and
the tools appear the moment a client serves them.

## Protocol (version 1)

All payloads are JSON over `PluginSubscribe` / `PluginCall` with plugin name
`sdk-tools`.

**Serve** -- `PluginSubscribe sdk-tools serve`:

```json
{"protocol": 1,
 "toolsets": [{"name": "calc",
               "tools": [{"name": "add", "description": "...",
                          "input_schema": {"type": "object", "properties": {...}}}]}]}
```

`"protocol"` is required and must be `1`, the version this server speaks;
any other value is refused with a message naming it: a number as sent,
anything else by its JSON type, or that it is missing (or that the request is
not a JSON object). Names use
`[A-Za-z0-9_-]`, no `__`, no trailing `_`; the full tool name is at most 64
characters. Several clients may serve one toolset only with identical
declarations (the order tools are listed in does not matter); a different
declaration under a served name is refused.

The subscription then pushes:

| Push | Meaning |
|---|---|
| `{"type":"ready","token":T,"protocol":1}` | first, before any call (the toolsets are published only after it); `T` identifies this client in every call |
| `{"type":"call","call_id","session_id","tool_use_id","toolset","tool","input"}` | run a tool |
| `{"type":"cancel","call_id"}` | the turn was cancelled, or the call timed out: stop, no answer needed |
| `{"type":"heartbeat"}` | liveness; ignore |

**Calls** -- `PluginCall sdk-tools <method>`:

| Method | Payload | |
|---|---|---|
| `result` | `{token, call_id, content, is_error?, display?}` | answer a call; `content` is text (any other JSON is sent as its text) |
| `bind` / `unbind` | `{token, session_id}` | route that session's calls (and its subagents') to this client; the last bind of a session wins |
| `hello` | `{}` | `{"plugin":"sdk-tools","protocol":1}`: is the plugin loaded |
| `status` | `{}` | see below |

`status` answers:

```json
{"protocol": 1,
 "connections": [{"toolsets": ["calc"], "pending_calls": 0, "bound_sessions": 1}],
 "toolsets": {"calc": {"servers": 1, "tools": ["sdk__calc__add"]}},
 "remembered": ["calc"]}
```

`connections` has one entry per connected client, `toolsets` one per
toolset served now (`servers`: how many clients serve it), and `remembered`
every toolset ever served on this server.

A client that disconnects has its pending calls failed and its bindings
dropped; a toolset it was the last server of is unpublished.

**Routing.** Tool groups are global, so each call is routed by its session:
the client that bound the session, else the client that bound its nearest
ancestor over child sessions' launch links (subagents; a `minimal run`
binds its own), else the toolset's only server. A binding counts only if
its client serves the called toolset: one that does not is passed over, at
the session and at every ancestor alike. With several servers
and no binding the call waits `bind_wait_ms` for one, then fails; a call to a
toolset no client serves fails at once.

## Configuration

`plugins.d/sdk-tools.json`:

| Key | Default | |
|---|---|---|
| `call_timeout_ms` | 600000 | how long one call waits for its client |
| `bind_wait_ms` | 2000 | how long an unroutable call waits for a bind |

Toolsets ever served are remembered in the plugin's KV store, so a preset
naming one is not flagged by the startup sanity check before any client has
connected.

## Permissions

The tools are the connected client's own code, which a preset opted into, so
every `sdk__` tool defaults to **allow** (`kDefaultToolsetMode` in
`permission.hpp`). `plugins.d/sdk-tools.json` can redefine that default
(rarely needed):

```json
{"permissions": {"default": "ask",
                 "toolsets": {"calc": "allow"},
                 "tools": {"sdk__calc__divide": "deny"}}}
```

A preset's `sdk-tools: {permissions: {toolsets: {...}, tools: {...}}}` entry
sets the same rules. Each side answers with its most specific rule (tool, then
toolset, then -- for the defaults -- default); a trusted preset's answer wins,
and an untrusted (project-local) preset's answer applies only where it is
stricter than the operator's answer (plugins.d: its most specific rule, else
its default), so it can narrow but never widen. `/permissions` marks
`(ignored: widens)` an untrusted preset's rule that would widen the
operator's answer wherever it applies.

The startup check warns about a rule naming a toolset no client has served
on this server yet (a typo, or a client not run yet). The check runs at
startup: once a client has served the toolset, later startups no longer warn.
If the plugin's store cannot be read, nothing is checked (and `status`'s
`remembered` lists only what was served since the start).
