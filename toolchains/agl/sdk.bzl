"""Repository rule: the AGL SDK (a Yocto `populate_sdk` install) as the `agl` target.

The SDK is host data (an installer per image release, gitignored like the Debian
sysroots): point THEIA_AGL_SDK at its install dir, or link it at
third_party/sysroot/agl-x86_64. It holds the target sysroot (sysroots/<tune>-agl-linux:
the image's own libs and headers) and the native SDK sysroot (sysroots/x86_64-aglsdk-linux:
the cross gcc, protoc and grpc_cpp_plugin matching the image's protobuf and grpc).

The gRPC/protobuf link line is DERIVED from the SDK's pkg-config at fetch time
(AGL_GRPC_LIBS), not hand-kept: the image ships grpc/protobuf/abseil as SHARED base-OS
libraries (IVX-PLT-003 §2, base OS and shared ABI), so theia links them dynamically and
their exact closure follows the image release.
"""

def _module_root(rctx, anchor):
    return str(rctx.path(anchor).realpath.dirname)

def _agl_sdk_impl(rctx):
    root = _module_root(rctx, rctx.attr._anchor)
    sdk = rctx.os.environ.get("THEIA_AGL_SDK", "") or root + "/third_party/sysroot/agl-x86_64"
    p = rctx.path(sdk)
    sysroot = ""
    native = ""
    libs = []
    if p.exists:
        sdk = str(p.realpath)
        for d in p.realpath.get_child("sysroots").readdir():
            if d.basename.endswith("sdk-linux"):
                native = str(d)
            elif d.basename.endswith("-linux"):
                sysroot = str(d)
        if sysroot:
            r = rctx.execute(["pkg-config", "--libs", "grpc++", "protobuf"], environment = {
                "PKG_CONFIG_PATH": "",
                "PKG_CONFIG_LIBDIR": sysroot + "/usr/lib/pkgconfig:" + sysroot + "/usr/share/pkgconfig",
                "PKG_CONFIG_SYSROOT_DIR": sysroot,
            })
            if r.return_code == 0:
                libs = [f for f in r.stdout.replace("\n", " ").split(" ") if f.startswith("-l")]
    rctx.file("BUILD.bazel", 'exports_files(["path.bzl"])\n')
    rctx.file("path.bzl", "\n".join([
        'AGL_SDK = "%s"' % sdk,
        'AGL_SYSROOT = "%s"' % sysroot,
        'AGL_NATIVE = "%s"' % native,
        "AGL_GRPC_LIBS = %s" % repr(libs),
        "",
    ]))

agl_sdk = repository_rule(
    implementation = _agl_sdk_impl,
    attrs = {"_anchor": attr.label(default = Label("//:MODULE.bazel"))},
    environ = ["THEIA_AGL_SDK"],
    local = True,
)
