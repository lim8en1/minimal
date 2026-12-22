# tools-web

`web_fetch` and `web_search`. One plugin, two tools: they share the HTTP
client, settings parsing, URL policy, and truncation path.

## What it adds

- **Tools**: `web_fetch` (URL → text, with redirects and truncation) and
  `web_search` (one configurable JSON search API).
- **A permission model** for both tools: per-HOST rules (see Permissions
  below). Allowing a sandboxed `bash` does not allow fetching URLs, and
  allowing a host does not allow `bash`: each plugin rules on its own tools.
- `web_search` registers only when `search.api_url` is set (a restart
  field): without a backend the model never sees the tool, rather than
  spending calls on one that can only say "not configured". The config check
  reports "web search is off".

## Configuration

The plugin's own file, `plugins.d/<name>.json` (one per plugin, beside `plugins.json`), one sub-object
per tool. Every field is optional; an unknown field (top level, `fetch` or
`search`) keeps the plugin from loading, naming the field.

`plugins.d/tools-web.json`:

```json
{
  "fetch": {
    "timeout_ms": 15000,
    "max_redirects": 5,
    "default_max_bytes": 65536,
    "max_bytes": 262144,
    "allow_private_hosts": false
  },
  "search": {
    "api_url": "http://localhost:8888/search",
    "api_key": "secret:searxng",
    "default_max_results": 5,
    "max_results": 20,
    "timeout_ms": 10000
  }
}
```

| Key | Default | Meaning |
| --- | --- | --- |
| `fetch.timeout_ms` | `15000` | Hard wall-clock bound on a fetch, every redirect hop included. A cancelled turn stops a transfer mid-hop. |
| `fetch.max_redirects` | `5` | Redirect follow limit. |
| `fetch.default_max_bytes` | `65536` (64 KiB) | Text returned when the model supplies no `max_bytes`. |
| `fetch.max_bytes` | `262144` (256 KiB) | Absolute ceiling on the model-supplied `max_bytes`; a ceiling below `fetch.default_max_bytes` is a config error. |
| `fetch.allow_private_hosts` | `false` | Loopback/private/link-local hosts (including the cloud-metadata address `169.254.169.254`) are refused by default — the URL comes from the MODEL. Set true only for a trusted internal network. |
| `search.api_url` | *(empty = no `web_search` tool)* | Queried as `GET <url>?q=<query>&count=<n>` (`&q=` when the URL already has a query string); must return `{"results": [{"title", "url", "snippet"}, ...]}`, with `content` accepted in place of `snippet`. SearXNG works directly (below); a vendor whose API differs needs a thin adapter in front of it. |
| `search.api_key` | *(unset)* | A key reference (docs/CONFIGURATION.md § Secrets: `"secret:NAME"`, `"env:NAME"`, or a literal), sent as `search.auth` says. A stored secret is read per search; an `"env:"` variable that is UNSET fails each search, naming the variable. Unset = no header (a local SearXNG needs none). |
| `search.auth` | `bearer` | `bearer`: `Authorization: Bearer <key>`. `basic`: the key is `user:password`, sent as HTTP Basic auth -- for a SearXNG behind a reverse proxy's password. `basic` without `api_key` is a startup error; a key with no `:` fails each search, never sent. |
| `search.default_max_results` | `5` | Result count when the model supplies none. |
| `search.max_results` | `20` | Absolute ceiling; with `search.api_url` set, a ceiling below `search.default_max_results` is a config error. |
| `search.timeout_ms` | `10000` | Hard wall-clock bound. |

### SearXNG

[SearXNG](https://docs.searxng.org) is a self-hosted metasearch engine (it
queries Google, Bing, DuckDuckGo, ... and merges the results); no API key.

```sh
docker run -d -p 8888:8080 -v ./searxng:/etc/searxng searxng/searxng
```

Its JSON output is off by default — every query is a 403 until
`./searxng/settings.yml` enables it (restart the container after):

```yaml
search:
  formats: [html, json]
```

Then point `api_url` at it with `format=json` in the URL:

```json
"search": { "api_url": "http://localhost:8888/search?format=json" }
```

SearXNG ignores `count`; the result list is capped on this side instead.

Behind a reverse proxy with basic auth (Caddy's `basic_auth`, nginx's
`auth_basic`), store `user:password` as a secret and send it as Basic:

```json
"search": { "api_url": "https://searx.example.ts.net/search?format=json",
            "auth": "basic", "api_key": "secret:searxng" }
```

```
/secret set searxng user:password --host searx.example.ts.net
```

The secret store is the way in: a literal `"api_key": "alice:pw"` is refused
at startup (`alice:` reads as a mistyped reference scheme). Prefer it to
`https://user:password@host/...` in `api_url` too: the URL is plain config,
and `--host` keeps the password from being sent anywhere else.

When some of SearXNG's engines did not answer (timeout, CAPTCHA, suspended),
its `unresponsive_engines` list is named in the result —
`[degraded: duckduckgo (CAPTCHA), google (timeout)]` — and an empty result
says the backend was degraded instead of a bare `no results`, so the model
retries rather than concluding nothing exists. The list is capped
(`policy.hpp`); a backend that does not send the field gets no note.

### Result size

The HTTP client buffers at most 8 MiB and the agent loop caps every tool's
persisted result at one central chokepoint — but a response that fits both can
still be far more text than a turn needs, so `web_fetch` bounds its own return:
the model gets the first `max_bytes` bytes (default `fetch.default_max_bytes`,
ceiling `fetch.max_bytes`, `max_bytes: 0` means the ceiling), and everything
over that is spilled to `<project_root>/.minimal/tool-output/<session>/<url-hash>.txt`
(the shared tool-output spill, gitignored and pruned per session) — a path the
footer names, page-able with the `read` tool. Spill files are a cache: one per
distinct URL, overwritten on refetch, safe to delete. If the
spill write itself fails, the truncation still happens and the footer says the
pointer is missing instead of returning one that leads nowhere.

## Permissions

`web_fetch` and `web_search` are ruled per host, by this plugin's own
permission model rather than the standard slice: `web_fetch` by its URL's
host, `web_search` by the search backend's host (the only host a search
contacts). A host whose URL cannot be parsed takes the default.

| Key | Default |
|---|---|
| `default` | `ask` -- a host no rule matches: a fetch reaches somewhere nobody vouched for |
| `hosts` | none -- `{"<glob>": mode}`, mode `allow`, `ask` or `deny` |

```json
{ "permissions": {
    "default": "ask",
    "hosts": { "*.internal": "deny", "*.example.com": "ask", "api.example.com": "allow" } } }
```

```yaml
plugins:
  - tools-web: { hosts: { "docs.python.org": allow } }
```

- Globs match the whole host, case-insensitively (`*` crosses dots); the most
  specific matching glob wins (ties go to the stricter mode), so a broad
  `*.example.com: ask` can carve out `api.example.com: allow`.
- A preset's rule replaces the operator's for the same glob; distinct globs
  coexist. An unmatched host takes the preset's `default`, else the
  operator's, else `ask`.
- A project-local preset may only narrow: its answer for a host is folded
  most-restrictively with what the operator's slice alone answers.
- Core still applies everything else: subagent ceilings, run modes, grants,
  the prompt.
- `web_fetch` does not follow a redirect to a *different host* (a decision
  made for one host must not carry to another): it returns the target URL, and
  fetching it is its own, gated call. Same-host hops still follow.
- The tools take their rules on the plugin entry only: `tools: - web_fetch:
  allow` in a preset is an error (`plugins: - tools-web: {default: allow}`).

The first block is `plugins.d/tools-web.json` (the operator, beside the
plugin's own settings); the second a preset's entry. Default:
[permission.hpp](permission.hpp); semantics:
[host_permission_model.hpp](host_permission_model.hpp); layering: [docs/CONFIGURATION.md](../../../docs/CONFIGURATION.md#permissions).

## Config check

`/config` checks this plugin's settings after each save and on `c` (docs/PLUGINS.md, "Config checks"). A search may be billed, so the query runs on `c` alone, not after a save: `search.api_url` answers a query (`?q=...&count=1`) as JSON, with `search.api_key` when set; a refused key is reported on the key.
