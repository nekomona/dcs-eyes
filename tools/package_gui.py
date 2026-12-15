"""Bundle the Tk GUI and the Windows layer's deployment payload into one executable."""

import argparse
import os
from pathlib import Path
import shutil
import subprocess
import sys


def package(dll, manifest, settings, cockpits, json_license, work, output, name):
    root = Path(__file__).resolve().parents[1]
    work, output = work.resolve(), output.resolve()
    payload = work / "payload"
    payload.mkdir(parents=True, exist_ok=True)
    for path in (dll, manifest, settings, root / "dcs-eyes-defaults.json", root / "scripts/install.ps1",
                 root / "scripts/uninstall.ps1", root / "scripts/dcs-eyes-install-common.ps1",
                 root / "scripts/dcs-eyes-view.lua"):
        shutil.copyfile(path, payload / path.name)
    shutil.copytree(cockpits, payload / "cockpits-defaults", dirs_exist_ok=True)
    shutil.copyfile(json_license, payload / "JsonCpp-LICENSE.txt")
    exporter = root / "cockpit-positions" / "tools"
    gui = root / "gui"
    icon = gui / "dcs-eyes.ico"

    environment = dict(os.environ, PYINSTALLER_CONFIG_DIR=str(work / "cache"))
    subprocess.run([
        sys.executable, "-m", "PyInstaller", "--onefile", "--windowed", "--noconfirm", "--noupx",
        "--name", name, "--distpath", str(output), "--workpath", str(work / "build"),
        "--icon", str(icon), "--add-data", f"{icon}{os.pathsep}.",
        "--specpath", str(work), "--add-data", f"{payload}{os.pathsep}payload",
        "--paths", str(exporter), "--add-data", f"{exporter / 'dump_elements.lua'}{os.pathsep}.",
        "--recursive-copy-metadata", "luaparser",
        str(gui / "dcs_eyes_gui.py"),
    ], cwd=root, env=environment, check=True)


if __name__ == "__main__":
    parser = argparse.ArgumentParser(description=__doc__)
    for option in ("dll", "manifest", "settings", "cockpits", "json-license", "work", "output"):
        parser.add_argument(f"--{option}", type=Path, required=True)
    parser.add_argument("--name", required=True)
    args = parser.parse_args()
    package(args.dll, args.manifest, args.settings, args.cockpits, args.json_license, args.work, args.output, args.name)
