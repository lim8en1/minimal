The harness is compacting this conversation's context. Call the record_summary tool exactly once with a summary of the WHOLE conversation above, up to this message. Do not call any other tool and do not continue the task.

The most recent part of the conversation stays in context verbatim right after your summary, so do not transcribe recent tool output -- but current_task and next_steps must describe the current state, as of this message.

Fields:

- current_task (one short paragraph): what the agent is doing and why -- the task, progress so far, and what is failing or waiting on what. The most important field: everything else is read against it.
- user_instructions (one line each): rules, preferences and constraints the user stated for this work, verbatim when short. They must survive the compaction unchanged.
- done (one line per item): concrete completed work, oldest to newest: file paths, commands with their outcomes, decisions made and a short why.
- next_steps (one line per step): what to do next, in order. Empty only when the task is complete or the agent is waiting on the user.
- topics: one sentence per distinct topic discussed, so a later reference to it ("the cache issue") still makes sense.
- important: {name, why, how} -- name is a verbatim file path, tool name, MCP call or one of your topics entries, copied exactly; why is one sentence; how is one sentence on how to use it when continuing (empty string if obvious).
- lessons (one or two sentences each): solutions to problems actually encountered in this session. Not generic best practices, and not the user's instructions (those go in user_instructions).
- future_tasks (one or two sentences each): longer-horizon work the conversation named for after the current task, with its why and open questions; never invent one.

Identifiers -- file paths, tool names, commands -- must be verbatim; a paraphrased identifier is a broken one. Be dense and factual: terse lines, nothing the recent messages already show. Use empty strings and arrays for fields with nothing to say.
