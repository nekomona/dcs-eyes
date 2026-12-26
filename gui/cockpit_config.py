"""Manage the cockpit position files shared by the GUI and OpenXR layer."""

from dataclasses import dataclass
from datetime import datetime
import hashlib
import json
import math
import os
from pathlib import Path
import re
import subprocess
import sys
import tempfile


SOURCE = Path(__file__).resolve().parent
for exporter_directory in (SOURCE / "cockpit_exporter", SOURCE.parent / "cockpit-positions" / "tools"):
    if exporter_directory.is_dir():
        sys.path.insert(0, str(exporter_directory))
        break
import export_cockpit


DEFAULTS = "cockpits-defaults"
CUSTOM = "cockpits"
EXPORT_LOG = "dcs-eyes-cockpit-export.log"
MAX_SIZE = 32 * 1024 * 1024


def identifier(value):
    return (isinstance(value, str) and 0 < len(value.encode("utf-8")) <= 128 and
            all(ord(character) >= 32 and ord(character) != 127 for character in value))


def number(value, limit=sys.float_info.max):
    return type(value) in (int, float) and -limit <= value <= limit


def vector(value, count):
    return isinstance(value, list) and len(value) == count and all(number(item) for item in value)


def draw_argument(value):
    return type(value) is int and 0 <= value <= 2147483647


def float_key(value):
    import struct
    if not number(value, 3.4028234663852886e38):
        raise ValueError("Invalid draw argument value")
    return struct.unpack("f", struct.pack("f", value))[0]


def validate(data):
    if not isinstance(data, dict) or data.get("format") != "dcs-cockpit-controls/1":
        raise ValueError("Expected a dcs-cockpit-controls/1 JSON file")
    frame = data.get("frame")
    if not isinstance(frame, dict) or frame.get("units") != "metres" or frame.get("axes") != export_cockpit.FRAME["axes"]:
        raise ValueError("Expected positions in metres, with X forward, Y up and Z right")
    module, unit = data.get("aircraft"), data.get("unit_type")
    if not identifier(module) or not identifier(module if unit is None else unit):
        raise ValueError("Invalid aircraft name or unit type")

    seats = data.get("seats")
    if not isinstance(seats, list) or not 1 <= len(seats) <= 64:
        raise ValueError("No usable cockpit seats")
    seen = set()
    for seat in seats:
        index = seat.get("seat")
        if (type(index) is not int or not 1 <= index <= 2147483647 or index in seen or
                not vector(seat.get("eye_point"), 3) or not vector(seat.get("cockpit_local_point"), 3)):
            raise ValueError("Invalid cockpit seat or eye point")
        seen.add(index)
        for axis in "xyz":
            limits = seat.get("head_limits", {}).get(axis)
            if not vector(limits, 2) or limits[0] > limits[1]:
                raise ValueError(f"Invalid head limit for seat {index}")

    controls = data.get("controls")
    if not isinstance(controls, list) or len(controls) > 4096:
        raise ValueError("Invalid cockpit control list")
    arguments = set()
    placed = 0
    for control in controls:
        commands = control.get("commands")
        if not control.get("in_model", True) or control.get("position") is None or not isinstance(commands, list) or not commands:
            continue
        name = control.get("name")
        hint = control.get("hint") or ""
        sweep = control.get("sweep_m")
        if (not identifier(name) or not isinstance(hint, str) or len(hint.encode("utf-8")) > 2048 or
                not vector(control["position"], 3) or (sweep is not None and (not number(sweep) or sweep < 0))):
            raise ValueError(f"Invalid cockpit point {name!r}")
        ids = control.get("animated_by_arguments") or []
        poses = control.get("poses") or []
        if (not isinstance(ids, list) or len(ids) > 20 or not all(draw_argument(item) for item in ids) or
                len(set(ids)) != len(ids) or not isinstance(poses, list) or len(poses) > 1024 or (ids and not poses)):
            raise ValueError(f"Invalid motion table for {name}")
        keys = set()
        for pose in poses:
            values = pose.get("values")
            if not vector(values, len(ids)) or not vector(pose.get("position"), 3):
                raise ValueError(f"Invalid recorded pose for {name}")
            key = tuple(map(float_key, values))
            if key in keys:
                raise ValueError(f"Duplicate recorded pose for {name}")
            keys.add(key)
        arguments.update(ids)
        visibility = control.get("visible_when") or []
        if not isinstance(visibility, list) or len(visibility) > 1024:
            raise ValueError(f"Invalid visibility table for {name}")
        for bound in visibility:
            if not draw_argument(bound.get("argument")):
                raise ValueError(f"Invalid visibility argument for {name}")
            low = -math.inf if bound.get("from") is None else float_key(bound["from"])
            high = math.inf if bound.get("to") is None else float_key(bound["to"])
            if low > high:
                raise ValueError(f"Reversed visibility bounds for {name}")
            arguments.add(bound["argument"])
        placed += 1
    if not placed or len(arguments) > 1024:
        raise ValueError("No usable cockpit controls or too many draw arguments")
    return module, unit or module, placed


def load(path):
    if path.stat().st_size > MAX_SIZE:
        raise ValueError("Cockpit file exceeds 32 MiB")
    def unique_fields(pairs):
        fields = dict(pairs)
        if len(fields) != len(pairs):
            raise ValueError("Duplicate fields in cockpit JSON")
        return fields

    try:
        data = json.loads(path.read_text(encoding="utf-8-sig"), object_pairs_hook=unique_fields)
        validate(data)
    except (AttributeError, TypeError, UnicodeError, RecursionError) as error:
        raise ValueError(f"Invalid cockpit file: {error}") from error
    return data


@dataclass(frozen=True)
class CockpitFile:
    path: Path
    module: str
    unit_type: str
    controls: int
    custom: bool


def list_cockpits(directory):
    entries = {}
    for folder, custom in ((DEFAULTS, False), (CUSTOM, True)):
        for path in sorted((directory / folder).glob("*.json"), reverse=True):
            try:
                module, unit, count = validate(load(path))
            except (OSError, ValueError):
                continue
            entries[unit.casefold()] = CockpitFile(path, module, unit, count, custom)
    return sorted(entries.values(), key=lambda entry: entry.unit_type.casefold())


def custom_path(directory, unit):
    key = unit.casefold().encode("utf-8")
    slug = re.sub(r"[^a-z0-9]+", "-", unit.casefold()).strip("-")[:50]
    return directory / CUSTOM / f"plane-{slug}-{hashlib.sha256(key).hexdigest()[:16]}.json"


def save(data, path, replace=True):
    validate(data)
    content = (json.dumps(data, ensure_ascii=False, indent=1, allow_nan=False) + "\n").encode("utf-8")
    if len(content) > MAX_SIZE:
        raise ValueError("Cockpit file exceeds 32 MiB")
    path.parent.mkdir(parents=True, exist_ok=True)
    staged = None
    try:
        with tempfile.NamedTemporaryFile(dir=path.parent, suffix=".tmp", delete=False) as output:
            staged = Path(output.name)
            output.write(content)
            output.flush()
            os.fsync(output.fileno())
        if replace:
            staged.replace(path)
        else:
            # Atomically publish the automatic result only if an import or another export has not won.
            try:
                if os.name == "nt":
                    staged.rename(path)
                else:
                    os.link(staged, path)
            except FileExistsError:
                return False
        return True
    finally:
        if staged is not None:
            staged.unlink(missing_ok=True)


def installed_path(directory, unit):
    for entry in list_cockpits(directory):
        if entry.custom and entry.unit_type.casefold() == unit.casefold():
            return entry.path
    return custom_path(directory, unit)


def aircraft_folders(dcs, profiles=()):
    roots = [source / "Mods" / "aircraft" for source in (*profiles, dcs)]
    roots.append(dcs / "CoreMods" / "aircraft")
    return [folder for root in roots for folder in sorted(root.glob("*")) if folder.is_dir()]


def export(dcs, module, variant=None):
    if not (dcs / "bin" / "luae.exe").is_file():
        raise ValueError("Select a DCS World folder that contains bin\\luae.exe")
    if not module.is_dir():
        raise ValueError("Select an installed aircraft module folder")
    try:
        result = export_cockpit.export_aircraft(str(dcs), str(module.resolve()), module.name, variant)
        result["dcs_version"] = export_cockpit.dcs_version(str(dcs))
        if result.get("model_error"):
            raise ValueError(f"The cockpit model could not be read. {result['model_error']}")
        if not result["sources"]["controls"]:
            raise ValueError("The module does not expose a readable clickable control table")
        if not result["sources"]["model"]:
            raise ValueError("A unique cockpit EDM model could not be identified")
        if result.get("view_error"):
            raise ValueError(f"No usable cockpit seats: {result['view_error']}")
        validate(result)
    except (AttributeError, TypeError, subprocess.TimeoutExpired) as error:
        raise ValueError(f"Could not export controls: {error}") from error
    return result


def scan_log(directory, message):
    try:
        directory.mkdir(parents=True, exist_ok=True)
        with (directory / EXPORT_LOG).open("a", encoding="utf-8") as output:
            output.write(f"{datetime.now().isoformat(timespec='seconds')} {' '.join(message.split())}\n")
    except OSError:
        pass


def scan_cockpits(directory, dcs, profile):
    scan_log(directory, "Startup cockpit scan started.")
    try:
        if not (dcs / "bin" / "luae.exe").is_file():
            raise ValueError("The DCS installation has no bin\\luae.exe")
        profiles = [profile] if profile else []
        try:
            inventory = directory / "dcs-eyes-hook-profiles.txt"
            profiles.extend(Path(line) for line in inventory.read_text(encoding="utf-8-sig").splitlines()
                            if Path(line).is_absolute())
        except FileNotFoundError:
            pass
        except (OSError, UnicodeError) as error:
            scan_log(directory, f"Could not read Saved Games profile inventory. {error}")
        installed = list_cockpits(directory)
        known_units = {item.unit_type.casefold() for item in installed}
        known = known_units | {item.module.casefold() for item in installed}
        added = skipped = failed = 0
        visited = set()
        for module in aircraft_folders(dcs, profiles):
            try:
                path = module.resolve()
                if path in visited:
                    continue
                visited.add(path)
                family = module.name.casefold() in export_cockpit.VARIANT_MODELS
                if not family and module.name.casefold() in known:
                    skipped += 1
                    continue
                if not export_cockpit.search(str(path), "clickabledata.lua"):
                    skipped += 1
                    continue
                variants = export_cockpit.variant_units(path)
                units = variants or (export_cockpit.read_unit_type(str(path)) or module.name,)
            except Exception as error:
                failed += 1
                scan_log(directory, f"{module.name!r} could not be exported. {error}")
                continue
            for unit in units:
                if unit.casefold() in (known_units if variants else known):
                    skipped += 1
                    continue
                try:
                    data = export(dcs, module, unit if variants else None)
                    _, unit, count = validate(data)
                    target = custom_path(directory, unit)
                    if save(data, target, replace=False):
                        added += 1
                        scan_log(directory, f"{unit!r} added {count} controls.")
                    else:
                        load(target)
                        skipped += 1
                    known_units.add(unit.casefold())
                    known.update((unit.casefold(), module.name.casefold()))
                except Exception as error:
                    failed += 1
                    scan_log(directory, f"{unit!r} could not be exported. {error}")
        scan_log(directory, f"Startup cockpit scan finished. Added {added}, skipped {skipped}, failed {failed}.")
        return 0
    except Exception as error:
        scan_log(directory, f"Startup cockpit scan stopped. {error}")
        return 1
