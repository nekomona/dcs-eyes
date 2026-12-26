"""Export the interactive controls of DCS World cockpits, with their position.

For every aircraft module of a DCS World installation this writes:
  <output>/<aircraft>/controls.json    the data for a program: every control with its position
  <output>/<aircraft>/controls.csv     one line per control, at its rest pose
  <output>/<aircraft>/poses.csv        one line per control and state: moving controls in every
                                       recorded state, with angles seen from the default eye point
  <output>/<aircraft>/connectors.csv   every named connector of the cockpit model
  <output>/summary.csv                 one line per aircraft

The controls come from the module's own cockpit scripts, executed unmodified by the game's Lua
interpreter (dump_elements.lua): name, hint, device, command numbers and animation arguments.
The positions come from the cockpit model file (edm_reader.py): each control's name is a
connector of the model. Try the module's Views.lua first, then local view scripts and a
registered CoreMods companion. F14 and L-39C are exported per registered aircraft type.
For verified seat and model layouts, an explicit main panel origin takes precedence.

Positions are in the frame of the cockpit model, in metres: x forward, y up, z to the right.
The eye points are given in the same frame, so the head offset to a control is the control
position minus the eye position; where the pilot's head really is while flying is known to the
game only (see FRAME and "poses" in controls.json). The values from the default eye point that
the table shows (from_default_eye) are a reference for the default head pose only.

A control on a moving part has a "poses" list with its position in every recorded state: at
the key frames of each draw argument that moves it, at the rest pose, and in steps in between
where the control travels far; for a control moved by several arguments, in all combinations
of those values. A control has at most 64 recorded states; where even the key frames are more,
each argument is varied alone, the others at rest. The position of such a control in a running
game follows from the live values of the arguments. "visible_when" gives, for the arguments
that show or hide a control, the value ranges in which it is shown.

Everything is offline: DCS does not have to run, and nothing of the installation is changed.
A module whose scripts or models are encrypted is skipped with an error line in summary.csv.

Usage:
  python export_cockpit.py [--dcs "<DCS World folder>"] [--aircraft NAME ...] [--out <folder>]
"""
import argparse
import csv
import itertools
import json
import math
import os
from pathlib import Path
import re
import subprocess
import sys
import time

from luaparser import ast, astnodes as lua

HERE = os.path.dirname(os.path.abspath(__file__))
sys.path.insert(0, HERE)
import edm_reader  # noqa: E402
from panel_origin import PANEL_SEATS, panel_origin  # noqa: E402

COMMON_COCKPIT_SCRIPTS = os.path.join("Scripts", "Aircrafts", "_Common", "Cockpit")
FRAME = {
    "units": "metres",
    "axes": {"x": "forward", "y": "up", "z": "right"},
    "origin": "the origin of the cockpit model; the eye points are given in the same frame",
    "pose": "the draw arguments at 0, or at the nearest key frame where 0 is outside their range",
}


def default_dcs_folder():
    if os.environ.get("DCS_ROOT"):
        return os.environ["DCS_ROOT"]
    for candidate in (r"C:\Program Files\Eagle Dynamics\DCS World",
                      r"C:\Program Files (x86)\Eagle Dynamics\DCS World"):
        if os.path.isdir(os.path.join(candidate, "Mods", "aircraft")):
            return candidate
    return None


def dcs_version(dcs):
    """The version of DCS.exe, as the file properties of Windows show it."""
    try:
        import ctypes
        from ctypes import wintypes

        version = ctypes.WinDLL("version", use_last_error=True)
        path = os.path.join(dcs, "bin", "DCS.exe")
        size = version.GetFileVersionInfoSizeW(path, None)
        if not size:
            return "unknown"
        data = ctypes.create_string_buffer(size)
        if not version.GetFileVersionInfoW(path, 0, size, data):
            return "unknown"
        pointer = ctypes.c_void_p()
        length = wintypes.UINT()
        if not version.VerQueryValueW(data, "\\", ctypes.byref(pointer), ctypes.byref(length)):
            return "unknown"
        parts = ctypes.cast(pointer, ctypes.POINTER(ctypes.c_uint32))
        # VS_FIXEDFILEINFO: major and minor in the first double word, build and revision in the second.
        return "%d.%d.%d.%d" % (parts[2] >> 16, parts[2] & 0xFFFF, parts[3] >> 16, parts[3] & 0xFFFF)
    except Exception:
        return "unknown"


def search(folder, file_name):
    """Files below `folder` with that name, whatever the case of the name is."""
    wanted = file_name.lower()
    found = []
    for root, _dirs, files in os.walk(folder):
        for name in files:
            if name.lower() == wanted:
                found.append(os.path.join(root, name))
    return sorted(found)


def with_separator(path):
    return path.rstrip("\\/") + os.sep


def read_unit_type(module):
    """The name of the aircraft type in the game, as the module's entry.lua registers it (it is
    the Name that LoGetSelfData() gives); None when it is not found."""
    path = os.path.join(module, "entry.lua")
    if not os.path.isfile(path):
        return None
    with open(path, encoding="utf-8", errors="replace") as file:
        text = file.read()
    quoted = r"(['\"])([^'\"]+)\1"
    match = re.search(r"\b(?:MAC_flyable|make_flyable)\s*\(\s*" + quoted, text)
    if match:
        return match.group(2)
    match = re.search(r"\b(?:MAC_flyable|make_flyable)\s*\(\s*([A-Za-z_]\w*)", text)
    if match:
        name = re.search(r"\b%s\s*=\s*%s" % (re.escape(match.group(1)), quoted), text)
        if name:
            return name.group(2)
    return None


# Reviewed branches of each module's mainpanel_init.lua. A module folder is not a
# usable aircraft alias when its variants have different geometry or switches.
VARIANT_MODELS = {
    "f14": {"F-14A-95-GR": "F14A_Early_Cockpit", "F-14A-135-GR-Early": "F14A_Early_Cockpit",
            "F-14A-135-GR": "F14A_Cockpit", "F-14B": "F14B_Cockpit"},
    "l-39c": {"L-39C": "Cockpit_L-39C", "L-39ZA": "Cockpit_L-39ZA"},
}


def _entry_calls(folder):
    """Read direct calls without running entry.lua. Keep boundaries between adjacent calls."""
    source = (folder / "entry.lua").read_text(encoding="utf-8-sig", errors="replace")
    for node in ast.parse(source).body.body:
        if isinstance(node, lua.Call) and isinstance(node.func, lua.Name):
            yield node.func.id, node.args
        else:
            yield None, ()


def _module_suffix(node):
    if (isinstance(node, lua.Concat) and isinstance(node.left, lua.Name) and
            node.left.id == "current_mod_path" and isinstance(node.right, lua.String)):
        return node.right.s.decode("utf-8", errors="replace")
    return None


def variant_units(module):
    """Return only flyable variants with a reviewed model and a matching view registration."""
    folder = Path(module)
    models = VARIANT_MODELS.get(folder.name.casefold())
    if not models:
        return ()
    flyable, views = set(), set()
    try:
        for call, args in _entry_calls(folder):
            if len(args) < 2 or not isinstance(args[0], lua.String):
                continue
            unit = args[0].s.decode("utf-8", errors="replace")
            if call == "make_flyable" and _module_suffix(args[1]) == "/Cockpit/":
                flyable.add(unit)
            if call == "make_view_settings" and isinstance(args[1], lua.Name) and args[1].id == "ViewSettings":
                views.add(unit)
    except (OSError, ast.SyntaxException, RecursionError) as error:
        raise ValueError(f"Cannot verify aircraft variants in {folder}: {error}") from error
    units = tuple(unit for unit in models if unit in flyable and unit in views)
    if not units:
        raise ValueError(f"No supported flyable variant registered in {folder}")
    return units


def _core_view(dcs, module):
    """Some flyable modules (CH-47F) register their cameras in the companion CoreMods plugin."""
    folder = Path(module).resolve()
    root = Path(dcs).resolve()
    if folder.parent != root / "Mods" / "aircraft":
        return None
    core = root / "CoreMods" / "aircraft" / folder.name
    if not core.is_dir() or core.resolve() != core:
        return None
    # Require a literal root view include immediately followed by its registration.
    view = None
    try:
        units = {args[0].s for call, args in _entry_calls(folder)
                 if call in ("make_flyable", "MAC_flyable") and args and isinstance(args[0], lua.String)}
        if len(units) != 1 or read_unit_type(str(folder)) != next(iter(units)).decode("utf-8", errors="replace"):
            return None
        for call, args in _entry_calls(core):
            if (view and call == "make_view_settings" and len(args) >= 2 and
                    isinstance(args[0], lua.String) and args[0].s in units and
                    isinstance(args[1], lua.Name) and args[1].id == "ViewSettings"):
                if view.is_file() and view.resolve() == view:
                    return view
            suffix = _module_suffix(args[0]) if call == "dofile" and len(args) == 1 else None
            view = core / suffix[1:] if suffix and suffix.casefold() == "/views.lua" else None
    except (OSError, ast.SyntaxException, RecursionError):
        return None
    return None


def _flag(text):
    """`relative` of a control: in the game's table it is false, true, or a number (a gain)."""
    if text in ("true", "false"):
        return text == "true"
    try:
        return float(text)
    except ValueError:
        return text


def _view_candidates(module):
    """Lazy: do not search or execute alternatives when the normal view works."""
    root = os.path.realpath(module)
    default = os.path.join(module, "Views.lua")

    def local(path):
        # Do not follow junctions or symlinks into other modules.
        return os.path.normcase(os.path.realpath(path)) == os.path.normcase(
            os.path.join(root, os.path.relpath(path, module)))

    if os.path.isfile(default) and local(default):
        yield default
    for folder, dirs, files in os.walk(module):
        dirs[:] = sorted(d for d in dirs if local(os.path.join(folder, d)))
        for name in sorted(files):
            # Match Views.lua, 03_Views.lua, Views-Pilot.lua, etc., not
            # SnapViews.lua, viewport scripts, entry.lua or arbitrary Lua files.
            if not re.search(r'(?:^|[._ -])views(?:[._ -].*)?\.lua$', name, re.I):
                continue
            path = os.path.join(folder, name)
            if os.path.normcase(path) != os.path.normcase(default) and local(path) and os.path.isfile(path):
                yield path


def _parse_seats(stdout):
    def vector(field, size):
        values = [float(v) for v in field.split()]
        if len(values) != size or not all(map(math.isfinite, values)):
            raise ValueError("invalid view vector: %r" % field)
        return values

    seats = []
    anchor = None
    seen = set()
    for line in stdout.decode("utf-8", "replace").splitlines():
        if line.startswith("#anchor\t"):
            anchor = vector(line.split("\t", 1)[1], 3)
            continue
        if not line.startswith("#view\t"):
            continue
        _, index, eye, point, x, y, z = line.split("\t")
        seat = int(index)
        if not 1 <= seat <= 2147483647 or seat in seen or len(seats) >= 64:
            raise ValueError("invalid or duplicate seat %s" % index)
        seen.add(seat)
        limits = {axis: vector(field, 2) if field.strip() else [-0.30, 0.30]
                  for axis, field in zip("xyz", (x, y, z))}
        if any(lo > hi for lo, hi in limits.values()):
            raise ValueError("reversed head limits")
        seats.append({"seat": seat, "eye_point": vector(eye, 3),
                      "cockpit_local_point": vector(point, 3), "head_limits": limits})
    if anchor is not None:
        _shared_frame(seats, anchor)
    return seats


def _shared_frame(seats, origin):
    """Keep the aircraft-space eye fixed while expressing all seats in one EDM frame."""
    for seat in seats:
        point = seat["cockpit_local_point"]
        if point != origin:
            seat["eye_point"] = [eye + (local - base) for eye, local, base in
                                 zip(seat["eye_point"], point, origin)]
            seat["cockpit_local_point"] = origin.copy()


def _find_views(module, run_lua, candidates=None):
    # Each probe has a fresh Lua state: a partially loaded script must not
    # supply globals to the next file. Never merge seats across variants.
    default = os.path.join(module, "Views.lua")
    failures, matches = [], []
    if candidates is None:
        candidates = _view_candidates(module)
    for path in candidates:
        run = run_lua(with_separator(module), path, "--views-only")
        try:
            seats = _parse_seats(run.stdout) if not run.returncode else []
            if not seats:
                raise ValueError(run.stderr.decode("utf-8", "replace").strip() or "no seats")
        except ValueError as error:
            failures.append("%s: %s" % (os.path.relpath(path, module), error))
            continue
        if path == default:
            return path, None
        matches.append((path, seats))
    if matches:
        if any(seats != matches[0][1] for _, seats in matches[1:]):
            names = ", ".join(os.path.relpath(p, module) for p, _ in matches)
            raise ValueError("Conflicting cockpit views: " + names)
        return matches[0][0], None
    return None, "; ".join(failures) or "no module-local Views.lua or alternate view file found"


def read_controls(dcs, module, variant=None):
    """Run the clickable data script of the module; None when the module has none."""
    scripts = search(module, "clickabledata.lua")
    if not scripts:
        return None
    script = scripts[0]
    if variant and (len(scripts) != 1 or Path(script) != Path(module) / "Cockpit" / "clickabledata.lua"):
        raise ValueError(f"Unexpected clickable script for {variant}")
    command = [os.path.join(dcs, "bin", "luae.exe"), os.path.join(HERE, "dump_elements.lua"),
               with_separator(os.path.dirname(script)), with_separator(os.path.join(dcs, COMMON_COCKPIT_SCRIPTS))]
    deadline = time.monotonic() + 45

    def run_lua(root, view, mode):
        args = [root, view, mode]
        if variant:
            args.append(variant)
        return subprocess.run(command + args, capture_output=True, cwd=dcs,
                              timeout=max(0, deadline - time.monotonic()),
                              creationflags=getattr(subprocess, "CREATE_NO_WINDOW", 0))

    view_root = module
    views, view_error = _find_views(module, run_lua)
    if not views and not variant:
        core = _core_view(dcs, module)
        if core:
            view_root = str(core.parent)
            views, view_error = _find_views(view_root, run_lua, [str(core)])
    # Run clickable data only once, with the chosen script's globals present.
    # Keep the standalone exporter's controls-only mode for modules without views.
    run = run_lua(with_separator(view_root), views or "", "--controls")
    if run.returncode != 0:
        raise RuntimeError("the clickable data script of the module failed in the game's Lua interpreter:\n%s"
                           % run.stderr.decode("utf-8", "replace").strip())
    controls = []
    seats = _parse_seats(run.stdout)
    if views and not seats:
        raise ValueError("View script failed during control export: %s: %s" %
                         (views, run.stderr.decode("utf-8", "replace").strip()))
    for line in run.stdout.decode("utf-8", "replace").splitlines():
        fields = line.split("\t")
        if fields[0] != "#view" and len(fields) >= 11:
            controls.append({
                "name": fields[0],
                "hint": fields[1],
                "device": int(fields[2]) if fields[2].isdigit() else fields[2],
                "commands": [int(v) for v in fields[3].split("|") if v],
                "args": [int(v) for v in fields[4].split("|") if v],
                "arg_values": fields[5].split("|") if fields[5] else [],
                "arg_limits": fields[6].split("|") if fields[6] else [],
                "classes": [int(v) for v in fields[7].split("|") if v],
                "updatable": fields[8] == "1",
                "use_obb": fields[9] == "1",
                "gain": fields[10],
                "relative": [_flag(value) for value in fields[11].split("|")] if len(fields) > 11 and fields[11] else [],
            })
    return {"script": script, "controls": controls, "seats": seats, "views": views, "view_error": view_error}


def read_model_file(module):
    """The cockpit model of the module: its scripts name it (shape_name = "..." or shape = "...");
    modules that name it nowhere (the Flaming Cliffs aircraft) have one model below Cockpit."""
    for script in sorted(search(module, "mainpanel_init.lua")) + sorted(search(module, "config.lua")):
        if os.sep + "Cockpit" + os.sep not in script:
            continue
        with open(script, encoding="utf-8", errors="replace") as file:
            for line in file:
                if line.lstrip().startswith("--"):
                    continue
                match = re.match(r'\s*(?:shape_name|shape)\s*=\s*"([^"]+)"', line)
                if match:
                    models = search(module, match.group(1) + ".edm")
                    if models:
                        return models[0]
    models = sorted(os.path.join(root, name)
                    for root, _dirs, files in os.walk(os.path.join(module, "Cockpit")) for name in files
                    if name.lower().endswith(".edm") and "perf" not in name.lower())
    return models[0] if len(models) == 1 else None


def from_default_eye(position, eye):
    """Where a point lies seen from the eye point of the default head pose: ahead, above and
    right in metres, the distance, and the angles (yaw positive to the right, pitch positive up)."""
    ahead, above, right = position[0] - eye[0], position[1] - eye[1], position[2] - eye[2]
    flat = math.hypot(ahead, right)
    return {
        "ahead": round(ahead, 4), "above": round(above, 4), "right": round(right, 4),
        "distance": round(math.sqrt(ahead * ahead + above * above + right * right), 4),
        "yaw_deg": round(math.degrees(math.atan2(right, ahead)), 1),
        "pitch_deg": round(math.degrees(math.atan2(above, flat)), 1),
    }


POSE_STEPS = (0.1, 0.25, 0.5)      # tried in turn between recorded values of an argument over
                                  # which the control travels far
MAX_POSES = 64


def rest_value(frames):
    """The value of a draw argument in the rest pose: 0, or the key frame nearest to it."""
    return min(max(0.0, frames[0]), frames[-1])


def pose_values(model, connector):
    """The draw argument values, in the order of animated_by_arguments, at which the position
    of a moving control is recorded. Each argument takes its key frames and its rest value;
    where the control travels more than a centimetre over an argument, steps in between as
    well, with the finest step that keeps all combinations within MAX_POSES. All combinations
    are recorded, so that a control moved by several arguments is covered in every combined
    state. Only when even the key frames are too many together, each argument is varied alone
    over its key frames, the others at rest."""
    arguments = sorted(set(connector.arguments))
    frames_of = [model.key_frames(connector.node, argument) or [0.0] for argument in arguments]
    rest = tuple(rest_value(frames) for frames in frames_of)
    travel = [math.dist(model.position(connector.node, {argument: frames[0]}),
                        model.position(connector.node, {argument: frames[-1]}))
              if frames[-1] > frames[0] else 0.0 for argument, frames in zip(arguments, frames_of)]

    def samples_at(step):
        samples = []
        for frames, far in zip(frames_of, travel):
            values = list(frames) + [rest_value(frames)]
            if step is not None and far > 0.01:
                count = max(1, math.ceil((frames[-1] - frames[0]) / step))
                values += [frames[0] + (frames[-1] - frames[0]) * index / count for index in range(count + 1)]
            samples.append(sorted({round(value, 4) for value in values}))
        return samples

    if math.prod(len(frames) for frames in frames_of) > MAX_POSES:
        # The key frames alone are too many together. The rest state comes first; the
        # dictionary drops it again where an argument repeats it.
        alone = (tuple(value if index == number else rest[index] for index in range(len(arguments)))
                 for number, frames in enumerate(frames_of) for value in frames)
        return list(dict.fromkeys([rest] + list(alone)))

    samples = samples_at(None)
    for step in POSE_STEPS:
        finer = samples_at(step)
        if math.prod(len(sample) for sample in finer) <= MAX_POSES:
            samples = finer
            break
    return list(itertools.product(*samples))


def poses(model, connector, eye):
    """Where the connector is for each recorded state: the values of the draw arguments that
    move it (in the order of animated_by_arguments) and its position there."""
    arguments = sorted(set(connector.arguments))
    result = []
    for values in pose_values(model, connector):
        position = model.position(connector.node, dict(zip(arguments, values)))
        pose = {"values": list(values), "position": [round(v, 4) for v in position]}
        if eye:
            pose["from_default_eye"] = from_default_eye(pose["position"], eye)
        result.append(pose)
    return result


def visible_when(ranges):
    """[{"argument": a, "from": low, "to": high}]: the control is shown while the draw argument
    lies between from and to; null means unbounded."""
    return [{"argument": argument, "from": low if math.isfinite(low) else None,
             "to": high if math.isfinite(high) else None} for argument, low, high in ranges]


def sweep(poses_list):
    """How far the control travels over its poses: the distance of the two farthest ones."""
    points = [pose["position"] for pose in poses_list]
    if len(points) < 2:
        return 0.0
    return round(max(math.dist(a, b) for a in points for b in points), 4)


def box_of(box):
    """The half size of the hit box; the scale 1.0 of a connector means that it has none."""
    return [round(v, 4) for v in box] if max(box) < 0.5 else None


def export_aircraft(dcs, module, name, variant=None):
    folder = module if os.path.isabs(module) else os.path.join(dcs, "Mods", "aircraft", module)
    units = variant_units(folder)
    if variant is not None and variant not in units:
        raise ValueError(f"Unsupported variant {variant} in {folder}")
    if units and variant is None:
        variant = units[0]
    result = {"format": "dcs-cockpit-controls/1", "aircraft": variant or name, "module_folder": folder,
              "unit_type": variant or read_unit_type(folder), "frame": FRAME}
    table = read_controls(dcs, folder, variant)
    result["seats"] = table["seats"] if table else []
    controls_script = table["script"] if table else None
    unit_type = result["unit_type"]
    panel_model, origin = panel_origin(folder, unit_type, controls_script, search)
    if variant:
        shape = VARIANT_MODELS[Path(folder).name.casefold()][variant]
        shapes = Path(folder).resolve() / "Shapes"
        models = [p for p in shapes.glob("*") if p.is_file() and p.resolve() == p and
                  p.name.casefold() == (shape + ".edm").casefold()] if shapes.resolve() == shapes else []
        if len(models) != 1:
            raise ValueError(f"Expected a unique {shape}.edm in {shapes}")
        model_file = str(models[0])
        # The F-14 and L-39 models contain both panels, relative to the front station.
        if result["seats"]:
            if [s["seat"] for s in result["seats"]] != [1, 2]:
                raise ValueError(f"Unexpected crew stations for {variant}")
            _shared_frame(result["seats"], result["seats"][0]["cockpit_local_point"])
    else:
        model_file = panel_model or read_model_file(folder)
    model = None
    if model_file:
        try:
            model = edm_reader.read_model(model_file)
        except edm_reader.EdmError as error:
            result["model_error"] = str(error)

    if model is not None and origin is not None:
        for seat in result["seats"]:
            if seat["seat"] in PANEL_SEATS[unit_type]:
                seat["cockpit_local_point"] = origin.copy()
    result["sources"] = {
        "controls": controls_script,
        "model": model_file,
        "views": table["views"] if table else None,
    }
    if table and table["view_error"]:
        result["view_error"] = table["view_error"]
    eye = result["seats"][0]["eye_point"] if result["seats"] else None

    connectors = {}
    for connector in (model.connectors if model else []):
        connectors.setdefault(connector.name.lower(), []).append(connector)

    controls = []
    for control in (table["controls"] if table else []):
        entry = dict(control)
        entry["in_model"] = False
        matches = connectors.get(control["name"].lower(), [])
        if matches:
            connector = matches[0]
            entry["in_model"] = True
            entry["position"] = [round(v, 4) for v in model.position(connector.node)]
            if eye:
                entry["from_default_eye"] = from_default_eye(entry["position"], eye)
            entry["hit_box_half_size"] = box_of(connector.box)
            entry["animated_by_arguments"] = sorted(set(connector.arguments))
            entry["hidden_by_arguments"] = sorted({argument for argument, _low, _high in connector.visibility})
            entry["visible_when"] = visible_when(connector.visibility)
            entry["on_animated_bone"] = any(model.nodes[index].kind == "model::ArgAnimatedBone"
                                            for index in connector.chain)
            entry["poses"] = poses(model, connector, eye) if connector.arguments else []
            entry["sweep_m"] = sweep(entry["poses"])
            entry["duplicate_connectors"] = len(matches) > 1
        controls.append(entry)
    result["controls"] = controls
    result["connectors"] = [
        {"name": connector.name, "position": [round(v, 4) for v in connector.position],
         "hit_box_half_size": box_of(connector.box),
         "animated_by_arguments": sorted(set(connector.arguments)),
         "hidden_by_arguments": sorted({argument for argument, _low, _high in connector.visibility}),
         "visible_when": visible_when(connector.visibility)}
        for connector in (model.connectors if model else [])
    ]
    return result


def write_csv(path, rows, columns):
    with open(path, "w", newline="", encoding="utf-8") as file:
        writer = csv.writer(file)
        writer.writerow(columns)
        for row in rows:
            writer.writerow([row.get(column, "") for column in columns])


CONTROL_COLUMNS = ["name", "hint", "device", "commands", "x", "y", "z", "hit_box_half_size",
                   "animated_by_arguments", "hidden_by_arguments", "sweep_m",
                   "default_eye_ahead", "default_eye_above", "default_eye_right", "default_eye_distance",
                   "default_eye_yaw_deg", "default_eye_pitch_deg",
                   "args", "arg_values", "arg_limits", "classes", "updatable", "use_obb"]
CONNECTOR_COLUMNS = ["name", "x", "y", "z", "hit_box_half_size", "animated_by_arguments", "hidden_by_arguments",
                     "visible_when"]
POSE_COLUMNS = ["name", "hint", "values", "x", "y", "z", "hit_box_half_size",
                "default_eye_ahead", "default_eye_above", "default_eye_right", "default_eye_distance",
                "default_eye_yaw_deg", "default_eye_pitch_deg"]
LISTS = ("commands", "args", "arg_values", "arg_limits", "classes", "animated_by_arguments",
         "hidden_by_arguments", "hit_box_half_size")


def flatten(entry):
    row = dict(entry)
    for key in LISTS:
        row[key] = " ".join(str(v) for v in entry[key]) if entry.get(key) else ""
    position = entry.get("position")
    row["x"], row["y"], row["z"] = position if position else ("", "", "")
    for key, value in entry.get("from_default_eye", {}).items():
        row["default_eye_" + key] = value
    ranges = entry.get("visible_when")
    row["visible_when"] = "; ".join("%d from %s to %s" % (item["argument"], item["from"], item["to"])
                                    for item in ranges) if ranges else ""
    return row


def pose_rows(controls):
    """One table line per control and recorded state: which arguments have which values there."""
    for control in controls:
        for pose in control.get("poses", []):
            yield flatten({
                "name": control["name"], "hint": control["hint"],
                "values": ";".join("%d=%g" % (argument, value) for argument, value in
                                   zip(control["animated_by_arguments"], pose["values"])),
                "position": pose["position"], "from_default_eye": pose.get("from_default_eye"),
                "hit_box_half_size": control["hit_box_half_size"],
            })


def main():
    parser = argparse.ArgumentParser(description="Export DCS cockpit controls with their position.")
    parser.add_argument("--dcs", default=default_dcs_folder(), help="the DCS World folder")
    parser.add_argument("--aircraft", nargs="*", help="module folders to export; default: all")
    parser.add_argument("--out", default=os.path.join(HERE, "out"), help="where the files go")
    args = parser.parse_args()
    if not args.dcs or not os.path.isdir(os.path.join(args.dcs, "Mods", "aircraft")):
        sys.exit("The DCS World folder was not found. Pass it with --dcs.")
    dcs = os.path.abspath(args.dcs)
    if not os.path.isfile(os.path.join(dcs, "bin", "luae.exe")):
        sys.exit("luae.exe is missing in the DCS installation; it runs the cockpit scripts.")

    modules = args.aircraft or sorted(
        name for name in os.listdir(os.path.join(dcs, "Mods", "aircraft"))
        if os.path.isdir(os.path.join(dcs, "Mods", "aircraft", name)))
    version = dcs_version(dcs)
    summary = []
    jobs = []
    for module in modules:
        try:
            variants = variant_units(Path(dcs) / "Mods" / "aircraft" / module)
            jobs.extend((module, variant) for variant in variants or (None,))
        except (OSError, ValueError) as error:
            print("%-12s FAILED: %s" % (module, error))
            summary.append({"aircraft": module, "error": str(error)})
    for folder, variant in jobs:
        module = variant or Path(folder).name
        try:
            result = export_aircraft(dcs, folder, module, variant)
        except Exception as error:  # one aircraft that cannot be read must not stop the others
            print("%-12s FAILED: %s" % (module, error))
            summary.append({"aircraft": module, "error": str(error)})
            continue
        result["dcs_version"] = version
        out = os.path.join(args.out, module)
        os.makedirs(out, exist_ok=True)
        controls = result["controls"]
        connectors = result["connectors"]
        write_csv(os.path.join(out, "controls.csv"), [flatten(c) for c in controls], CONTROL_COLUMNS)
        write_csv(os.path.join(out, "poses.csv"), pose_rows(controls), POSE_COLUMNS)
        write_csv(os.path.join(out, "connectors.csv"),
                  [flatten({"name": c["name"], "position": c["position"], "hit_box_half_size": c["hit_box_half_size"],
                            "animated_by_arguments": c["animated_by_arguments"],
                            "hidden_by_arguments": c["hidden_by_arguments"],
                            "visible_when": c["visible_when"]}) for c in connectors],
                  CONNECTOR_COLUMNS)
        with open(os.path.join(out, "controls.json"), "w", encoding="utf-8") as file:
            json.dump(result, file, indent=1, ensure_ascii=False)

        placed = sum(1 for c in controls if c["in_model"])
        moving = sum(1 for c in controls if c["in_model"] and c["animated_by_arguments"])
        if not result["sources"]["controls"] and not connectors:
            note = "   (no readable clickable data and no cockpit model found)"
        elif not result["sources"]["controls"]:
            note = "   (no readable clickable data: connectors of the model only)"
        elif not connectors:
            note = "   (no cockpit model: controls without position)"
        else:
            note = ""
        print("%-12s %4d controls, %4d with position, %3d of them on moving parts, %4d connectors, "
              "eye point %s%s" % (module, len(controls), placed, moving, len(connectors),
                                  result["seats"][0]["eye_point"] if result["seats"] else "unknown", note))
        summary.append({
            "aircraft": module, "unit_type": result["unit_type"] or "", "controls": len(controls),
            "with_position": placed, "on_moving_parts": moving, "connectors": len(connectors),
            "eye_point": result["seats"][0]["eye_point"] if result["seats"] else "",
            "controls_script": result["sources"]["controls"], "model": result["sources"]["model"],
            "model_error": result.get("model_error", ""),
        })
    os.makedirs(args.out, exist_ok=True)
    columns = ["aircraft", "unit_type", "controls", "with_position", "on_moving_parts", "connectors",
               "eye_point", "controls_script", "model", "model_error", "error"]
    write_csv(os.path.join(args.out, "summary.csv"), summary, columns)
    print("Written to", os.path.abspath(args.out))


if __name__ == "__main__":
    main()
