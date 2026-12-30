#!/usr/bin/env python3
"""rpmpack.py — pack a staged file tree into a binary .rpm with rpmbuild.

Theia ships two package formats: .deb (Debian-derived hosts, rules/deb.bzl) and
.rpm (AGL and other Yocto images built with PACKAGE_CLASSES=package_rpm). This
script is the one place an .rpm is made. Both `pkg_rpm` (rules/rpm.bzl) and the
DIST path (`dist_pkg(format="rpm")`, rules/pack_pkg.py) hand it a staged tree:
the files exactly where they land on the target, with their final modes.

Nothing is compiled. rpmbuild only packs the tree: no automatic Requires/
Provides (the binaries are cross-built for another sysroot), no strip, no
debuginfo, no /usr/lib/.build-id links, so the payload is the staged tree and
nothing else. --target sets the RPM arch without a cross toolchain.

The output is reproducible: every staged mtime is set to SOURCE_DATE_EPOCH (0
when unset), the build time and build host are fixed, and the payload is gzip
(level 9), in the package format 4, which every rpm since 4.4 reads (left to
itself, rpm 6 writes its format 6).

Dpkg and rpm call their scripts differently. `postinst` becomes %post (rpm
passes $1 = 1 on install, 2 on upgrade; dpkg passes "configure") and `prerm`
becomes %preun ($1 = 0 on erase, 1 on upgrade; dpkg passes "remove" or
"upgrade"). Theia's scripts don't read $1; a script that does must handle both.

Library use: `pack(...)`. Command line (the pkg_rpm rule):
    rpmpack.py --stage DIR --out FILE --name N --version V --arch A \\
               --summary S [--description-file F] [--requires R] [--provides P] \\
               [--own-dir /opt/theia] [--post-file F] [--preun-file F] \\
               [--config /etc/x.conf ...]
"""
from __future__ import annotations

import argparse
import os
import re
import shutil
import stat
import subprocess
import sys
import tempfile

# Bazel CPU / Debian arch name → RPM arch.
RPM_ARCH = {
    "amd64": "x86_64",
    "k8": "x86_64",
    "x86_64": "x86_64",
    "arm64": "aarch64",
    "aarch64": "aarch64",
    "all": "noarch",
    "noarch": "noarch",
}

# Directories a package must not claim: they belong to the base filesystem.
_SYSTEM_DIRS = {
    "/", "/etc", "/opt", "/usr", "/usr/bin", "/usr/sbin", "/usr/lib",
    "/usr/lib64", "/usr/share", "/usr/libexec", "/usr/include", "/lib",
    "/lib64", "/bin", "/sbin", "/var", "/var/lib", "/run", "/srv",
    "/etc/systemd", "/etc/systemd/system", "/usr/lib/systemd",
    "/usr/lib/systemd/system", "/lib/systemd", "/lib/systemd/system",
}

_DEB_CONSTRAINT = re.compile(r"^\s*([^\s(]+)\s*(?:\(\s*([<>=]+)\s*([^)\s]+)\s*\))?\s*$")


def rpm_arch(raw: str) -> str:
    return RPM_ARCH.get(raw, raw)


def rpm_deps(spec: str) -> list[str]:
    """`a, b (>= 1.2)` → ['a', 'b >= 1.2']. Takes the Debian-style list the
    rules already use, so a caller writes one syntax; the names must still be
    the target distro's package names. Alternatives (`a | b`) have no plain
    rpm form and are refused."""
    out = []
    for part in (p.strip() for p in spec.split(",")):
        if not part:
            continue
        if "|" in part:
            raise ValueError(f"rpm has no '|' alternatives: {part!r}")
        m = _DEB_CONSTRAINT.match(part)
        if not m:
            raise ValueError(f"cannot read dependency {part!r}")
        name, op, ver = m.groups()
        if op:
            op = {"<<": "<", ">>": ">"}.get(op, op)
            out.append(f"{name} {op} {ver}")
        else:
            out.append(name)
    return out


def _files_line(path: str) -> str:
    if any(c in path for c in '*?[]{}"\\\n'):
        raise ValueError(f"rpm %files can't name {path!r} (glob or quote character)")
    return '"' + path.replace("%", "%%") + '"'


def _spec(name, version, release, summary, description, license_, arch,
          requires, provides, stage, own_dirs, configs, post, preun) -> str:
    files, dirs, paths = [], [], set()
    for root, dnames, fnames in os.walk(stage):
        dnames.sort()
        rel_root = "/" + os.path.relpath(root, stage) if root != stage else "/"
        rel_root = rel_root.rstrip("/") or "/"
        if rel_root != "/" and rel_root not in _SYSTEM_DIRS and any(
                rel_root == d or rel_root.startswith(d.rstrip("/") + "/") for d in own_dirs):
            # 0755 whatever the build user's umask made of the staging dir.
            dirs.append(f"%dir %attr(0755,root,root) {_files_line(rel_root)}")
        for fn in sorted(fnames):
            full = os.path.join(root, fn)
            path = (rel_root.rstrip("/") + "/" + fn)
            mode = stat.S_IMODE(os.lstat(full).st_mode)
            paths.add(path)
            conf = "%config(noreplace) " if path in configs else ""
            files.append(f"{conf}%attr({mode:04o},root,root) {_files_line(path)}")
    missing = sorted(set(configs) - paths)
    if missing:
        raise ValueError(f"config files not in the package: {missing}")

    lines = [
        f"Name: {name}",
        f"Version: {version}",
        f"Release: {release}",
        f"Summary: {summary}",
        f"License: {license_}",
        "AutoReqProv: no",
    ]
    if arch == "noarch":
        lines.append("BuildArch: noarch")
    lines += [f"Requires: {r}" for r in requires]
    lines += [f"Provides: {p}" for p in provides]
    lines += ["", "%description", description.strip() or summary, "",
              "%install", f"cp -a '{stage}/.' %{{buildroot}}/", ""]
    if post:
        lines += ["%post -p /bin/sh", post.rstrip("\n"), ""]
    if preun:
        lines += ["%preun -p /bin/sh", preun.rstrip("\n"), ""]
    lines += ["%files"] + dirs + files + [""]
    return "\n".join(lines)


def pack(stage: str, out: str, name: str, version: str, arch: str, summary: str,
         description: str = "", release: str = "1", license_: str = "Apache-2.0",
         requires: str = "", provides: str = "", own_dirs=("/opt/theia",),
         configs=(), post: str = "", preun: str = "") -> str:
    """Pack `stage` into `out` (the file name is the caller's). Returns out."""
    if shutil.which("rpmbuild") is None:
        raise RuntimeError("rpmbuild not found: install the 'rpm' package "
                           "(Debian/Ubuntu: apt-get install rpm)")
    arch = rpm_arch(arch)
    if "-" in version:
        raise ValueError(f"rpm Version can't contain '-': {version!r}")
    epoch = int(os.environ.get("SOURCE_DATE_EPOCH", "0"))
    with tempfile.TemporaryDirectory() as tmp:
        # A private copy, so the mtime reset never touches the caller's tree.
        tree = os.path.join(tmp, "tree")
        shutil.copytree(stage, tree, symlinks=True)
        for root, dnames, fnames in os.walk(tree):
            for n in dnames + fnames:
                os.utime(os.path.join(root, n), (epoch, epoch), follow_symlinks=False)
        os.utime(tree, (epoch, epoch))
        spec = os.path.join(tmp, name + ".spec")
        with open(spec, "w") as f:
            f.write(_spec(name, version, release, summary, description, license_,
                          arch, rpm_deps(requires), rpm_deps(provides), tree,
                          list(own_dirs), set(configs), post, preun))
        outdir = os.path.join(tmp, "out")
        defines = {
            "_topdir": os.path.join(tmp, "top"),
            "_rpmdir": outdir,
            "_build_name_fmt": "pkg.rpm",
            "_buildhost": "theia",
            "debug_package": "%{nil}",
            "__os_install_post": "%{nil}",
            "_build_id_links": "none",
            "_rpmformat": "4",
            "_binary_payload": "w9.gzdio",
            "use_source_date_epoch_as_buildtime": "1",
            "clamp_mtime_to_source_epoch": "1",
            "_binaries_in_noarch_packages_terminate_build": "0",
        }
        cmd = ["rpmbuild", "-bb", "--quiet"]
        if arch != "noarch":
            cmd += ["--target", arch + "-linux"]
        for k, v in defines.items():
            cmd += ["--define", f"{k} {v}"]
        cmd.append(spec)
        env = dict(os.environ, SOURCE_DATE_EPOCH=str(epoch), LC_ALL="C", TZ="UTC")
        r = subprocess.run(cmd, env=env, capture_output=True, text=True)
        if r.returncode != 0:
            sys.stderr.write(r.stdout + r.stderr)
            raise RuntimeError(f"rpmbuild failed for {name}")
        built = os.path.join(outdir, "pkg.rpm")
        if os.path.exists(out):
            os.remove(out)
        shutil.copyfile(built, out)
    return out


def main(argv: list[str]) -> int:
    ap = argparse.ArgumentParser(description=__doc__.split("\n")[0])
    ap.add_argument("--stage", required=True)
    ap.add_argument("--out", required=True)
    ap.add_argument("--name", required=True)
    ap.add_argument("--version", required=True)
    ap.add_argument("--release", default="1")
    ap.add_argument("--arch", required=True)
    ap.add_argument("--summary", required=True)
    ap.add_argument("--description-file")
    ap.add_argument("--license", default="Apache-2.0")
    ap.add_argument("--requires", default="")
    ap.add_argument("--provides", default="")
    ap.add_argument("--own-dir", action="append", default=[])
    ap.add_argument("--post-file")
    ap.add_argument("--preun-file")
    ap.add_argument("--config", action="append", default=[])
    a = ap.parse_args(argv)

    def _read(p):
        if not p:
            return ""
        with open(p) as f:
            return f.read()

    try:
        pack(a.stage, a.out, a.name, a.version, a.arch, a.summary,
             description=_read(a.description_file), release=a.release,
             license_=a.license, requires=a.requires, provides=a.provides,
             own_dirs=a.own_dir or ["/opt/theia"], configs=a.config,
             post=_read(a.post_file), preun=_read(a.preun_file))
    except (ValueError, RuntimeError) as e:
        sys.stderr.write(f"rpmpack: {a.name}: {e}\n")
        return 1
    sys.stderr.write(f"Built: {os.path.basename(a.out)} ({rpm_arch(a.arch)})\n")
    return 0


if __name__ == "__main__":
    sys.exit(main(sys.argv[1:]))
