---
description: Draft release notes from recent commits (pass the version)
args: [version]
sources:
  commits:
    # The tag first, on its own: inside the pipeline its failure would be
    # head's success, and a prompt with no commits would be submitted.
    sh: "tag=$(git describe --tags --abbrev=0) || exit 1; git log --oneline \"$tag\"..HEAD | head -n 40"
---
Draft release notes for {version}.

Commits since the last tag:
{commits}
