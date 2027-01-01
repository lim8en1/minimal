# mcp

The MCP client. Each `mcps.json` server is a member of the tool source `mcp`:
a preset that lists it (`plugins: {mcp: {options: {servers: [github]}}}`)
gets its tools as `mcp__<server>__<tool>`. Without `servers` a preset gets
none; another key in the options, or a server that is not a name, fails its
resolve, and a server `mcps.json` does not define warns at startup. The
`mcp` entry takes no `enabled_tools`: its tools are its servers'. `channels.json` channels are external signal
channels delivered through core's signal router. Also `/mcp`, and the
`mcp.endpoint` the `mcp-view` picker reads. Limits are in
`plugins.d/mcp.json` (`connect_timeout_ms`, `request_timeout_ms`,
`max_list_pages`, `restart_cooldown_ms`); the file formats are in
[docs/CONFIGURATION.md](../../../docs/CONFIGURATION.md#mcpsjson). Disabled,
nothing MCP remains.

One response is at most 16 MiB over stdio or as a plain JSON HTTP body; an
HTTP server that answers as an SSE stream is held to 1 MiB per event, the
shared SSE parser's bound. A tool result's text is cut at 1 MiB either way.

## Permissions

MCP tools are ruled per server, by this plugin's own permission model rather
than the standard slice: a server's tools reach whatever the server reaches,
which only you can vouch for. The defaults (`plugins.d/mcp.json`) and a
preset set different keys:

| Key | Where | Default |
|---|---|---|
| `default` | `plugins.d` | `ask` -- a server no rule names |
| `transport` | `plugins.d` | none -- `{"local": mode, "remote": mode}` (local = stdio, remote = http) |
| `servers` | preset | none -- `{"<server>": mode}` |
| `tools` | both | none -- `{"mcp__<server>__<tool>": mode}` |
| `signals` | both | none -- `{"<channel>/<signal>" or "<channel>" or "*": mode}` |

A tool's mode is the preset's rule on its full name, else the preset's
`servers` rule; else the defaults' rule on its full name, else its server's
transport, else `default` -- the preset beats the defaults, and a rule on a full
name lets `get_issue` be allowed while `delete_repo` asks. A channel
signal resolves by its own key, then its channel, then `*`; with no rule it
is delivered (the subscription consented). A project-local preset can only
narrow what the defaults give.

```json
{ "permissions": { "default": "ask", "transport": { "local": "allow" },
                   "tools": { "mcp__github__delete_repo": "deny" } } }
```

```yaml
plugins:
  mcp:
    options: { servers: [github] }
    permissions: { servers: { github: allow }, tools: { mcp__github__merge_pr: ask } }
```

The first block is `plugins.d/mcp.json` (the defaults); the second a preset's
entry: which servers it gets (`options`), and their rules (`permissions`). Default:
[permission.hpp](permission.hpp); resolution:
[mcp_permission_model.hpp](include/minimal/mcp/mcp_permission_model.hpp);
how presets and defaults combine: [docs/CONFIGURATION.md](../../../docs/CONFIGURATION.md#permissions).
