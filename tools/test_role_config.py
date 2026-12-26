"""The per-role configuration kept in packaging/theia/config/ is what the services' rig makes now."""
import os
import subprocess
import sys
from pathlib import Path

import pytest

HERE = Path(__file__).resolve().parent
BIN = Path(sys.executable).parent


@pytest.mark.skipif(not (BIN / "artheia").exists(), reason="artheia is not installed beside this python")
def test_the_kept_role_config_is_current():
    env = {**os.environ, "PATH": f"{BIN}{os.pathsep}{os.environ.get('PATH', '')}"}
    r = subprocess.run([sys.executable, "-W", "ignore", str(HERE / "gen_role_config.py"), "--check"],
                       env=env, capture_output=True, text=True, timeout=300)
    assert r.returncode == 0, r.stderr[-2000:]
