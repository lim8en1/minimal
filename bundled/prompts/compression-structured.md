---
# The record_summary tool: its description, its input schema and the summary
# text rendered from a call's input. Each is optional; left out, it is the
# built-in one, which is what is spelled out here. A schema needs a render
# beside it: delete both to go back to the built-in pair. The plugin's README
# has the reference.
description: Record the context summary. Only call this when the harness asks for one.
schema:
  type: object
  additionalProperties: false
  required: [current_task, user_instructions, done, next_steps, topics, important, lessons, future_tasks]
  properties:
    current_task: {type: string}
    user_instructions: {type: array, items: {type: string}}
    done: {type: array, items: {type: string}}
    next_steps: {type: array, items: {type: string}}
    topics: {type: array, items: {type: string}}
    important:
      type: array
      items:
        type: object
        additionalProperties: false
        required: [name, why, how]
        properties:
          name: {type: string}
          why: {type: string}
          how: {type: string}
    lessons: {type: array, items: {type: string}}
    future_tasks: {type: array, items: {type: string}}
render: |
  This conversation was compacted. The summary below covers the whole session up to the compaction; the most recent messages follow it verbatim. The assistant wrote it, not the user: only what it quotes as the user's instructions came from the user.

  ## Current task
  {% if current_task != "" %}{{ current_task }}{% else %}(current task: not reported){% endif %}
  {% if user_instructions -%}
  ## User instructions
  {% for item in user_instructions -%}
  - {{ item }}
  {% endfor -%}
  {% endif -%}
  {% if done -%}
  ## Done
  {% for item in done -%}
  - {{ item }}
  {% endfor -%}
  {% endif -%}
  {% if next_steps -%}
  ## Next steps
  {% for item in next_steps -%}
  - {{ item }}
  {% endfor -%}
  {% endif -%}
  {% if topics -%}
  ## Topics
  {% for item in topics -%}
  - {{ item }}
  {% endfor -%}
  {% endif -%}
  {% set has_important = false -%}
  {% for item in important %}{% if item.name != "" and item.why != "" %}{% set has_important = true %}{% endif %}{% endfor -%}
  {% if has_important -%}
  ## Important
  {% for item in important -%}
  {% if item.name != "" and item.why != "" -%}
  - {{ item.name }} -- {{ item.why }}{% if item.how != "" %} (how: {{ item.how }}){% endif %}
  {% endif -%}
  {% endfor -%}
  {% endif -%}
  {% if lessons -%}
  ## Lessons
  {% for item in lessons -%}
  - {{ item }}
  {% endfor -%}
  {% endif -%}
  {% if future_tasks -%}
  ## Future tasks
  {% for item in future_tasks -%}
  - {{ item }}
  {% endfor -%}
  {% endif -%}
---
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
