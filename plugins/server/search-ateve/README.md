# search-ateve

A `web_search` backend for [tools-web](../tools-web/README.md): the
[Ateve Search API](https://docs.ateve.ai/search/search-api-guide) (the
guide; the wire details below follow its
[API reference](https://docs.ateve.ai/api-reference/search.md)).

## What it adds

- **The search backend `ateve`** (the service `tools-web.search.ateve`).
  Inert until `plugins.d/tools-web.json` selects it.

## Configuration

In `plugins.d/tools-web.json` (this plugin has no file of its own, and
takes no options):

```json
"search": { "api_url": "https://api.ateve.ai/v1/search",
            "backend": "ateve", "api_key": "secret:ateve" }
```

```
/secret set ateve sk_... --host api.ateve.ai
```

The key is required: without one each search fails before anything is sent,
and the config check says so on `search.api_key`.

## The API

Per Ateve's API reference (`api-reference/search.md`):

- **Request**: `POST <api_url>` with `Authorization: Bearer <key>`,
  `Content-Type: application/json` and the body
  `{"query": <query>, "max_results": <n>}`; `n` is at most 100, the API's
  ceiling. The query is sent as the model wrote it (the API takes 1–2000
  characters and refuses others as a bad request).
- **Response**: `results[]`, each `title`, `url` and `snippet`.
  `"results": []` is a valid answer: no results, not an error.
- **Errors**: the body is `{"id", "error": {"code", "message", "type",
  "param"}}`. The message names the status, `error.code`, `error.param` when
  set, and the `X-Request-Id` header when sent (on a 429 also `Retry-After`
  and `X-Ateve-Limit-Scope`) -- never `error.message` or any other part of
  the body. Only short tokens (`[A-Za-z0-9_.-]`, 64 bytes at most,
  [policy.hpp](policy.hpp)) are copied. A 2xx carrying an `error` object is
  an error too, whether or not `results` came beside it, and its kind is
  what `error.code` says (the codes below); a status the table does not
  name is a refused request (4xx) or an answer not understood (1xx, 3xx).

| Status | `error.code` | Kind |
| --- | --- | --- |
| 401 | `invalid_api_key` | the key was refused |
| 402 | `insufficient_credit` | billing |
| 403 | `payment_required` (suspended, payment review, legacy credit) | billing |
| 429 | `rate_limit_exceeded` | rate limited, retry later |
| 400, 415 | `invalid_parameter` | the request was refused |
| 404, 405, 409 | `not_found`, `method_not_allowed`, `idempotency_in_progress` | the request was refused |
| 500, 502, 504 | `server_error`, `service_unavailable`, `timeout` | the API failed, retry later |

For example: `web_search: the search API is rate limiting -- retry later
(HTTP 429 rate_limit_exceeded, Retry-After: 3, X-Ateve-Limit-Scope:
qpm, X-Request-Id: req_...)`.

Search requests send `User-Agent: ateve-minimal/<minimal version>` so Ateve can attribute usage to this backend. The value uses the build version and contains no credentials.
