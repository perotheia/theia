"""go_process: a Go program at the path a C++ process has, bazel-bin/<package>/<name>."""

load("@rules_go//go:def.bzl", "go_binary")

def _at_name_impl(ctx):
    out = ctx.actions.declare_file(ctx.label.name)
    ctx.actions.symlink(output = out, target_file = ctx.executable.binary, is_executable = True)
    return DefaultInfo(executable = out, files = depset([out]))

_at_name = rule(
    implementation = _at_name_impl,
    attrs = {"binary": attr.label(executable = True, cfg = "target", mandatory = True)},
    executable = True,
)

def go_process(name, visibility = None, **kwargs):
    """A static binary without cgo: it runs on any image of its architecture."""
    # rules_go builds it in a configuration of its own, outside bazel-bin; the tools that
    # install and package processes look in bazel-bin.
    go_binary(name = name + "_go", pure = "on", static = "on", visibility = ["//visibility:private"], **kwargs)
    _at_name(name = name, binary = name + "_go", visibility = visibility)
