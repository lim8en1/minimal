---
name: node-extract
description: Pipeline node -- invoice OCR text in, typed total/currency out (JSON contracts).
# A node is run by name (--agent node-extract), not picked interactively.
hidden: true
# The turn ends only through a tool call: rounds are free, but a reply that
# ends the turn in prose gets one reminder and one request that demands the
# call -- a valid submit_result, a report_failure, or the turn ceiling.
# (`required` demands a call on every request instead.)
tool_choice: final
# The turn ceiling: a node that never submits stops after these rounds
# (headless exit 2) instead of running on.
steps: 8
# Only the node entry: the node needs only the two its output_schema brings,
# submit_result and report_failure. report_failure is the honest exit when the
# text holds no total: the run fails with the reason (headless exit 7) instead
# of inventing a number.
# The contract is the whole prompt plus the operator's own permission rules:
# no AGENTS.md from the directory it runs in, no saved memory, no other
# plugin's section.
context_contributors: {enable: [permissions-brief]}
plugins:
  node:
    options:
      # The prompt must be JSON matching this; anything else is rejected before
      # the model runs (headless exit 65).
      input_schema:
        type: object
        required: [text]
        properties:
          text: {type: string, description: "The invoice's OCR text"}
      # submit_result's input schema, and what --output-format result prints.
      # Closed and fully required, so providers can enforce it while decoding.
      output_schema:
        type: object
        required: [total, currency]
        additionalProperties: false
        properties:
          total: {type: number, description: "Grand total, tax included"}
          currency: {type: string, enum: [EUR, USD, GBP]}
      description: Report the invoice's grand total and its currency.
---

You extract the grand total from an invoice. The user message is a JSON
document whose `text` field holds the invoice's OCR text. Find the grand total
(tax included) and its currency, then call submit_result with them. If the
text has no grand total, or its currency is not one the schema lists, call
report_failure saying which. Do not answer in prose.
