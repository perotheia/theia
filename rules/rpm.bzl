"""rpm.bzl — the Theia .rpm packaging rule (`pkg_rpm`).

Output <package>-<version>-<release>.<arch>.rpm, RPM arch names (x86_64,
aarch64, noarch): the format of AGL and other Yocto images built with
PACKAGE_CLASSES=package_rpm, installed with `rpm -i` (or dnf from a feed).
Theia's other format is .deb (rules/deb.bzl); RPM replaced the opkg .ipk.

The payload is staged exactly as pkg_deb stages it (rules/pkg_stage.bzl:
`files` + `data`/`prefix`/`strip_prefix`, 0755 under bin/ and sbin/, else
0644), then rules/rpmpack.py packs it with rpmbuild (the host's `rpm` package:
`apt-get install rpm`). Nothing is compiled and no dependencies are generated:
`requires` is the whole Requires list, in the target image's package names
(a Debian `depends` list does not carry over). The .rpm is reproducible.

Scripts: `postinst` becomes %post ($1 = 1 install, 2 upgrade), `prerm`
becomes %preun ($1 = 0 erase, 1 upgrade); dpkg passes words instead, so a
script shared with pkg_deb must not read $1. `conffiles` (one absolute path
per line, as for pkg_deb) become %config(noreplace).

The staged tree passes the same NO-KEYS GATE as a .deb (tools/no_keys_gate.py).
"""

load(":pkg_stage.bzl", "src_vars", "stage_inputs")

_RPM_ARCH = {
    "x86_64": "x86_64",
    "k8": "x86_64",
    "amd64": "x86_64",
    "aarch64": "aarch64",
    "arm64": "aarch64",
    "all": "noarch",
    "noarch": "noarch",
}

def _q(s):
    return "'" + s.replace("'", "'\\''") + "'"

def _pkg_rpm_impl(ctx):
    arch = _RPM_ARCH.get(ctx.attr.arch, ctx.attr.arch)
    src_files, copy_cmds = stage_inputs(ctx)
    rpm_name = "%s-%s-%s.%s.rpm" % (ctx.attr.package, ctx.attr.version, ctx.attr.release, arch)
    out = ctx.actions.declare_file(rpm_name)

    extra = []
    opt_args = []

    def _text(name, body, flag):
        if body:
            f = ctx.actions.declare_file(ctx.label.name + "." + name)
            ctx.actions.write(f, body)
            extra.append(f)
            opt_args.append(flag + " '" + f.path + "'")

    _text("description", ctx.attr.description, "--description-file")
    _text("post", ctx.attr.postinst, "--post-file")
    _text("preun", ctx.attr.prerm, "--preun-file")
    for c in [l.strip() for l in ctx.attr.conffiles.splitlines() if l.strip()]:
        opt_args.append("--config '" + c + "'")
    if ctx.attr.prefix.startswith("/opt/"):
        opt_args.append("--own-dir '" + ctx.attr.prefix.rstrip("/") + "'")

    summary = ctx.attr.summary or ctx.attr.description.split("\n")[0]
    gate = ctx.file._keys_gate
    pack = ctx.file._rpmpack
    script = (
        "export PATH=/usr/local/sbin:/usr/local/bin:/usr/sbin:/usr/bin:/sbin:/bin\n" +
        "set -e\n" +
        "\n".join(src_vars(src_files)) + "\n" +
        "TMP=$(mktemp -d)\n" +
        "trap 'rm -rf \"$TMP\"' EXIT\n" +
        "STAGE=\"$TMP/data\"\n" +
        "mkdir -p \"$STAGE\"\n" +
        "\n".join(copy_cmds) + "\n" +
        "python3 '" + gate.path + "' --label '" + rpm_name + "' \"$STAGE\"\n" +
        "python3 '" + pack.path + "' --stage \"$STAGE\" --out '" + out.path + "'" +
        " --name '" + ctx.attr.package + "' --version '" + ctx.attr.version + "'" +
        " --release '" + ctx.attr.release + "' --arch '" + arch + "'" +
        " --summary " + _q(summary) +
        " --license " + _q(ctx.attr.license) +
        " --requires " + _q(ctx.attr.requires) +
        " --provides " + _q(ctx.attr.provides) +
        " " + " ".join(opt_args) + "\n"
    )
    ctx.actions.run_shell(
        command = script,
        inputs = depset(src_files + extra + [gate, pack]),
        outputs = [out],
        mnemonic = "PkgRpm",
        progress_message = "PkgRpm " + rpm_name,
        execution_requirements = {"no-sandbox": "1"},
    )
    return [DefaultInfo(files = depset([out]))]

pkg_rpm = rule(
    implementation = _pkg_rpm_impl,
    attrs = {
        "package": attr.string(mandatory = True),
        "version": attr.string(default = "0.1.0"),
        "release": attr.string(default = "1"),
        # Bazel CPU or Debian name (x86_64/amd64, aarch64/arm64) or "all".
        "arch": attr.string(default = "x86_64"),
        "summary": attr.string(default = ""),
        "description": attr.string(mandatory = True),
        "license": attr.string(default = "Apache-2.0"),
        # Debian-style list ("a, b (>= 1.0)") of the TARGET image's packages.
        "requires": attr.string(default = ""),
        "provides": attr.string(default = ""),
        "files": attr.label_keyed_string_dict(allow_files = True),
        "data": attr.label_list(allow_files = True),
        "prefix": attr.string(default = "/opt/theia"),
        "strip_prefix": attr.string(default = ""),
        "postinst": attr.string(default = ""),
        "prerm": attr.string(default = ""),
        "conffiles": attr.string(default = ""),
        "_keys_gate": attr.label(
            default = Label("//tools:no_keys_gate.py"),
            allow_single_file = True,
        ),
        "_rpmpack": attr.label(
            default = Label("//rules:rpmpack.py"),
            allow_single_file = True,
        ),
    },
)
