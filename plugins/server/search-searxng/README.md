# search-searxng

A `web_search` backend for [tools-web](../tools-web/README.md): a
[SearXNG](https://docs.searxng.org) instance's JSON API, or any API of the
same shape.

## What it adds

- **The search backend `searxng`** (the service `tools-web.search.searxng`).
  Inert until `plugins.d/tools-web.json` selects it with
  `"search": {"backend": "searxng", ...}`.

## Configuration

In `plugins.d/tools-web.json` (this plugin has no file of its own):

```json
"search": { "api_url": "http://localhost:8888/search?format=json", "backend": "searxng" }
```

| Key | Default | Meaning |
| --- | --- | --- |
| `search.options.auth` | `bearer` | How `search.api_key` is sent: `bearer` (`Authorization: Bearer <key>`) or `basic` (the key is `user:password`, sent as HTTP Basic auth -- for a SearXNG behind a reverse proxy's password). `basic` without a key, or a key with no `:` or an empty user or password, fails each search, naming the setting; the key is never sent or echoed. |

No key is needed for a plain SearXNG.

## The API

- **Request**: `GET <api_url>?q=<query>&count=<n>` (`&q=` when the URL already
  has a query string) and `Accept: application/json`. SearXNG ignores
  `count`; tools-web caps the list.
- **Response**: `{"results": [{"title", "url", "snippet"}, ...]}`, with
  SearXNG's `content` taken when there is no `snippet`. A row of the wrong
  shape is skipped, not fatal.
- **Degraded**: SearXNG's `unresponsive_engines` (`[[engine, reason], ...]`)
  becomes the note `[degraded: duckduckgo (CAPTCHA), google (timeout)]`, and
  an empty result says the backend was degraded instead of a bare
  `no results`. At most 5 engines are named, each name and reason cut at 80
  bytes ([policy.hpp](policy.hpp)).
- **Errors**: 401 and 403 are a refused key (a 403 from SearXNG itself is
  its JSON format being off, below, and the message says so); 402 is the
  account (a paid proxy in front); 429 a rate limit (SearXNG's limiter); 5xx
  a failure; anything else a refused request. A response that is not JSON,
  or has no `results` array, is reported as such. The body is never quoted.

## SearXNG setup

```sh
docker run -d -p 8888:8080 -v ./searxng:/etc/searxng searxng/searxng
```

Its JSON output is off by default — every query is a 403 until
`./searxng/settings.yml` enables it (restart the container after):

```yaml
search:
  formats: [html, json]
```

Then point `api_url` at it with `format=json` in the URL, as above.

Behind a reverse proxy with basic auth (Caddy's `basic_auth`, nginx's
`auth_basic`), store `user:password` as a secret and send it as Basic:

```json
"search": { "api_url": "https://searx.example.ts.net/search?format=json",
            "backend": "searxng", "options": { "auth": "basic" },
            "api_key": "secret:searxng" }
```

```
/secret set searxng user:password --host searx.example.ts.net
```

The secret store is the way in: a literal `"api_key": "alice:pw"` is refused
at startup (`alice:` reads as a mistyped reference scheme). Prefer it to
`https://user:password@host/...` in `api_url` too: the URL is plain config,
and `--host` keeps the password from being sent anywhere else.

A config from before backends were plugins had `search.auth` on tools-web
itself; `minimal-server --migrate-config` moves it here.
