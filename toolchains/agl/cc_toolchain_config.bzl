"""CPU-agl-linux toolchain config: the AGL SDK's cross gcc over the image's sysroot.

On x86_64 the same cpu as the host, different ABI (AGL glibc 2.43, libstdc++ 15, /usr/lib
loader, the image's own grpc/protobuf): selected by the //rules/config:distro_agl
constraint, never by cpu alone.
"""
load("@rules_cc//cc:defs.bzl", "CcToolchainConfigInfo")
load("@rules_cc//cc:cc_toolchain_config_lib.bzl", "feature", "flag_group", "flag_set", "tool_path")
load("@rules_cc//cc/private/toolchain_config:cc_toolchain_config_info.bzl",
     "create_cc_toolchain_config_info")
load("@bazel_tools//tools/build_defs/cc:action_names.bzl", "ACTION_NAMES")

# Bazel's name of the cpu, and the image's tune as the SDK's environment-setup sets it.
_CPUS = {
    "x86_64": ("k8", ["-march=corei7", "-mtune=corei7", "-mfpmath=sse", "-msse4.2"]),   # corei7-64: the emulator
    "aarch64": ("aarch64", ["-mcpu=cortex-a72"]),                                       # cortexa72: raspberrypi4-64
}

_ALL_COMPILE = [
    ACTION_NAMES.c_compile, ACTION_NAMES.cpp_compile, ACTION_NAMES.linkstamp_compile,
    ACTION_NAMES.assemble, ACTION_NAMES.preprocess_assemble, ACTION_NAMES.cpp_header_parsing,
    ACTION_NAMES.cpp_module_compile, ACTION_NAMES.cpp_module_codegen,
]
_ALL_LINK = [
    ACTION_NAMES.cpp_link_executable, ACTION_NAMES.cpp_link_dynamic_library,
    ACTION_NAMES.cpp_link_nodeps_dynamic_library,
]

def _impl(ctx):
    sysroot, native = ctx.attr.sysroot, ctx.attr.native
    triple = ctx.attr.cpu + "-agl-linux"
    bazel_cpu, tune = _CPUS[ctx.attr.cpu]
    bindir = native + "/usr/bin/" + triple + "/" + triple + "-"
    tool_paths = [tool_path(name = n, path = bindir + t) for n, t in [
        ("gcc", "gcc"), ("g++", "g++"), ("ar", "ar"), ("cpp", "cpp"), ("gcov", "gcov"),
        ("ld", "ld"), ("nm", "nm"), ("objcopy", "objcopy"), ("objdump", "objdump"),
        ("strip", "strip"),
    ]]
    compile_flags = feature(
        name = "default_compile_flags",
        enabled = True,
        flag_sets = [flag_set(actions = _ALL_COMPILE, flag_groups = [flag_group(flags = ["--sysroot=" + sysroot] + tune + [
            "-fstack-protector-strong", "-D_FORTIFY_SOURCE=2",
            "-no-canonical-prefixes", "-fPIC", "-Wall",
        ])])],
    )
    link_flags = feature(
        name = "default_link_flags",
        enabled = True,
        flag_sets = [flag_set(actions = _ALL_LINK, flag_groups = [flag_group(flags = [
            "--sysroot=" + sysroot,
            "-no-canonical-prefixes",
            "-Wl,-O1", "-Wl,--hash-style=gnu", "-Wl,--as-needed", "-Wl,-z,relro,-z,now",
            "-lstdc++", "-lpthread",
        ])])],
    )
    # An image binary carries no debug info (the SDK has the sources; a debug
    # build is a fastbuild without this feature).
    opt_link = feature(
        name = "opt_link",
        flag_sets = [flag_set(actions = _ALL_LINK, flag_groups = [flag_group(flags = ["-s"])])],
    )
    opt_flags = feature(
        name = "opt",
        implies = ["opt_link"],
        flag_sets = [flag_set(actions = _ALL_COMPILE, flag_groups = [flag_group(flags = ["-O2", "-DNDEBUG"])])],
    )
    return create_cc_toolchain_config_info(
        ctx = ctx,
        toolchain_identifier = triple,
        host_system_name = "x86_64-unknown-linux-gnu",
        target_system_name = triple,
        target_cpu = bazel_cpu,
        target_libc = "glibc",
        compiler = "gcc",
        abi_version = "agl",
        abi_libc_version = "glibc_2.43",
        tool_paths = tool_paths,
        features = [compile_flags, link_flags, opt_link, opt_flags],
        cxx_builtin_include_directories = [
            sysroot + "/usr/include",
            sysroot + "/usr/local/include",
            sysroot + "/usr/lib/" + triple,
            native + "/usr/lib/" + triple,
            native + "/usr/" + triple + "/include",
            # the etcd-cpp-apiv3 submodule, consumed system-style (see aarch64)
            sysroot + "/../../../etcd-cpp-apiv3",
            "/usr/include/nanopb",
        ],
        builtin_sysroot = sysroot,
    )

cc_toolchain_config = rule(
    implementation = _impl,
    attrs = {
        "sysroot": attr.string(mandatory = True),
        "native": attr.string(mandatory = True),
        "cpu": attr.string(default = "x86_64", values = _CPUS.keys()),
    },
    provides = [CcToolchainConfigInfo],
)
