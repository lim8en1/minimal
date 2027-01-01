# cost-view

The client-side status segments and spend panel for the
[cost-tracker](../../server/cost-tracker/) server plugin's data.

## What it provides

- **`{cost}`** — `$1.23` for the focused session, subagent
  subtree included. An unknown price renders `cost?`, and a partly priced
  total renders as a floor (`>= $1.23`, cut down, never rounded up). It
  never shows `$0.00` for "unknown".
- **`{token_detail}`** — `i 45.6k · o 7.8k · cr 1.2M · cw 3.4k`. Zero
  fields are left out.

Both sit on the left, right after session-status's `{tokens}` (left 30
and 40), and are unfilled until the session has spent something.

- **`cost.panel`** — spend by period, every session together (default
  binding `alt+u`, rebindable under that id in `keybindings.json`):

  ```
   spend · by day (tab: period · p: project)
   today >= $2.00 · this week >= $3.00 · this month $7.50
   last 30 days: >= $9.12 · 41 turn(s) (1 unpriced)
   2026-12-18 Fri ████████████████████ >= $2.00
   2026-12-17 Thu ██████████              $1.00
   2026-12-16 Wed                             -
  ```

  Newest first, each bucket with a bar proportional to the window's largest;
  the list keys (`list.up`/`list.down`, the page keys, Home/End) scroll toward
  older buckets, `↑ N newer` counting those above.
  `Tab` (`cost.panel.period`), while the panel has focus, cycles hour / day /
  week / month; `p` (`cost.panel.scope`, the hint names the bound keys)
  switches between every session and **this project** -- the sessions
  started in the client's working directory or under it (the header then
  reads `spend · project · by day`, with the directory beneath, symlinks
  resolved; a cost-tracker that answers without scoping the report is
  said so in its place). `p` and its hint are there only when the client knows its
  working directory. Both choices are kept across restarts. The buckets are cost-tracker's `spend`
  report (its README, "Spend by period"): local time, ISO weeks, the
  server's default window per period. Unpriced turns render as `/cost`
  renders them: a `>= $X` floor or `cost?`, never `$0`.

## Data path

A single background worker (`totals_feed.hpp`) holds one
`PluginSubscribe("cost-tracker", "totals")` stream. The server pushes a
session's totals whenever a provider round, a turn or a rewind changes them,
so the figures move during a turn. Results are cached per session, which
means switching to a tab you have already seen shows its figures straight
away. A tab the stream hasn't pushed since this client subscribed gets
filled by one `PluginCall`, at most one server heartbeat (500 ms) after you
switch to it.

If the stream fails or ends (server restart, transport loss, or a server
without the endpoint), the cached figures stay on screen with a ` (stale)`
suffix. The worker then polls the focused session every 3 s for 30 s and
tries to subscribe again -- at once, when a stream that was live died and a
poll is answered after one that failed: the server is back (a tab's
reconnect). A stream that keeps failing doubles that period,
and failing polls their interval, up to 5 minutes, so a server without
cost-tracker is not hammered. A server that only offers `cost-tracker.rpc`
keeps working through the polls. A tab whose one `PluginCall` got no answer
(nothing recorded yet, or a failed call) is asked again after 3 s, then at
doubling intervals.

The panel fetches on demand: one `PluginCall("cost-tracker", "spend")`
(with `"project"` set to `ClientApi::ProjectRoot()` in the project scope)
when it opens or switches to a period or scope it has not shown, then again every
10 s while it stays open (a report reads every stored session, so nothing
is fetched while the panel is hidden). Each period's and scope's last report
is cached.
A failed call keeps the last report on screen marked `(stale; retrying)`
and retries after 3 s, doubling up to 5 minutes; with no report yet the
panel says `cost-tracker unavailable; retrying`.

## Files

- `cost_view_format.hpp` — pure formatters (header-only, tested in
  `tests/cost_view_format_test.cpp`).
- `totals_feed.{hpp,cpp}` — the stream, cache and fallback (tested in
  `tests/cost_view_feed_test.cpp`).
- `spend_model.hpp` — the spend report's parser and formatters
  (header-only); `spend_feed.{hpp,cpp}` — its on-demand fetch and cache;
  `spend_panel_view.{hpp,cpp}` — the panel (all tested in
  `tests/cost_view_spend_test.cpp`).
- `cost_view_plugin.cpp` — registration only.
