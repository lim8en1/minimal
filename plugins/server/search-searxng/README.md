# search-searxng

A `web_search` backend for [tools-web](../tools-web/README.md): a
[SearXNG](https://docs.searxng.org) instance's JSON API, or any API of the
same shape.

## What it adds

- **The search backend `searxng`** (the service `tools-web.search.searxng`).
  Inert until `plugins.d/tools-web.json` selects it with
  `"search": {"backend": "searxng", ...}`.
- **The `/secret import` format `searxng`** (the service
  `core.secret_import.searxng`): the env-style file an instance's proxy
  credentials are kept in. See [Importing credentials](#importing-credentials).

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
  its JSON format being off, below, and the server log and the config check
  say so -- the model is told only that the key was refused); 402 is the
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
and `--host` keeps the password from being sent anywhere else. With the
credentials in an env file, `/secret import` does the same in one step
([below](#importing-credentials)).

A config from before backends were plugins had `search.auth` on tools-web
itself; `minimal-server --migrate-config` moves it here.

## Importing credentials

SearXNG has no API keys of its own. An instance is guarded by a reverse
proxy's basic auth or bearer token, or only by who can reach it. Credentials
are usually kept in an env-style file, which `/secret import` reads (dotenv,
docs/CONFIGURATION.md § Secrets):

```sh
SEARXNG_URL=https://searx.example.ts.net
SEARXNG_USER=alice          # with SEARXNG_PASSWORD: basic auth
SEARXNG_PASSWORD='...'
# SEARXNG_TOKEN=...         # or this alone: bearer auth
```

```
/secret import ~/searxng.env
imported /home/me/searxng.env as searxng: stored secret 'searxng' -- reference it as secret:searxng
bound to hosts: searx.example.ts.net
To search with it, select the searxng backend in tools-web:
  minimal plugin set tools-web search.backend searxng
  minimal plugin set tools-web search.api_url 'https://searx.example.ts.net/search?format=json'
  minimal plugin set tools-web search.options '{"auth":"basic"}'
  minimal plugin set tools-web search.api_key secret:searxng
SearXNG answers JSON only when its settings.yml lists it: search: formats: [html, json] (without it every search is a 403).
Then delete the credentials file, or keep it private (chmod 600): the credentials are stored now, and the file holds them in plain text.
```

- **Detected** when the file has `SEARXNG_URL` and either `SEARXNG_USER`
  and `SEARXNG_PASSWORD` (both non-empty) or `SEARXNG_TOKEN`.
  `--type searxng` reads it without detection.
- **Stored** as `secret:searxng`: `user:password` for basic auth (a user
  containing `:` is refused, since basic auth cannot carry it), or the token
  for bearer auth. A file with both forms is refused as ambiguous, and so is
  a credential containing a control character.
- **Bound** to the URL's host, plus the port when the URL gives one.
- **The URL** must be `http://` or `https://` with a host and no
  `user:password@`. It may only contain letters, digits and `-._~/:`,
  because it is printed in the commands to copy (so an IPv6 address is not
  taken). `http://` is refused unless the host is private: loopback, RFC
  1918, link-local, CGNAT (`100.64/10`), `0.0.0.0/8`, `localhost`, a
  single-label name (`http://searxng:8080`), or a name under `.localhost`,
  `.local`, `.home.arpa` or `.internal`. The host is judged as written,
  without resolving it.
- **A numeric host** -- one whose last label is a number -- is an IPv4
  address, read the way a resolver reads it (`inet_aton`, and the URL
  standard curl follows): decimal, `0x` hex, or octal when it has a leading
  zero, with short forms filling the remaining bytes. So `2130706433` and
  `127.1` are `127.0.0.1` (private), and `010.1.2.3` is `8.1.2.3`
  (public), not `10.1.2.3`. One that is no valid address (`256.1.1.1`,
  `08.1.1.1`) is refused under either scheme.
- **The next steps** point `api_url` at `<SEARXNG_URL>/search?format=json`
  (no second `/search` when the URL ends with it). `format=json` is what
  makes SearXNG answer JSON. The URL is single-quoted for the shell, and
  `search.options` is set as a whole object: `minimal plugin set` takes
  `search.options`, not `search.options.auth`.
