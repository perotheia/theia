"""The deb and the rpm of a machine package carry the same files: the format is only a wrapper.

Reads the packages the build made (bazel build //packaging/theia:machine_debs //packaging/theia:rpms) and compares
each file's path, mode and sha256. Skipped when they are not built, or when dpkg-deb or rpm2cpio is missing.
"""
import hashlib
import shutil
import subprocess
import tarfile
from pathlib import Path

import pytest

OUT = Path(__file__).resolve().parent.parent / "bazel-bin" / "packaging" / "theia"


def _one(pattern):
    found = sorted(OUT.glob(pattern)) if OUT.is_dir() else []
    return found[-1] if found else None


def deb_files(path: Path) -> dict:
    data = subprocess.run(["dpkg-deb", "--fsys-tarfile", str(path)], check=True, capture_output=True).stdout
    import io
    out = {}
    with tarfile.open(fileobj=io.BytesIO(data)) as t:
        for m in t.getmembers():
            if m.isfile():
                out["/" + m.name.lstrip("./")] = (oct(m.mode & 0o7777), hashlib.sha256(t.extractfile(m).read()).hexdigest())
    return out


def rpm_files(path: Path, tmp: Path) -> dict:
    root = tmp / path.name
    root.mkdir()
    cpio = subprocess.run(["rpm2cpio", str(path)], check=True, capture_output=True).stdout
    subprocess.run(["cpio", "-idm", "--quiet", "--no-absolute-filenames"], input=cpio, cwd=root, check=True)
    return {"/" + str(f.relative_to(root)): (oct(f.stat().st_mode & 0o7777), hashlib.sha256(f.read_bytes()).hexdigest())
            for f in root.rglob("*") if f.is_file() and not f.is_symlink()}


@pytest.mark.parametrize("pkg", ["theia-runtime", "theia-services"])
def test_both_formats_carry_the_same_files(pkg, tmp_path):
    deb, rpm = _one(f"{pkg}_*.deb"), _one(f"{pkg}-[0-9]*.rpm")
    if not (deb and rpm) or not (shutil.which("dpkg-deb") and shutil.which("rpm2cpio") and shutil.which("cpio")):
        pytest.skip(f"{pkg}: not built in both formats here, or no dpkg-deb/rpm2cpio")
    d, r = deb_files(deb), rpm_files(rpm, tmp_path)
    assert sorted(set(d) ^ set(r)) == [], f"{pkg}: files in one format only"
    assert {p: d[p] for p in d if d[p] != r[p]} == {}, f"{pkg}: files that differ (mode, sha256) between the formats"
    if pkg == "theia-services":
        assert any(p.startswith("/opt/theia/config/master/") for p in d) and any(p.startswith("/opt/theia/config/zonal/") for p in d)
    else:
        assert "/opt/theia/VERSION" in d
