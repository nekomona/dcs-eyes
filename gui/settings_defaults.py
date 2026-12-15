"""Load the factory defaults used by the GUI and generate the native build inputs."""

import json
import math
from pathlib import Path
import re
import sys


DEFAULTS_NAME = "dcs-eyes-defaults.json"
GAZE_FLAGS = {"CockpitDepthCorrection", "ShowCockpitDepthInVr", "CockpitSnap", "ShowCockpitSnapInVr", "OnlyCockpitControls",
              "ShowMenuSurfacesInVr", "ShowGazeTargetInVr", "MenuOverrideToggle"}


def defaults_path():
    directory = Path(__file__).resolve().parent
    if getattr(sys, "frozen", False):
        return directory / "payload" / DEFAULTS_NAME
    installed = directory / DEFAULTS_NAME
    return installed if installed.is_file() else directory.parent / DEFAULTS_NAME


def load_defaults(path):
    sections = json.loads(path.read_text(encoding="utf-8"))
    if not isinstance(sections, dict) or set(sections) != {"Bindings", "Gaze"}:
        raise ValueError(f"{path} must contain Bindings and Gaze objects.")
    for section, values in sections.items():
        if not isinstance(values, dict):
            raise ValueError(f"{path}: {section} must be an object.")
        for key, value in values.items():
            if not re.fullmatch(r"[A-Z][A-Za-z0-9]*", key):
                raise ValueError(f"{path}: invalid setting name {key!r}.")
            if section == "Bindings":
                valid = isinstance(value, str) and re.fullmatch(r"[A-Za-z0-9+{}:\-]*", value)
            elif key in GAZE_FLAGS:
                valid = type(value) is bool
            else:
                valid = type(value) in (int, float) and math.isfinite(value)
            if not valid:
                raise ValueError(f"{path}: invalid value for {section}.{key}.")
    return sections


def ini_value(value):
    return str(int(value)) if isinstance(value, bool) else str(value)


def write_if_changed(path, content):
    data = content.encode("ascii")
    if not path.is_file() or path.read_bytes() != data:
        path.parent.mkdir(parents=True, exist_ok=True)
        path.write_bytes(data)


def generate_build_defaults(source, build):
    sections = load_defaults(source)
    ini = []
    header = ["// Generated from dcs-eyes-defaults.json.", "#pragma once", "",
              "namespace dcs_eyes::factory_defaults {"]
    for section, values in sections.items():
        ini.append(f"[{section}]")
        for key, value in values.items():
            ini.append(f"{key}={ini_value(value)}")
            if isinstance(value, str):
                header.append(f"inline constexpr char {key}[] = {json.dumps(value)};")
            elif isinstance(value, bool):
                header.append(f"inline constexpr bool {key} = {str(value).lower()};")
            else:
                header.append(f"inline constexpr float {key} = {float(value)!r}f;")
        ini.append("")
    header.extend(("} // namespace dcs_eyes::factory_defaults", ""))
    write_if_changed(build / "dcs-eyes.ini", "\n".join(ini))
    write_if_changed(build / "generated" / "dcs_eyes_defaults.hpp", "\n".join(header))


if __name__ == "__main__":
    generate_build_defaults(Path(sys.argv[1]), Path(sys.argv[2]))
