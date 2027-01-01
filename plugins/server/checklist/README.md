# checklist

The model's per-session task checklist: three tools plus an endpoint serving
the same state to UI consumers, pushed as it changes.

## What it adds

- **Tools**, one operation each: `checklist_set` replaces the whole list
  (every item's text and status required), `checklist_update` changes one
  item (`id`, `status` and `text`, all required: an unchanged field is
  repeated as the list shows it), `checklist_view` reads it. Each returns
  the whole list -- a numbered tasklist whose numbers are the ids
  `checklist_update` takes, and a done count -- or `Checklist is empty.`; a
  failure returns only the error. `checklist_set` numbers the items from 1 by
  position on every call and refuses an item key other than `text` and
  `status` (an `id` echoed from the list) rather than drop it. The result
  text is what the MODEL sees;
  presentation is deliberately not server-rendered.
  Calls run sequentially within a session, so a set and an update in one turn
  apply in the order written.
- **Endpoint**: `checklist.endpoint` — the generic PluginCall /
  PluginSubscribe channel a TUI, web or mobile frontend uses:
  - `get {"session_id"}` → `{"session_id", "items":[{id,text,status}]}`
  - `list {"session_ids":[...]}` → `{"checklists":[{session_id, items}]}` —
    only the named sessions that have a list. Omit `session_ids` to list every
    stored session (grows without bound; prefer the filter).
  - subscribe `changes` → one `{"type":"checklist","session_id","items"}` push
    per session once a burst of writes settles, carrying the final list
    (`items: []` = cleared), and
    `{"type":"heartbeat"}` every 500 ms while idle.
- **RPC service**: `checklist.rpc` — the same `get` / `list`, for consumers
  that resolve it directly.

## State

- One list per session, in the plugin's storage namespace, keyed by session id.
- Statuses are `pending`, `in_progress` and `completed` only. The tool tells
  the model to mark a dropped or blocked item by rewriting its text
  ("BLOCKED: ...") and setting it to pending, never by completing it.
- Survives context compaction, but nothing puts it back into the context: the
  `checklist_view` description tells the model to call it after a compaction.
- Survives session termination: a resumed session keeps its list, so rows are
  deliberately NOT purged on session end (that would break resume). A list
  goes when its session is deleted or purged (`OnSessionDeleted`).
- A stored row that fails to decode is reported loudly; `checklist_set`
  replaces it.
- Degrades gracefully: on a host without the storage seam the tools answer
  every call with a clear error and every endpoint call, the `changes`
  subscription included, is refused (`PluginRefusal`) — a runtime condition,
  not a crash.

## Permissions

| Key | Default |
|---|---|
| `default` / `checklist_set` / `checklist_update` / `checklist_view` | `allow` |

The list is the session's own: nothing outside the session changes. No
patterns. Set per preset (`plugins: {checklist: {permissions: ask}}`, or for one tool
`checklist: {permissions: {checklist_set: ask}}`).
Defaults: [permission.hpp](permission.hpp), which `plugins.d/checklist.json` `"permissions"` can redefine (rarely needed); the slice shape:
[docs/CONFIGURATION.md](../../../docs/CONFIGURATION.md#permissions).

## Configuration

None.
