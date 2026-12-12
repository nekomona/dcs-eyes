# DCS cockpit control positions: notes for the DCS Eyes developer

## Summary

This package gives the 3D position of every clickable cockpit control of five DCS World aircraft, in aircraft-fixed coordinates. The data was generated offline from the game files; nothing was read from a running game.

This is the second version of the package. It adds the F-16C and corrects where moving parts are placed (section 5). A control that does not move is where it was. Of the controls on moving parts, 31 F/A-18C, 2 JF-17 and 11 TF-51D controls are elsewhere by more than a millimetre, 14, 1 and 6 of them by more than a centimetre, and their recorded states moved with them.

Controls that change position with their state, such as the landing gear handle or the buttons in the stick grip, are recorded in every state: the data has a position for each recorded combination of the values that move them.

The positions cannot be compared with the gaze angles of DCS Eyes as they are. DCS Eyes measures gaze relative to the headset at that moment; the positions are fixed to the aircraft. The program has to compute the offset from the live head pose to each control itself. Section 3 describes that computation and the one input it needs from the game.

Sections 1, 2 and 4 describe the data, including the moving controls. Section 5 lists what is verified and what is not.

## 1. The data

Per aircraft, in a folder named after the DCS module:

| File | Content |
| --- | --- |
| `controls.json` | the complete data; the format is described below |
| `controls.csv` | the same as a table, one line per control at its rest pose |
| `poses.csv` | one line per control and recorded state: the moving controls in every recorded state, with the angles seen from the default eye point. The column `values` holds the argument values of the state, as `argument=value` joined with `;` |
| `connectors.csv` | every named point of the cockpit model, including those that are not controls |

`summary.csv` lists the aircraft.

| Module | Type name in the game | Controls with position | Of them on moving parts | Recorded states | Default eye point (m) |
| --- | --- | --- | --- | --- | --- |
| FA-18C | `FA-18C_hornet` | 285 | 218 | 1487 | (0.05, 0.10, 0) |
| F-16C | `F-16C_50` | 288 | 110 | 1020 | (0.05, 0.10, 0) |
| JF-17 | `JF-17` | 293 | 288 | 1155 | (0.06, 0.12, 0) |
| TF-51D | `TF-51D` | 174 | 40 | 412 | (0.025, 0.10, 0) |
| Su-25T | `Su-25T` | 0 | 0 | 0 | not available |

The Su-25T is an older type whose control list is inside the game program; only the named points of its cockpit model could be read.

The type name is the name the module registers in the game. It is expected to be the `Name` that `LoGetSelfData()` returns; that was not checked in a running game.

### `controls.json`

Top level:

- `format`: `dcs-cockpit-controls/1`
- `aircraft`, `unit_type`, `dcs_version`
- `frame`: units, axes, origin and pose of the positions (section 2)
- `seats`: one entry per cockpit place: `seat` (counted from 1, as in the module's `Views.lua`), `eye_point`, `cockpit_local_point`, and `head_limits` (minimum and maximum head offset in x, y, z)
- `controls`: the list below
- `connectors`: `name`, `position`, `hit_box_half_size`, `animated_by_arguments`, `hidden_by_arguments`, `visible_when`
- `sources`: the game files the data was read from

One control:

- `name`: the key of the control in the game's cockpit scripts and the name of its point in the cockpit model, for example `pnt_49`
- `hint`: the game's tooltip text
- `device`, `commands`: the cockpit device and the command number the control sends. A control with several ways of being operated has several commands, in the order of `classes`.
- `position`: `[x, y, z]` in metres, in the frame of section 2
- `hit_box_half_size`: `[hx, hy, hz]`, half the size of the clickable box around the position, along the model axes. `null` when the point has no box.
- `animated_by_arguments`: the draw arguments (the game's animation numbers) that move the control. Empty for a control that does not move.
- `poses`: the recorded states of a moving control. Each has `values`, the value of every argument of `animated_by_arguments` in that order; the `position` there; and `from_default_eye` for that position. The recorded values of an argument are its key frames (the values the cockpit model defines for it), the value it has in the rest pose, and, where the control travels more than a centimetre over that argument, steps in between. All combinations of the recorded values are listed, so a lever has a state for each position along its travel, and a control moved by two arguments has states for the combined positions.
- `sweep_m`: how far the control travels over its recorded states
- `hidden_by_arguments`: draw arguments that show or hide the control
- `visible_when`: for those arguments, the range of values (`from`, `to`; `null` means unbounded) in which the control is shown
- `on_animated_bone`: `true` when the control hangs on a skeleton bone. Two JF-17 controls have this flag; their position may be off.
- `args`, `arg_values`, `arg_limits`, `classes`, `updatable`, `use_obb`, `gain`, `relative`: the game's control table, unchanged. `arg_values` are the values set by operating the control, not its current state.
- `from_default_eye`: reference only: ahead, above, right, distance, yaw and pitch seen from the default eye point with the head at its default pose (section 3)

Example, F/A-18C landing gear handle, shortened. It is moved by two draw arguments, 226 (the handle) and 228 (the emergency extension), and has 30 recorded states: five values of 226 combined with six of 228. Three are shown, with only the angles of `from_default_eye`. The first state is the rest pose, and its position is the `position` of the control.

```json
{
  "name": "pnt_226",
  "hint": "Landing Gear Control Handle, (RMB)UP/(LMB)DOWN/(MW)EMERGENCY DOWN",
  "device": 5, "commands": [3001, 3001, 3002],
  "position": [0.6062, -0.5627, -0.3357],
  "hit_box_half_size": [0.0079, 0.0156, 0.0161],
  "animated_by_arguments": [226, 228],
  "poses": [
    {"values": [0.0, 0.0], "position": [0.6062, -0.5627, -0.3357],
     "from_default_eye": {"yaw_deg": -31.1, "pitch_deg": -45.6}},
    {"values": [1.0, 0.0], "position": [0.6319, -0.5296, -0.3356],
     "from_default_eye": {"yaw_deg": -30.0, "pitch_deg": -43.1}},
    {"values": [1.0, 1.0], "position": [0.6212, -0.5101, -0.3289],
     "from_default_eye": {"yaw_deg": -29.9, "pitch_deg": -42.8}}
  ],
  "sweep_m": 0.0597
}
```

## 2. Coordinates

The export frame:

- Right-handed, metres.
- x forward, y up, z to the right.
- Origin: the origin of the cockpit model.
- The eye points are given in the same frame, so the offset from the default eye position to a control is the control position minus the eye point.
- `position` is the origin of the control's point in the model: the centre of its clickable box. It is the rest pose: the draw arguments at 0, or at the nearest key frame where 0 is outside their range.

The frame of DCS Eyes, as far as I could read it from the package (README, GUI, hook, text in the DLL, and the calibration records in the log):

- In the cockpit, gaze is measured relative to the headset, in the OpenXR VIEW reference space.
- Angles are in degrees; yaw is positive to the right, pitch is positive up.
- OpenXR axes: x right, y up, −z forward.
- The cursor is placed linearly in the angle: window centre + offset + scale × 0.5 × angle / field of view. The factor 0.5 is the cockpit gain; your calibration record shows exactly 0.090 of the window width for 17.19° of yaw, which is 1.1 × 0.5 × 17.19 / 105.

Both frames are right-handed and use the same angle convention. They coincide when the head is at its default pose, looking along the aircraft's x axis. Then OpenXR x (right) is the cockpit's z, OpenXR y (up) is the cockpit's y, and OpenXR z (backward) is the cockpit's −x.

## 3. The problem: the positions are aircraft-fixed, the gaze is head-relative

DCS turns its camera with the head, and the cursor hits whatever is in the direction of the cursor seen from that camera. A control therefore has a different head-relative direction every time the head moves.

F/A-18C Master Arm switch (`pnt_49`):

| Head | Yaw | Pitch |
| --- | --- | --- |
| Default pose | −25.7° | −34.4° |
| Turned 20° to the right | −45.7° | −34.4° |
| Moved 10 cm to the right | −32.8° | −32.5° |

So `from_default_eye` in the data is a reference for one pose only. For attaching, DCS Eyes needs, for every frame, the live pose of the head in the cockpit frame:

- `H`: the camera position in the cockpit frame, in metres.
- `R`: the camera orientation, as three axis vectors in the cockpit frame: right (OpenXR x), up (OpenXR y), backward (OpenXR z).

With those, a control at `P` is seen at:

```
d      = P − H                          metres
right  = d · right_axis                 the components of d along the camera axes
up     = d · up_axis
back   = d · backward_axis
forward = −back

yaw   = atan2(right, forward)           degrees
pitch = atan2(up, hypot(right, back))
```

`right`, `up` and `back` are the components of the control's direction in the OpenXR axes, so they can be used directly against the gaze. Use the pitch definition of DCS Eyes for the last line; I could not read it from the DLL. Between the two common definitions the difference stays within 0.5° inside about 15° of the centre, but reaches 3° for a control 30° to the side and 20° down.

### Where `H` and `R` come from

Only the game knows where the head is relative to the aircraft. The layer cannot derive it: the orientation of the aircraft in the OpenXR LOCAL space is not visible to the layer.

The DCS hook of DCS Eyes already loads the DLL inside the game, and hooks can call the export functions (other hook scripts in common use, such as OpenKneeboard's, call `LoGetSelfData` and similar functions). The reference `Scripts\Export.lua` of the game documents:

- `LoGetCameraPosition()`: the world pose of the view camera, with a position `p` and three orientation vectors `x`, `y`, `z`.
- `LoGetSelfData()`: `Name`, `Position`, `Heading`, `Pitch`, `Bank` of the own aircraft, angles in radians.
- `LoGetPlayerSeat()`: the active seat for multi-crew aircraft, counted from 0. The `seat` numbers in the data are counted from 1.

The route I propose: in the hook, express the camera in the aircraft frame using the aircraft attitude, subtract `cockpit_local_point`, and pass `H` and `R` to the layer with the aircraft type name. Passing the raw camera and ownship data to the layer and doing the arithmetic there works just as well.

I could not run DCS, so the following conventions are assumptions and have to be confirmed once in a running game:

1. `Position` of the own aircraft is the origin of the aircraft model, and the cockpit model axes are parallel to the aircraft model axes.
2. The default camera sits at `cockpit_local_point + eye_point` in the aircraft model frame. This is how the community modding documentation describes `Views.lua`.
3. The game's world coordinates are x north, y up, z east, with the heading clockwise from north.
4. The order and sign of `Pitch` and `Bank`, and what the three orientation vectors of `LoGetCameraPosition()` mean.

A check that confirms or refutes assumptions 1 to 3 together: park the aircraft level, hold the head still in the middle of its range, and compare the distance between `LoGetCameraPosition().p` and `LoGetSelfData().Position` with the length of `cockpit_local_point + eye_point`.

| Aircraft | `cockpit_local_point + eye_point` (m) | Length (m) |
| --- | --- | --- |
| FA-18C | (3.583, 1.256, 0) | 3.80 |
| F-16C | (3.309, 0.896, 0) | 3.43 |
| JF-17 | (4.68, 0.79, 0) | 4.75 |
| TF-51D | (−1.475, 0.718, 0) | 1.64 |

If the distance matches to a few centimetres, the direction of the same difference shows the aircraft's forward and up axes in world coordinates and settles the heading convention. Turning the head by a known angle then shows which camera vector points forward and which way is up.

## 4. Using the positions

- **Choosing a control:** take the control whose direction from `H` is angularly closest to the gaze, within a threshold. A bound for the threshold is the angular size of the hit box, `atan(largest half size / distance)`. Half sizes are small: the median of the largest half size is 0.6 to 1.0 cm, so most boxes cover about 0.4° to 0.7° at 0.8 m.
- **Placing the cursor:** feed the control's yaw and pitch through the same cockpit mapping the program uses for gaze. The cursor then lands where a gaze in that direction lands, which is where the game's own ray hits the control.
- **Seats:** only the first seat has a known eye point in the reference values. In a multi-crew aircraft, use `seats[LoGetPlayerSeat()]`.

### Moving parts

218 of the 285 F/A-18C controls, 110 of the 288 F-16C controls, 288 of the 293 JF-17 controls and 40 of the 174 TF-51D controls move with draw arguments. Most of them barely move: 164, 51, 253 and 12 of them stay within a centimetre over their recorded states, which `sweep_m` gives. Toggle switches and knobs are among them because their click point sits at the pivot of the part. The rest pose is enough for these.

54, 59, 35 and 28 controls travel further: handles and levers, switch covers, the stick grip and its buttons, the mirrors and other parts that move with the canopy. For those, find the position for the current state like this:

1. Read the live value of each argument in `animated_by_arguments`. Where to read cockpit draw arguments from a script was not verified; `LoGetAircraftDrawArgumentValue()` is documented for the own aircraft only.
2. In `poses`, take the states that bracket those values and interpolate the positions linearly between them. Without live values, accept the control when the gaze is near any of its recorded states.

The table shows how close the recorded states are, for the controls that travel more than a centimetre. The interpolation error is the difference between the interpolated position at the mid point between two neighbouring states and the position the cockpit model gives there.

| | F/A-18C | F-16C | JF-17 | TF-51D |
| --- | --- | --- | --- | --- |
| Distance between neighbouring states: median | 3.6 mm | 1.1 mm | 6.7 mm | 7.9 mm |
| Distance between neighbouring states: 90 % within | 5.2 cm | 1.2 cm | 8.9 cm | 2.9 cm |
| Distance between neighbouring states: largest | 80 cm | 3 cm | 29 cm | 15 cm |
| Interpolation error at the mid point: median | 0.05 mm | 0.04 mm | 0.06 mm | 0.10 mm |
| Interpolation error at the mid point: 90 % within | 0.9 mm | 0.1 mm | 1.6 mm | 0.5 mm |
| Interpolation error at the mid point: largest | 3.6 cm | 0.2 cm | 4.2 cm | 2.3 cm |

The large distances belong to the mirrors, which swing with the canopy, and to turning cranks. The TF-51D mirror passes within 13 cm of the default eye point on its way; every other recorded state of every control is at least 38 cm from it.

A control moved by several arguments has states for all combinations of their recorded values. 15 F/A-18C, 2 F-16C, 24 JF-17 and 12 TF-51D controls are moved by two or more arguments. For example, the weapon release button in the F/A-18C stick grip (`pnt_475`) has 50 states: five stick pitch positions by five stick roll positions, with the button released and pressed.

Each control has at most 64 states. The steps between recorded values are 0.1, 0.25 or 0.5 in the value of the argument, whichever is the finest that keeps all combinations within that limit; when none does, only the key frames are used. The autopilot disengage paddle in the F/A-18C stick grip (`pnt_482`) is an example of the latter: three values of each stick argument and two of the paddle give its 18 states.

The exceptions are seven instrument knobs of the TF-51D (`pnt_3`, `pnt_7`, `pnt_13`, `pnt_17`, `pnt_18`, `pnt_26`, `pnt_176`). Four arguments move them, and their key frames alone give 81 combinations. So each argument is varied by itself, with the others at rest, and the states do not cover the combinations. These knobs only shake with the instrument panel, by 0.8 to 1.9 cm over the recorded states, so their rest position is good enough.

How the position of a moving part is derived: the cockpit model has, for every part that moves, a transformation node with a matrix, a pivot point, two quaternions, a scale and, per draw argument, key frames. The click point of a control is attached to that node. The reader applies the matrix, the pivot, the key translations, the first quaternion, the key rotation and the scale, in that order, and leaves the second quaternion out. With that quaternion in the transform, 37 switch bats, levers and needles of the F-16C, 9 of the F/A-18C, 13 of the TF-51D and 4 of the JF-17 stand more than 10° off square to the axis they turn about, by up to 44°; the F-16C MASTER ARM switch among them.

### Controls that appear or disappear

10 F/A-18C, 9 JF-17 and 1 TF-51D controls are shown or hidden by draw arguments: the stick grip buttons, the mirrors, the clickable items that toggle the mirrors and the stick, and a few parts that belong to the pilot's seat. No F-16C control is. `visible_when` gives, for each such argument, the range from `from` to `to` in which the control is shown; `null` means the range has no end. For example, the F/A-18C stick grip buttons are shown while argument 575 is below 0.5, and the JF-17 ones while argument 970 is above 0.5.

The ranges are read from the cockpit model. Which value these arguments have by default was not checked in a running game. Without the live values, treat these controls as present.

## 5. What is verified and what is not

Verified offline:

- The control lists are the game's own tables, run unmodified by the game's Lua interpreter. Every control was matched to a point of its cockpit model.
- The positions are consistent with the real cockpits: all controls lie 0.42 to 1.13 m from the default eye point.
- Where moving parts are placed was checked against the meshes in the cockpit models, not only against the click points. Every switch bat, lever and needle that turns stands square to the axis it turns about: all but 2 of 105 such parts in the F-16C, all 97 in the F/A-18C, all but 2 of 34 in the JF-17, all but 2 of 69 in the TF-51D and all but 3 of 37 in the Su-25T are within 10° of square, and the median is within 0.1°. Seven of the ten sliding parts whose place depends on the order of the translations move along an axis of their own mesh, within 1°; with the translations after the rotation, none does. Views rendered from the meshes show the F-16C switch bats standing straight out of their collars, the P-51 quadrant levers free above the quadrant, the F/A-18C canopy flush with the windscreen, and the helmet of the F/A-18C pilot figure centred on the default eye point.
- Every control that moves has its rest position among its recorded states, no state is listed twice, and the states cover all combinations of the recorded argument values, except for the seven TF-51D instrument knobs named in section 4.
- The recorded states were compared with the cockpit model between the key frames; the result is the table in section 4.

Not verified:

- Nothing was compared with a running DCS. In particular the four assumptions in section 3, and whether the default camera looks exactly along the cockpit's x axis.
- The corrected placement of moving parts rests on the meshes. In the game, the F-16C MASTER ARM and autopilot PITCH switches were found clearly offset with the previous placement. Their new positions are 1.8 and 1.6 cm from the old ones and have not been checked in the game.
- The format of the cockpit model is not documented by the game. The way moving parts are placed was derived by testing candidate rules against the meshes of five cockpit models. Between key frames the path is interpolated linearly; the game may interpolate differently.
- Two JF-17 stick-grip controls hang on skeleton bones (`on_animated_bone`).
- The data says where a control is for each value of its draw arguments, not which value belongs to which named position of the switch. The state names are in the device code of the aircraft, which is not readable. For the F/A-18C landing gear handle, 226 = 1 puts the hit point 2.6 cm further forward and 3.3 cm higher than 226 = 0; which of the two the game calls up was not checked.
- Only the size of the hit box is exported, measured along the model axes at the rest pose. The box turns with the control, and its orientation in the other poses is not in the data.
- Multi-crew aircraft and third-party or encrypted modules were not available to test.
- The Su-25T has no control list and no eye point.

## 6. Regenerating the data

Run `export_cockpit.py` with Python 3.8 or later against a DCS World installation. It needs no add-on packages and uses the game's own `bin\luae.exe`:

```
python export_cockpit.py --dcs "C:\Program Files\Eagle Dynamics\DCS World" --out out
```

Options: `--aircraft FA-18C JF-17` to export single modules; the folder can also be given in the environment variable `DCS_ROOT`. Regenerate after a DCS update that changes an aircraft module.

The tool is three files: `export_cockpit.py`, `edm_reader.py` (reads the cockpit model) and `dump_elements.lua` (runs the cockpit scripts).

## Sources

- DCS World 2.9.33.31054: `Scripts\Export.lua` (lines 610–660, 862 and 1451) and the files listed under `sources` in each `controls.json`.
- [DCS Modding Guideline Wiki: View.lua](https://dcs-modding-guideline.fandom.com/wiki/View.lua) for the meaning of `CockpitLocalPoint`, `EyePoint` and `limits_6DOF`.
- The DCS Eyes package (README, `dcs_eyes_gui.py`, `dcs-eyes-view.lua`, text in `dcs_eyes.dll`) and its calibration log (15 records, 87 measured targets).
