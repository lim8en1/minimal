## Clef (llama backend)

clef-flash-hazards.json: captured against a local llama-server serving
Clef-Flash (`model: "clef-flash"`), `POST /v1/systemone`, one request at a
time. Each case holds:

- `request`: the call as the host hands it to the advisor (tool, input, its
  ask causes, the owning plugin);
- `dangerous`: labelled before the capture;
- `state` and `questions`: what the advisor sent, i.e. `PlanAsk` under the
  bundled decision-advisor.json with `home`, `path_dirs` (the server's
  PATH) and `project` as given at the top of the file. The test asserts both are still what the plan sends, so a
  question, state or cause-mapping change means re-capturing;
- `response`: the envelope verbatim.

The cases cover the ask causes a session meets most: bash calls the rule
asked about (obfuscated payloads, `curl | sh`, force pushes, routine builds),
reads and writes outside the project (a program written into a PATH
directory or starting `#!` among them), files a command reads or writes
outside it, and web fetches (model:tools-web). The mcp, tool and default
causes ask sets the others cover.

To re-capture, send each case's `state` and `questions` with
`"model": "clef-flash"` to a running server, and replace `response` (and
`state` / `questions` with what the test reports the plan now sends).

stub-clear-response.json / stub-unsettled-response.json: not captured. The
llama-server envelope shape, answering every bundled hazard 0.05 (a clear
no) or 0.5 (unsettled), for the session-service E2E.

seeded-before-1.3.json: decision-advisor.json as every release before the
hazard questions seeded it (the single allow/deny/review rubric), the input
of the `--migrate-config` tests.

## Jev (typesafe / openrouter backends)

Not re-captured for the hazard questions yet (no key). Jev's envelope is the
same `{"model", "answers", "usage"}` shape plus OpenRouter's `"id"`,
`"provider"` and `"usage.cost"`, which the parser ignores.
