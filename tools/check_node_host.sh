#!/bin/sh
# check_node_host.sh HOST LIBRUNTIME.a [NODE_LIBRARY.so]
# Can HOST load node libraries? It must export the whole runtime: a static link drops what the
# host itself does not use, and without -rdynamic nothing is exported. With a library: every
# runtime symbol that library needs is there. Exit 1 and the missing names otherwise.
# For a host that is not built by Bazel; its link line is
#   g++ ... -rdynamic -Wl,--whole-archive libruntime.a -Wl,--no-whole-archive -lpthread -ldl
[ $# -ge 2 ] || { sed -n 2,7p "$0"; exit 2; }
t=$(mktemp -d) || exit 2; trap 'rm -f "$t/have" "$t/want"; rmdir "$t"' EXIT
nm -D --defined-only "$1" | awk '{print $3}' | sort -u > "$t/have"
{ nm --defined-only "$2" 2>/dev/null | awk '$2 ~ /^[TDBR]$/ {print $3}'
  [ -z "$3" ] || nm -D --undefined-only "$3" | awk '$1 == "U" && $2 ~ /^_ZNK?5theia/ {print $2}'
} | sort -u > "$t/want"
n=$(wc -l < "$t/want"); [ "$n" -gt 50 ] || { echo "FAIL: only $n symbols in $2, is it the runtime?"; exit 1; }
missing=$(comm -23 "$t/want" "$t/have")
[ -z "$missing" ] || { echo "FAIL: $1 does not export $(echo "$missing" | wc -l) of $n symbols of the runtime:"
                       echo "$missing" | head -10 | c++filt; exit 1; }
echo "ok: $1 exports all $n symbols"
