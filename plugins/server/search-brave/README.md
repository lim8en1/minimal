# search-brave

A `web_search` backend for [tools-web](../tools-web/README.md): the
[Brave Search API](https://api-dashboard.search.brave.com)'s web search.

## What it adds

- **The search backend `brave`** (the service `tools-web.search.brave`).
  Inert until `plugins.d/tools-web.json` selects it.

## Configuration

In `plugins.d/tools-web.json` (this plugin has no file of its own, and
takes no options):

```json
"search": { "api_url": "https://api.search.brave.com/res/v1/web/search",
            "backend": "brave", "api_key": "secret:brave" }
```

```
/secret set brave BSA... --host api.search.brave.com
```

The key is required: without one each search fails before anything is sent,
and the config check says so on `search.api_key`. Extra query parameters the
API takes (`country`, `search_lang`, `safesearch`, ...) can ride in `api_url`
(`...web/search?country=us`); the backend appends `q` and `count`.

## The API

Checked against Brave's API reference
(`api-reference/web/search/get`) in December 2026.

- **Request**: `GET <api_url>?q=<query>&count=<n>`, with
  `X-Subscription-Token: <key>` and `Accept: application/json`. `count` is at
  most 20, the API's ceiling; a larger `search.max_results` asks for 20.
- **Response**: `web.results[]`, each `title`, `url` and `description` (the
  snippet; the `<strong>` marks Brave puts around the query's words are
  dropped). A response without a `web` section has no results.
- **Errors**: the body is `{"type": "ErrorResponse", "error": {"id",
  "status", "code", "detail", "meta"}}`. The status and `error.code` decide
  the kind, and the message names both (and `Retry-After` when sent), never
  `detail`. The billing and rate codes come from Brave's rate-limit docs
  page:

| Status | `error.code` | Kind |
| --- | --- | --- |
| 401, 403 | any | the key was refused |
| 422 | `SUBSCRIPTION_TOKEN_INVALID` | the key was refused |
| 402 | `CREDIT_EXHAUSTED` (prepaid credit too low), `USAGE_LIMIT_EXCEEDED` (the monthly limit you set), any | billing |
| 404 | `SUBSCRIPTION_NOT_FOUND` | no plan: billing |
| 429 | `QUOTA_LIMITED` | the plan's monthly quota is spent: billing |
| 429 | `RATE_LIMITED` (or any other) | the per-second limit: rate limited, retry later |
| 5xx | any | the API failed, retry later |
| other | any | the request was refused |

- **Reset times**: on a 429 the message also says when the limit lifts, from
  `X-RateLimit-Reset` (seconds until each window resets, comma-separated:
  the per-second window, the monthly quota, then an organization's
  per-second window when one is set). A rate limit names the per-second
  reset (the organization's when it is later): `HTTP 429 RATE_LIMITED,
  per-second limit resets in 1s`. A spent quota names the monthly one:
  `HTTP 429 QUOTA_LIMITED, monthly quota resets in ~16 days`. A header that
  is not a list of whole numbers, or is over 128 bytes
  ([policy.hpp](policy.hpp)), is ignored.
