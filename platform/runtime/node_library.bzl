"""A node as a shared library that a running process loads (library/NodeLibrary.hh)."""

load("@rules_cc//cc:defs.bzl", "cc_binary")

def theia_node_library(name, srcs, deps, copts = [], **kwargs):
    """lib<name>.so. `deps` must not lead to //platform/runtime:runtime, only to its headers.

    The build fails when the library would hold a runtime of its own (a second mux, a second
    logger: it would load and never answer), or a "unique" symbol (it would then stay in the
    process after its unload: some dependency is compiled without -fno-gnu-unique).
    """
    so = "unchecked/lib%s.so" % name
    cc_binary(
        name = so,
        srcs = srcs,
        copts = ["-std=c++17", "-Wall", "-Wextra", "-fPIC", "-fno-gnu-unique"] + copts,
        linkshared = True,
        deps = deps + [Label("//platform/runtime:node_library_headers")],
        tags = ["manual"],
        **kwargs
    )
    native.genrule(
        name = name,
        srcs = [so],
        outs = ["lib%s.so" % name],
        cmd = """
            readelf -W --dyn-syms $< > $@.syms || exit 1
            own=$$(awk '$$5 == "GLOBAL" && $$7 != "UND" && $$8 ~ /^_ZN5theia7runtime/ {print $$8}' $@.syms | head -3)
            uni=$$(awk '$$5 == "UNIQUE" {print $$8}' $@.syms | head -3)
            rm -f $@.syms
            [ -z "$$own" ] || { echo "%s: a dependency links //platform/runtime:runtime into the library; use :node_library_headers. It defines: $$own" >&2; exit 1; }
            [ -z "$$uni" ] || { echo "%s: could never be unloaded, a dependency is compiled without -fno-gnu-unique: $$uni" >&2; exit 1; }
            cp $< $@
        """ % (name, name),
        visibility = ["//visibility:public"],
    )
