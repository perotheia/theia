"""`theia cert copy` takes the store's address from --s3, $THEIA_S3_URL (its old name) or $THEIA_S3 (every other verb's)."""
import os
import subprocess
import sys
from pathlib import Path

import pytest

THEIA = Path(__file__).resolve().parent / "theia.py"


def _copy(tmp_path, *args, **env):
    (tmp_path / "keys").mkdir()
    (tmp_path / "bin").mkdir()
    log = tmp_path / "aws.log"
    aws = tmp_path / "bin" / "aws"
    aws.write_text(f'#!/bin/sh\necho "$*" >> "{log}"\n')
    aws.chmod(0o755)
    e = {k: v for k, v in os.environ.items() if not k.startswith("THEIA_S3")}
    e.update(env, PATH=f"{tmp_path / 'bin'}:{e['PATH']}")
    keys = ["--dir", str(tmp_path / "keys")]
    subprocess.run([sys.executable, str(THEIA), "cert", "generate", "--bits", "2048", *keys],
                   env=e, check=True, capture_output=True)
    r = subprocess.run([sys.executable, str(THEIA), "cert", "copy", *keys, *args], env=e, capture_output=True, text=True)
    return r, log.read_text() if log.exists() else ""


@pytest.mark.parametrize("args,env,to", [
    ((), {"THEIA_S3": "http://a.test"}, "http://a.test"),
    ((), {"THEIA_S3": "http://a.test", "THEIA_S3_URL": "http://b.test"}, "http://b.test"),
    (("--s3", "http://c.test"), {"THEIA_S3": "http://a.test", "THEIA_S3_URL": "http://b.test"}, "http://c.test"),
])
def test_where_the_key_goes(tmp_path, args, env, to):
    r, log = _copy(tmp_path, *args, **env)
    assert r.returncode == 0, r.stderr
    assert log and all(line.startswith(f"--endpoint-url {to} s3 ") for line in log.splitlines()), log


def test_no_address_is_refused(tmp_path):
    r, log = _copy(tmp_path)
    assert r.returncode == 1 and "$THEIA_S3" in r.stderr and not log
