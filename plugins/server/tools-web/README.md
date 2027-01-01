# tools-web

`web_fetch` and `web_search`. One plugin, two tools: they share the HTTP
client, settings parsing, URL policy, and truncation path.

## What it adds

- **Tools**: `web_fetch` (URL → text, with redirects and truncation) and
  `web_search` (one search API, spoken to by a backend plugin).
- **A contract for search backends**,
  [`include/minimal/ext/tools-web/search_backend.hpp`](include/minimal/ext/tools-web/search_backend.hpp):
  a backend plugin turns a query into the API's request and its response into
  rows or a classified error; this plugin does the rest (below).
- **A permission model** for both tools: per-HOST rules (see Permissions
  below). Allowing a sandboxed `bash` does not allow fetching URLs, and
  allowing a host does not allow `bash`: each plugin rules on its own tools.
- `web_search` registers only when `search.api_url` is set (a restart
  field): without `search.api_url` the model never sees the tool, rather
  than spending calls on one that can only say "not configured", and the
  config check reports "web search is off". With it set but its
  `search.backend` plugin not loaded, the tool is there and each search fails;
  the config check and the server log name the backends that are loaded.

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
    "api_url": "http://localhost:8888/search?format=json",
    "backend": "searxng",
    "options": {},
    "api_key": "secret:searxng",
    "default_max_results": 5,
    "max_results": 20,
    "timeout_ms": 10000
  }
}
```

| Key | Default | Meaning |
| --- | --- | --- |
| `fetch.timeout_ms` | `15000` | Hard wall-clock bound on a fetch, every redirect hop and host lookup included (a lookup under way finishes first). A cancelled turn stops a transfer mid-hop. |
| `fetch.max_redirects` | `5` | Redirect follow limit. |
| `fetch.default_max_bytes` | `65536` (64 KiB) | Text returned when the model supplies no `max_bytes`. |
| `fetch.max_bytes` | `262144` (256 KiB) | Absolute ceiling on the model-supplied `max_bytes`; a ceiling below `fetch.default_max_bytes` is a config error. |
| `fetch.allow_private_hosts` | `false` | Loopback/private/link-local hosts (including the cloud-metadata address `169.254.169.254`) are refused by default — the URL comes from the MODEL. Set true only for a trusted internal network. A non-ASCII (IDN) host is refused either way -- use its ASCII `xn--` form -- because the connection is pinned to the vetted addresses by the host as written, and host rules are written in ASCII. Behind a proxy this check is weaker: see [Proxies](#proxies). |
| `search.api_url` | *(empty = no `web_search` tool)* | The search API's URL, used as the backend says (a GET with `?q=&count=` appended, a POST to it as is). Its host is the one host a search contacts, and the one the permission model rules on: a request a backend builds for any other host -- or for this host over another scheme or port -- is refused unsent. |
| `search.backend` | *(required with `api_url`)* | The plugin that speaks this API, by its backend name: `searxng`, `brave`, `ateve` (below), or a third-party `search-<name>`. Looked up per search, so it may load after this plugin; one no loaded plugin provides fails each search and the config check, naming the ones that are loaded. |
| `search.options` | `{}` | The backend's own settings (its README). The backend validates them before each search and in the config check; an unknown or malformed one is named (`search.options.<key>`). |
| `search.api_key` | *(unset)* | A key reference (docs/CONFIGURATION.md § Secrets: `"secret:NAME"`, `"env:NAME"`, or a literal), bound to `api_url`'s host and read per search: a stored secret reaches the next search, an `"env:"` variable that is UNSET fails each search, naming the variable. The backend decides how it is sent (a header, Basic auth) and whether one is required. Unset = none (a local SearXNG needs none). |
| `search.default_max_results` | `5` | Result count when the model supplies none. |
| `search.max_results` | `20` | Absolute ceiling; with `search.api_url` set, a ceiling below `search.default_max_results` is a config error. |
| `search.timeout_ms` | `10000` | Hard wall-clock bound. |

The limits apply live, from the next call after the file is saved:
`fetch.timeout_ms`, `fetch.max_redirects`, `fetch.default_max_bytes`,
`fetch.max_bytes`, `search.default_max_results`, `search.max_results` and
`search.timeout_ms`. The rest takes a server restart: `fetch.allow_private_hosts`,
and `search.api_url`, `search.backend`, `search.options` and `search.api_key`
(the permission model is keyed by the API's host, and the tool is registered
only with one). A stored secret the key refers to is still read per search:
`/secret set` reaches the next search without a restart, editing
`search.api_key` to name another one does not.

### Proxies

`web_fetch` and `web_search` use the proxy the server's environment sets, by
curl's rules: `http_proxy` for an `http` URL (never `HTTP_PROXY`),
`https_proxy` or `HTTPS_PROXY` for an `https` one, else
`all_proxy`/`ALL_PROXY`; a host `no_proxy`/`NO_PROXY` names (a domain and its
subdomains, an address or a CIDR range, or `*`) goes direct. Each redirect hop
is routed by the same rules.

- **Without a proxy** (none set, or the host is in `no_proxy`), a fetch
  resolves the host, refuses it when any address is private (unless
  `fetch.allow_private_hosts`), and connects to exactly the addresses it
  checked.
- **Through a proxy, the private-address check cannot work for a host
  name.** The proxy resolves the name, so the server never sees the address
  it reaches: a name that points into the proxy's own network (its loopback,
  a cloud metadata address, an internal host) is fetched. Only a host written
  as an address (`http://10.0.0.5/`) is still refused. If the proxy can reach
  addresses the model must not, keep them away at the proxy, or use host
  rules ([Permissions](#permissions)): they judge the URL's host name, proxy
  or not.

### Backends

| Backend | Plugin | API |
| --- | --- | --- |
| `searxng` | [search-searxng](../search-searxng/README.md) | A self-hosted [SearXNG](https://docs.searxng.org) (no key), or any API of its JSON shape; `options.auth`: `bearer` or `basic` |
| `brave` | [search-brave](../search-brave/README.md) | The [Brave Search API](https://api-dashboard.search.brave.com) (a key) |
| `ateve` | [search-ateve](../search-ateve/README.md) | The [Ateve Search API](https://docs.ateve.ai/search/search-api-guide) (a key; POST) |

```json
"search": { "api_url": "https://api.search.brave.com/res/v1/web/search",
            "backend": "brave", "api_key": "secret:brave" }
```

What a search does, whichever the backend: a missing, non-string or blank
`query` is refused, the model's `max_results` is checked (a positive
integer) and capped at `search.max_results` (the result says so), the
backend's options are validated and its request built, the request must be
`http(s)` on `api_url`'s scheme, host and port, it is sent within `search.timeout_ms` and
stopped by a cancelled turn, and the backend reads an answer of at most
2 MiB. Rows without a URL, or with one over 4 KiB, are dropped, a row without
a title shows its URL, a title and a snippet are each kept to one line and
1 KiB, and at most `max_results` are numbered. A backend that reports itself degraded (SearXNG
engines that did not answer) gets a `[degraded: ...]` note, and an empty
result says so instead of a bare `no results`. The note and a failure's
message are the backend's own text (an option error, a transport error too):
each is kept to one line and 512 bytes, the cut mark included.

A failed search tells the model what to do about it, in the API's terms
but never with the response body: `the search API refused the key -- tell
the user (HTTP 401)`, `... is rate limiting -- retry later (HTTP 429
rate_limit_exceeded, Retry-After: 3, ...)`, `... failed -- retry later`,
`... refused the request`, `... account cannot pay for searches -- tell the
user`, `... answer was not understood`, `... could not be reached` or `...
did not answer in time`. The model never reads config detail (docs/PLUGINS.md,
"What a tool tells the model"): a search that cannot run in this setup -- its
backend not loaded, a bad option, an unreadable or malformed key, a request
off `api_url`'s origin -- tells it only `web search is not available in this
setup -- use web_fetch on a known URL, or tell the user`. The setting, the
backend and the transport's own words go to the server log (each distinct
failure once, not per call) and to the config check.

A config written before backends were plugins (`api_url` without `backend`,
or the old `search.auth`) is refused at startup;
`minimal-server --migrate-config` adds `"backend": "searxng"` and moves
`auth` to `search.options.auth`.

#### Writing a backend

A plugin with `minimal_add_plugin(search-<name> ... USES tools-web)`
implements `minimal::tools_web::SearchBackend` and Provides it as
`tools-web.search.<name>` (docs/PLUGINS.md, "Extending another plugin"):

- `ValidateOptions(config::Reader&)` reads `search.options` and calls
  `Finish()`, so an unknown option is an error naming it.
- `BuildRequest(query, {url, key, options})` returns `{method, url, headers,
  body}` on `api_url`'s own scheme, host and port (anything else is refused
  unsent); it throws when the endpoint cannot make one (a key the API needs
  is missing), the message starting with the setting (`search.api_key: `,
  `search.options.<key>: `, `search.api_url: `) and never quoting the key;
  the config check shows it on that setting, and the model is told only
  that search is unavailable.
- `ParseResponse(status, headers, body)` returns rows plus an optional
  degraded note, or a `SearchError` whose kind (`auth`, `billing`, `rate`,
  `bad_request`, `server`, `shape`) decides what the model is told, and whose
  message names the status, the API's error code and request id (a header,
  or a body field such as Brave's `error.id`, when the API sends one) --
  never the body, and never a setting or config file: the model reads it.
  Advice about the operator's setup goes in the error's `hint` (SearXNG's
  403: its `settings.yml` lacks the JSON format), shown only in the server
  log and the config check. It must not throw (a throw is reported as a shape error), and checks
  the body with `llm::JsonDepthWithinLimit` before parsing it.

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
  tools-web:
    permissions: { hosts: { "docs.python.org": allow } }
```

- Globs match the whole host, case-insensitively (`*` crosses dots); the most
  specific matching glob wins (ties go to the stricter mode), so a broad
  `*.example.com: ask` can carve out `api.example.com: allow`.
- A non-ASCII (internationalized) host is written in its ASCII `xn--` form,
  in a rule as in a URL: fetches of the Unicode spelling are refused, and a
  rule spelled in Unicode is a config error.
- A host's trailing dot (`example.com.`, the FQDN spelling) is dropped before
  any rule sees it: it names the same host. A rule is written without one; a
  glob ending in a dot is a config error.
- Keys starting with `//` are comments, at the top level and inside `hosts`;
  any other unknown key is an error, so a typo'd rule never reads as absent.
- A preset's rule replaces the default for the same glob; distinct globs
  coexist. An unmatched host takes the preset's `default`, else the one
  `plugins.d` sets, else `ask`.
- A project-local preset can only narrow what the defaults give: its answer
  for a host is folded most-restrictively with what the defaults alone
  answer.
- Core still applies everything else: run modes, grants, the prompt.
- `web_fetch` does not follow a redirect to a *different host* (a decision
  made for one host must not carry to another): it returns the target URL, and
  fetching it is its own, gated call. Same-host hops still follow, relative
  ones (`/login`, `?page=2`) resolved against the URL that answered.
- The tools take this shape only, not a rule per tool: `permissions:
  {web_fetch: allow}` is an error (`permissions: {default: allow}`).

The first block is `plugins.d/tools-web.json` (changed defaults, beside the
plugin's own settings; rarely needed); the second a preset's entry. Default:
[permission.hpp](permission.hpp); semantics:
[host_permission_model.hpp](host_permission_model.hpp); how presets and defaults combine: [docs/CONFIGURATION.md](../../../docs/CONFIGURATION.md#permissions).

## Config check

`/config` checks this plugin's settings after each save and on `c` (docs/PLUGINS.md, `minimal_plugin_check_config`). After each save: the backend is loaded (else `search.backend` names the ones that are), takes its options, and can build a request with the key. A search may be billed, so the query itself runs on `c` alone: `search.api_url` answers a one-result query the backend reads; a refused key or an account that cannot pay is reported on `search.api_key`.
