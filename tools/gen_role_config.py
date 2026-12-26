"""Write the services' per-role configuration (master, zonal) into packaging/theia/config/, where both package rules
take it from (deb and rpm alike, /opt/theia/config/<role>/).

    python3 tools/gen_role_config.py           # after a change of the services' rig or their .art defaults
    python3 tools/gen_role_config.py --check   # 1 when the folder is not what the rig makes now

The files are generated and kept in the tree, as artheia's other outputs are: the build stays hermetic, and a
change of them shows in review. tools/test_role_config.py runs --check.
"""
import filecmp
import shutil
import sys
import tempfile
from pathlib import Path

HERE = Path(__file__).resolve().parent
sys.path.insert(0, str(HERE))
import theia  # noqa: E402

FOLDER = HERE.parent / "packaging" / "theia" / "config"


def differences(a: Path, b: Path) -> list:
    c = filecmp.dircmp(a, b)
    out = [str(Path(a.name) / n) for n in c.left_only + c.right_only + c.diff_files + c.funny_files]
    for sub in c.common_dirs:
        out += [str(Path(a.name) / d) for d in differences(a / sub, b / sub)]
    return out


def main(argv) -> int:
    with tempfile.TemporaryDirectory() as td:
        made = Path(td) / "config"
        if theia._generate_role_configs(made) != 0:
            return 2
        if "--check" in argv:
            bad = differences(FOLDER, made) if FOLDER.is_dir() else ["(no folder)"]
            if bad:
                print("gen_role_config: packaging/theia/config is not what the rig makes now: " + ", ".join(bad)
                      + "; run python3 tools/gen_role_config.py", file=sys.stderr)
                return 1
            return 0
        shutil.rmtree(FOLDER, ignore_errors=True)
        shutil.copytree(made, FOLDER)
    print(f"gen_role_config: {FOLDER.relative_to(HERE.parent)} written")
    return 0


if __name__ == "__main__":
    sys.exit(main(sys.argv[1:]))
