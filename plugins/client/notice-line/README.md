# notice-line

The notice rows above the prompt, in the optional `notice_line` slot
(`render.hpp` `NoticeLine`).

- **Persistent notice**: a failure the user must be able to read later (a
  turn's gateway error, a failed command). It is kept, with a clickable `[x]`,
  until closed by the `[x]` or `notice.dismiss` (`alt+x`).
- **Temporary notice**: the latest command outcome or client message, counting
  down below the persistent one.

Each notice shows one row per line, wrapped, in a viewport of at most six rows
(`notice_line_policy.hpp`), red for an error. Which notices exist and when they
expire is core's; this plugin only draws them. Disabled, no notice rows are
drawn (a failure still marks its tab).

## Configuration

None.
