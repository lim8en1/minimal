---
description: Draft release notes from recent commits (pass the version)
args: [version]
sources:
  commits:
    # Each git command on its own: inside the pipeline its failure would be
    # head's success, and a prompt with no commits would be submitted.
    run: ["/bin/sh", "-c", "tag=$(git describe --tags --abbrev=0) || exit 1; log=$(git log --oneline \"$tag\"..HEAD) || exit 1; printf '%s\\n' \"$log\" | head -n 40"]
---
Draft release notes for {{ version }}.

Commits since the last tag:
{{ commits }}
