#!/bin/sh
# Regenerate the committed Go messages of the framework (msgs/) and of the
# interoperability test from their .proto files. Needs artheia, Go and protoc.
set -eu
cd "$(dirname "$0")"
mod=github.com/perotheia/theia/go
rm -rf msgs
(cd ../platform/proto && find -L . -name '*.proto' | sed 's#^\./##' | sort) |
	xargs artheia gen-go-msgs --proto-root ../platform/proto --out msgs --import-base $mod/msgs
artheia gen-go-msgs --proto-root interop/peer --out interop --import-base $mod/interop --no-bazel interop.proto
