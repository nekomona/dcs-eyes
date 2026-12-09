"""Compile the interactive points from the offline DCS cockpit exports."""

import argparse
import json
import math
from pathlib import Path


MODULES = ("FA-18C", "JF-17", "TF-51D")


def number(value):
    if not math.isfinite(value):
        raise ValueError(f"non-finite cockpit data: {value}")
    return repr(float(value))


def vector(values):
    x, y, z = values
    return "{" + ", ".join(map(number, (x, y, z))) + "}"


def span(name, offset, count):
    if not count:
        return "{}"
    return f"std::span{{{name}}}.subspan({offset}, {count})"


def array(lines, kind, name, rows):
    if rows:
        lines.extend((f"constexpr {kind} {name}[] = {{", *[f"    {row}," for row in rows], "};", ""))


def emit_aircraft(lines, data, module):
    if data.get("format") != "dcs-cockpit-controls/1" or data["aircraft"] != module:
        raise ValueError(f"unexpected cockpit format or module in {module}")
    frame = data["frame"]
    if frame["units"] != "metres" or frame["axes"] != {"x": "forward", "y": "up", "z": "right"}:
        raise ValueError(f"unexpected cockpit coordinate frame in {module}")

    symbol = module.lower().replace("-", "_")
    seats = []
    for seat in data["seats"]:
        limits = [seat["head_limits"][axis] for axis in "xyz"]
        fields = (str(seat["seat"] - 1), vector(seat["eye_point"]), vector(seat["cockpit_local_point"]),
                  vector([pair[0] for pair in limits]), vector([pair[1] for pair in limits]))
        seats.append("{" + ", ".join(fields) + "}")

    values, axes, poses, visibility, controls = [], [], [], [], []
    arguments = set()
    for control in data["controls"]:
        if not control.get("in_model") or control.get("position") is None or not control.get("commands"):
            continue
        ids = control["animated_by_arguments"]
        states = control["poses"]
        axis_start, pose_start, visibility_start = len(axes), len(poses), len(visibility)
        for index, argument in enumerate(ids):
            samples = sorted({pose["values"][index] for pose in states})
            if not samples or argument in ids[:index]:
                raise ValueError(f"invalid motion argument {argument} for {module}/{control['name']}")
            axes.append(f"{{{argument}, {span(symbol + '_values', len(values), len(samples))}}}")
            values.extend(samples)
        arguments.update(ids)

        seen = set()
        for pose in states:
            keys = tuple(pose["values"])
            if len(keys) != len(ids) or keys in seen:
                raise ValueError(f"invalid or duplicate pose for {module}/{control['name']}")
            seen.add(keys)
            poses.append(f"{{{span(symbol + '_values', len(values), len(keys))}, {vector(pose['position'])}}}")
            values.extend(keys)

        ranges = control["visible_when"]
        visibility_ids = [bound["argument"] for bound in ranges]
        if sorted(visibility_ids) != sorted(control["hidden_by_arguments"]):
            raise ValueError(f"invalid visibility ranges for {module}/{control['name']}")
        for bound in ranges:
            low = number(bound["from"]) + "f" if bound["from"] is not None else "-infinity"
            high = number(bound["to"]) + "f" if bound["to"] is not None else "infinity"
            visibility.append(f"{{{bound['argument']}, {low}, {high}}}")
        arguments.update(visibility_ids)

        fields = (json.dumps(control["name"]), json.dumps(control["hint"]), vector(control["position"]),
                  number(control["sweep_m"]), span(symbol + "_axes", axis_start, len(ids)),
                  span(symbol + "_poses", pose_start, len(states)),
                  span(symbol + "_visibility", visibility_start, len(ranges)))
        controls.append("{" + ", ".join(fields) + "}")

    if not seats or not controls:
        raise ValueError(f"missing seats or interactive cockpit points in {module}")
    array(lines, "Seat", symbol + "_seats", seats)
    value_rows = [", ".join(number(value) + "f" for value in values[index:index + 12])
                  for index in range(0, len(values), 12)]
    array(lines, "float", symbol + "_values", value_rows)
    array(lines, "MotionAxis", symbol + "_axes", axes)
    array(lines, "MotionPose", symbol + "_poses", poses)
    array(lines, "Visibility", symbol + "_visibility", visibility)
    array(lines, "Control", symbol + "_controls", controls)
    sorted_arguments = sorted(arguments)
    argument_rows = [", ".join(map(str, sorted_arguments[index:index + 12]))
                     for index in range(0, len(sorted_arguments), 12)]
    array(lines, "int", symbol + "_arguments", argument_rows)
    return (f"{{{json.dumps(module)}, {json.dumps(data['unit_type'])}, "
            f"{symbol}_seats, {symbol}_controls, {symbol + '_arguments' if arguments else '{}'}}}")


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--data", type=Path, required=True)
    parser.add_argument("--output", type=Path, required=True)
    options = parser.parse_args()

    lines = ["// Generated by tools/generate_cockpit_points.py. Do not edit.", ""]
    aircraft = []
    for module in MODULES:
        path = options.data / module / "controls.json"
        aircraft.append(emit_aircraft(lines, json.loads(path.read_text(encoding="utf-8")), module))
    array(lines, "Aircraft", "aircraft_models", aircraft)
    options.output.parent.mkdir(parents=True, exist_ok=True)
    with options.output.open("w", encoding="utf-8", newline="\n") as output:
        output.write("\n".join(lines))


if __name__ == "__main__":
    main()
