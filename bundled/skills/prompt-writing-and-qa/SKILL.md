---
name: prompt-writing-and-qa
description: Checklist for writing or reviewing an LLM prompt -- a system prompt, agent preset, tool description, compaction prompt or a task handed to a subagent.
---

Use this checklist when you write a prompt and when you review one. Writing:
answer each question while drafting. Reviewing: walk the questions in order and
report what fails.

## Before the checklist

Pin down four things; every question below is asked against them.

- **Goal** -- the problem we want solved and the outcome we want to get. It
  lives outside the prompt.
- **Task** -- what the prompt asks the model to do. Goal and task must align,
  but they need not be equal: a goal can be bigger than one task and take
  several tasks (several prompts, several runs) to reach. Then say which part
  of the goal this task covers.
- **Context** -- the facts, files, terms and examples the prompt gives the
  model to do the task with.
- **Rules** -- the constraints on how the model does the task: musts, nevers,
  limits. The shape of inputs and outputs is a contract, checked in 1.7.

Review the prompt the model actually receives. When it is assembled from parts
(a base prompt, a preset body, a tool listing, appended sections, the tool
descriptions themselves), review the assembled whole: contradictions and
duplicate terms usually sit across parts, not within one.

## Checklist

**1. Task**

- 1.1. Is the task well-defined? Is it clear what needs to be done?
- 1.2. Does the task align with the goal? Does doing the task solve what needs
  solving -- or its share of it, when the goal takes several tasks -- the way
  we want it solved?
- 1.3. Can the task be done with the given rules and context? Is something
  missing? Is something extra?
- 1.4. Is the context in the right form -- structured, or scattered around? How
  much effort does the model spend finding the context it needs?
- 1.5. Does each fact in the prompt make sense, and does the model need it for
  the task? A fact the model does not need scatters its attention.
- 1.6. Is each term needed for the task, and does it make sense? Would the
  model have to guess what it means?
- 1.7. Are the input and output contracts well-defined? For every tool the
  model calls: what each argument means, its type and allowed values, and what
  the result looks like on success and on failure. For the model's own output:
  its exact shape, where it goes (final message, a tool call, a file), and who
  reads it -- a person, a parser, or another agent with none of this context.
  Describe its size by shape ("one sentence, concise", "one line per item",
  "one or two paragraphs, detailed"), not by a count of words or tokens: the
  model cannot measure a count, spends effort trying, and pads toward it.
- 1.8. Are there proper stop conditions? When the task asks for an exhaustive
  search or lookup, or repeats an action, does the prompt define when the
  result is enough -- what counts as covered, when to stop looking, what to do
  when a budget (steps, time, size) runs out? And is "nothing found" or a
  partial result a valid answer, named as such, so the model reports it rather
  than padding the output with weak results to look done?

**2. Rules** -- for each rule:

- 2.1. Does another rule contradict it?
- 2.2. Can it be applied, given the task and context? Does it move the model
  toward the goal?
- 2.3. Across all rules: is every rule needed to reach the goal the way we
  expect present? Is there an extra rule -- and if so, is it needed after all?

**3. Structure**

- 3.1. Is the prompt well structured? Are related things close together?
- 3.2. Does each term name a single thing? Are different things named the same,
  or nearly the same? That confuses the model and degrades the result.

**4. Changes**

- 4.1. A change to one part of the prompt means reviewing the rest and fixing
  anything that depended on the changed content. That includes this checklist:
  after applying fixes, walk it again over the whole prompt.

## Reporting a review

One entry per finding:

- **Rule** -- the checklist number (e.g. `2.1`).
- **Where** -- the file or prompt part, and the exact text, quoted.
- **Problem** -- what the model will do wrong because of it.
- **Fix** -- the replacement text, or what to delete.

Order findings by how far they move the model from the goal; a contradiction
(2.1) or a task that misses the goal (1.2) outranks wording. Say which questions
you could not answer and why -- usually an unstated goal.
