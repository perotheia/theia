"""deb.bzl — the Theia .deb packaging rule (`pkg_deb`).

Output <package>_<version>_<arch>.deb, Debian arch names (amd64/arm64/all),
control with Installed-Size: an ar(1) archive of debian-binary +
control.tar.gz + data.tar.gz that dpkg installs. Theia's other format is .rpm
(rules/rpm.bzl, `pkg_rpm`) for AGL and other Yocto images; the two rules stage
their payload with the same helper (rules/pkg_stage.bzl). Theia used to ship
an opkg .ipk from this rule; RPM replaced it.

`files` is the single-file → explicit-dest map (binaries, scripts); `data` +
`prefix` stages whole source/header trees preserving their workspace-relative
path. Both land in the same data.tar.gz.

NO-KEYS GATE (hardening H): before packing, the staged tree is scanned by
tools/no_keys_gate.py — a *.key, a private-key PEM, an O=Theia Dev certificate,
a tskey- or an S3 secret anywhere in the package FAILS the build action (the
message names the file). There is no opt-out at this level: the packaged debs are
release artifacts.
"""

load(":pkg_stage.bzl", "src_vars", "stage_inputs")

# Bazel CPU constraint value → Debian arch name.
_DEB_ARCH = {
    "x86_64": "amd64",
    "k8": "amd64",
    "aarch64": "arm64",
    "arm64": "arm64",
    "all": "all",
}

def _arch_for(raw):
    return _DEB_ARCH.get(raw, raw)

def _render_control(attrs, arch, installed_kb):
    lines = [
        "Package: " + attrs.package,
        "Version: " + attrs.version,
        "Architecture: " + arch,
        "Section: " + attrs.section,
        "Priority: " + attrs.priority,
        "Maintainer: " + attrs.maintainer,
    ]
    lines.append("Installed-Size: " + str(installed_kb))
    if attrs.depends:
        lines.append("Depends: " + attrs.depends)
    if attrs.provides:
        lines.append("Provides: " + attrs.provides)
    lines.append("Description: " + attrs.description)
    return "\n".join(lines) + "\n"

def _pkg_deb_impl(ctx):
    arch = _arch_for(ctx.attr.arch)
    src_files, copy_cmds = stage_inputs(ctx)

    deb_name = ctx.attr.package + "_" + ctx.attr.version + "_" + arch + ".deb"
    out_deb = ctx.actions.declare_file(deb_name)

    def _script_block(name, body):
        if not body:
            return ""
        return (
            "cat > \"$CTRL/" + name + "\" << '__" + name.upper() + "_EOF__'\n" +
            body + "\n__" + name.upper() + "_EOF__\n" +
            "chmod 755 \"$CTRL/" + name + "\"\n"
        )

    # Installed-Size is in KiB of the staged data tree (dpkg convention).
    gate = ctx.file._keys_gate
    script = (
        "export PATH=/usr/local/sbin:/usr/local/bin:/usr/sbin:/usr/bin:/sbin:/bin\n" +
        "set -e\n" +
        "\n".join(src_vars(src_files)) + "\n" +
        "TMP=$(mktemp -d)\n" +
        "trap 'rm -rf \"$TMP\"' EXIT\n" +
        "STAGE=\"$TMP/data\"\n" +
        "CTRL=\"$TMP/ctrl\"\n" +
        "mkdir -p \"$STAGE\" \"$CTRL\"\n" +
        "\n".join(copy_cmds) + "\n" +
        # NO-KEYS GATE on exactly what is about to be packed.
        "python3 '" + gate.path + "' --label '" + deb_name + "' \"$STAGE\"\n" +
        "INSTALLED_KB=$(du -sk \"$STAGE\" | cut -f1)\n" +
        # control rendered at action time so Installed-Size reflects the stage.
        "cat > \"$CTRL/control\" << __CONTROL_EOF__\n" +
        _render_control(ctx.attr, arch, "$INSTALLED_KB") +
        "__CONTROL_EOF__\n" +
        _script_block("postinst", ctx.attr.postinst) +
        _script_block("prerm", ctx.attr.prerm) +
        _script_block("conffiles", ctx.attr.conffiles) +
        # Own all packaged files as root:root — a .deb records the archive uid/
        # gid and dpkg restores them on install. Without this, files land owned
        # by whoever ran bazel (the build user), not root. (--numeric-owner so
        # the build host's /etc/passwd can't leak a name for uid 0.)
        "( cd \"$STAGE\" && tar --owner=0 --group=0 --numeric-owner -czf \"$TMP/data.tar.gz\" . )\n" +
        "( cd \"$CTRL\"  && tar --owner=0 --group=0 --numeric-owner -czf \"$TMP/control.tar.gz\" . )\n" +
        "printf '2.0\\n' > \"$TMP/debian-binary\"\n" +
        "ar cr '" + out_deb.path + "' \"$TMP/debian-binary\" " +
        "\"$TMP/control.tar.gz\" \"$TMP/data.tar.gz\"\n" +
        "echo 'Built: " + deb_name + "'\n"
    )

    ctx.actions.run_shell(
        command = script,
        inputs = depset(src_files + [gate]),
        outputs = [out_deb],
        mnemonic = "PkgDeb",
        progress_message = "PkgDeb " + deb_name,
        execution_requirements = {"no-sandbox": "1"},
    )
    return [DefaultInfo(files = depset([out_deb]))]

pkg_deb = rule(
    implementation = _pkg_deb_impl,
    attrs = {
        "package": attr.string(mandatory = True),
        "version": attr.string(default = "0.1.0"),
        # Default amd64; pass arch="aarch64"/"arm64" or "all" (python pkgs).
        "arch": attr.string(default = "amd64"),
        "section": attr.string(default = "misc"),
        "priority": attr.string(default = "optional"),
        "maintainer": attr.string(default = "Theia <theia@example.com>"),
        "description": attr.string(mandatory = True),
        "depends": attr.string(default = ""),
        "provides": attr.string(default = ""),
        # Single-file → absolute dest (binaries, scripts, configs).
        "files": attr.label_keyed_string_dict(allow_files = True),
        # Source/header trees staged under `prefix`, preserving short_path
        # (minus `strip_prefix`).
        "data": attr.label_list(allow_files = True),
        "prefix": attr.string(default = "/opt/theia"),
        "strip_prefix": attr.string(default = ""),
        "postinst": attr.string(default = ""),
        "prerm": attr.string(default = ""),
        "conffiles": attr.string(default = ""),
        # The no-keys scanner (stdlib python) run over the staged tree.
        "_keys_gate": attr.label(
            default = Label("//tools:no_keys_gate.py"),
            allow_single_file = True,
        ),
    },
)
