# tools-web

`web_fetch` and `web_search`. One plugin, two tools: they share the HTTP
client, settings parsing, URL policy, and truncation path.

## What it adds

- **Tools**: `web_fetch` (URL → text, with redirects and truncation) and
  `web_search` (one configurable JSON search API).
- Both are `read_only` and declare `network_access_required()`: the `network`
  permission (default `ask`) is their gate. Allowing Execute for a sandboxed
  bash does not allow fetching URLs, and `network: allow` does not allow bash.
- **A permission model** (per-host rules, below) that refines `network` for
  these two tools.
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
| `fetch.timeout_ms` | `15000` | Hard wall-clock bound on a fetch. |
| `fetch.max_redirects` | `5` | Redirect follow limit. |
| `fetch.default_max_bytes` | `65536` (64 KiB) | Text returned when the model supplies no `max_bytes`. |
| `fetch.max_bytes` | `262144` (256 KiB) | Absolute ceiling on the model-supplied `max_bytes`; a ceiling below the default is raised, not honoured. |
| `fetch.allow_private_hosts` | `false` | Loopback/private/link-local hosts (including the cloud-metadata address `169.254.169.254`) are refused by default — the URL comes from the MODEL. Set true only for a trusted internal network. |
| `search.api_url` | *(empty = no `web_search` tool)* | Queried as `GET <url>?q=<query>&count=<n>` (`&q=` when the URL already has a query string); must return `{"results": [{"title", "url", "snippet"}, ...]}`, with `content` accepted in place of `snippet`. SearXNG works directly (below); a vendor whose API differs needs a thin adapter in front of it. |
| `search.api_key` | *(unset)* | A key reference (docs/CONFIGURATION.md § Secrets: `"secret:NAME"`, `"env:NAME"`, or a literal), sent as `search.auth` says. A stored secret is read per search; an `"env:"` variable that is UNSET is a fail-loud startup error. Unset = no header (a local SearXNG needs none). |
| `search.auth` | `bearer` | `bearer`: `Authorization: Bearer <key>`. `basic`: the key is `user:password`, sent as HTTP Basic auth -- for a SearXNG behind a reverse proxy's password. `basic` without `api_key` is a startup error; a key with no `:` fails each search, never sent. |
| `search.default_max_results` | `5` | Result count when the model supplies none. |
| `search.max_results` | `20` | Absolute ceiling. |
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

### Per-host permissions

The plugin's permission model replaces core's single `network` mode for
`web_fetch` (judged by its URL's host) and `web_search` (judged by the search
backend's host). Configure it in `permissions.json`, and per preset:

```json
{ "plugins": { "tools-web": {
    "default": "ask",
    "hosts": { "*.internal": "deny", "*.example.com": "ask", "api.example.com": "allow" } } } }
```

```yaml
plugin_permissions:
  tools-web: { hosts: { "docs.python.org": allow } }
```

- Globs match the whole host, case-insensitively; the most specific matching
  glob wins (ties go to the stricter mode). A preset's rule replaces the
  operator's for the same glob.
- An unmatched host takes `default`, else core's `network` mode -- with no
  slice at all, nothing changes.
- A preset that sets `network` itself (plan's `network: deny`) is not widened
  by the operator's host rules; only the preset's own host rules can.
- A project-local preset may only narrow.
- Core still applies everything else: per-tool denies, subagent ceilings, run
  modes, grants, the prompt.
- `web_fetch` no longer follows a redirect to a *different host* (a decision
  made for one host must not carry to another): it returns the target URL, and
  fetching it is its own, gated call. Same-host hops still follow.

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

## Config check

`/config` checks this plugin's settings after each save and on `c` (docs/PLUGINS.md, "Config checks"). A search may be billed, so the query runs on `c` alone, not after a save: `search.api_url` answers a query (`?q=...&count=1`) as JSON, with `search.api_key` when set; a refused key is reported on the key.
