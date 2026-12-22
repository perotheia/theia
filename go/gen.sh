#!/bin/sh
# Regenerate the committed Go messages (msgs/) from the .proto files Artheia wrote.
# Needs protoc and Go; the protoc version leaves no trace in the output.
set -eu
cd "$(dirname "$0")"
bin=$(mktemp -d)
trap 'rm -rf "$bin"' EXIT
go build -o "$bin/protoc-gen-go" google.golang.org/protobuf/cmd/protoc-gen-go
mod=github.com/perotheia/theia/go
gen() { # INCLUDE PROTO PACKAGE-DIR
	PATH="$bin:$PATH" protoc -I "$1" -I ../platform/proto --go_out=. --go_opt=module=$mod \
		--go_opt=Mplatform_runtime/runtime.proto=$mod/msgs/platform_runtime \
		--go_opt=Msystem/supervisor/supervisor.proto=$mod/msgs/system/supervisor \
		--go_opt=Msystem/services/sm/sm.proto=$mod/msgs/system/services/sm \
		--go_opt=Minterop.proto=$mod/interop "$2"
	sed -i '/^\/\/ \(\t\|- \)*protoc /d; /^\/\/ \tprotoc /d' "$3"/*.pb.go
}
gen ../platform/proto platform_runtime/runtime.proto msgs/platform_runtime
gen ../platform/proto system/supervisor/supervisor.proto msgs/system/supervisor
gen ../platform/proto system/services/sm/sm.proto msgs/system/services/sm
gen interop/peer interop.proto interop
