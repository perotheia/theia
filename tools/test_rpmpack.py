"""rules/rpmpack.py: the .rpm it makes is the same whatever rpm the build machine has.
Here because the workflow runs tools/test_*.py."""
import gzip
import shutil
import struct
import sys
from pathlib import Path

import pytest

sys.path.insert(0, str(Path(__file__).resolve().parents[1] / "rules"))

import rpmpack  # noqa: E402

pytestmark = pytest.mark.skipif(shutil.which("rpmbuild") is None,
                                reason="needs rpmbuild (apt-get install rpm)")


def _pack(tmp: Path, name: str) -> bytes:
    root = tmp / "root/opt/theia/bin"
    root.mkdir(parents=True, exist_ok=True)
    (root / "com").write_bytes(b"\x7fELF" + bytes(60))
    return Path(rpmpack.pack(str(tmp / "root"), str(tmp / name), "a", "1", "x86_64", "t")).read_bytes()


def _payload(rpm: bytes) -> bytes:
    """What follows the lead, the signature header (padded to 8 bytes) and the main header."""
    at = 96
    for pad in (8, 1):
        assert rpm[at:at + 4] == b"\x8e\xad\xe8\x01"
        entries, size = struct.unpack_from(">2I", rpm, at + 8)
        at += 16 + 16 * entries + size
        at += -at % pad
    return gzip.decompress(rpm[at:])


def test_format_4_whatever_rpm_makes_it(tmp_path):
    """rpm 6 writes its own format 6 when nothing is said; older boards read 4."""
    rpm = _pack(tmp_path, "a.rpm")
    assert rpm[:5] == b"\xed\xab\xee\xdb\x03"            # the lead: 3 up to format 4, 4 in format 6
    assert _payload(rpm).startswith(b"070701")           # 07070X in format 6


def test_the_same_bytes_each_time(tmp_path):
    assert _pack(tmp_path, "a.rpm") == _pack(tmp_path, "b.rpm")
