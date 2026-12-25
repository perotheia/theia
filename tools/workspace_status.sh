#!/bin/sh
# What `bazel build --stamp` writes into the supervisor: the commit of THIS checkout of Theia, whichever workspace
# builds (`theia` passes it as --workspace_status_command). STABLE_: another commit builds the stamp anew.
cd "$(dirname "$0")/.." || exit 0
sha=$(git rev-parse --short=12 HEAD 2>/dev/null) || exit 0
[ -z "$(git status --porcelain --untracked-files=no --ignore-submodules=none 2>/dev/null)" ] || sha=$sha-changed
echo "STABLE_THEIA_GIT_SHA $sha"
