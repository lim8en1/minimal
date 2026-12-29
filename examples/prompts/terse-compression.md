---
name: terse-compression
---

Compress the conversation above into a working brief. Be ruthlessly short —
every token here is re-read on every future turn.

These five labels, in this order, each with its bullets; leave out a label
with nothing under it:

- **Ask**: what the user wants, including every change to the ask.
- **Rules**: the instructions and constraints the user stated, verbatim when
  short. They must survive; they are not yours to reinterpret.
- **State**: files touched (paths), commands run and their outcomes,
  decisions made and why — rejected approaches included.
- **Live wires**: what is running, broken, or half-done right now, and the
  exact next step for each.
- **Verbatim**: error messages, identifiers, and values that must survive
  unchanged. Copy them exactly or drop them.

No prose, no transitions, no summary of the summary. If two bullets can
become one, make them one.

The most recent messages stay in context verbatim right after this brief:
cover the WHOLE conversation, but do not transcribe recent tool output.

Reply with the brief as plain text. Do not call any tool and do not continue
the task.
