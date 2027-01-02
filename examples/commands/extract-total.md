---
description: Invoice file -> its grand total, via the node-extract preset
# Pairs with examples/agents/node-extract.md (copy both). Headless:
#   minimal run "/extract-total invoice.txt" --output-format result
args: [file]
# This command's turn runs as the node; the session's own preset is untouched.
agent: node-extract
sources:
  doc:
    run: ["cat", "{{ file }}"]
---
{"text": {{ json.doc }}}
