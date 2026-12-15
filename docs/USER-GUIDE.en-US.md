# DCS Eyes user guide

[简体中文使用指南](USER-GUIDE.zh-CN.md) · [Project README](../README.md)

## Install and get ready

1. Enable and calibrate eye tracking in your headset software. Start DCS in its OpenXR VR mode and enable **Use Mouse** in the DCS VR settings.
2. Close DCS and open the standalone DCS Eyes EXE as your regular Windows user. Under **Setup**, choose **Install DCS Eyes** or **Update DCS Eyes**.
3. If DCS uses a custom Saved Games profile, choose **Advanced → Installation options → Choose DCS profile** before installing. Select the profile folder itself.
4. Start DCS in VR. The **Setup guide** marks the next step with an orange border. After connecting, the **DCS connection** card shows whether the runtime exposes OpenXR Gaze Interaction and whether tracked gaze has been received. Keep the game window in the foreground while using gaze to control the mouse. DCS Eyes can run with the settings window closed.

## Set your controls

Under **Setup → Mouse controls**, assign a keyboard shortcut, a joystick button, or both to each of the four actions. Fresh settings leave all controls unassigned. Select **Save changes** to apply them.

| Action | How it works |
| --- | --- |
| Gaze control | Tap to switch gaze control on or off. Hold it to use gaze temporarily. A long hold turns gaze off on release. |
| Left click | Works like the left mouse button. You can hold it down and release it normally. |
| Right click | Works like the right mouse button. It also works while gaze control is off. |
| Recenter VR menus | Match **Recenter VR Headset** in DCS under **Controls → UI Layer**. If DCS uses `LWin+C`, enter that shortcut here. |

- Select **Record key**, then press the keyboard shortcut. If Windows intercepts it, enter the shortcut directly in the field.
- With DCS running in VR, select **Record stick**, then press the joystick button. You can also select the device and enter the button number directly.
- **Clear** removes both inputs for that action. Select **Save changes** to apply a recording or clear a binding.

Both mouse buttons work with gaze control off. In that mode, hold the left button and turn your head to drag the mouse. While the right button is held down, turning right adds wheel-up input and turning left adds wheel-down input.

## Calibrate in the headset

1. Enter DCS in VR and turn on gaze control with a short press.
2. Hold both mouse bindings together for about three seconds. Release them when the guide appears.
3. Follow each cyan dot as it shrinks, then keep your gaze on the small center until the tone. The guide shows nine dots, one at a time. If your gaze moves too much during a point, its animation restarts. Use the gaze control binding to cancel.

DCS Eyes saves a successful calibration automatically and shows **Calibrated** in **Setup → VR calibration**. Recalibrate when the headset fit changes. For manual adjustment, open **Advanced → Headset calibration**. Select **Reload settings** to read the latest fit and **Save changes** to apply your edits.

## Aim at cockpit controls

**Snap to nearby cockpit controls** and **Stereo depth correction** are enabled by default. When you look near a mapped switch or knob, DCS Eyes places the mouse over it. Snapping starts once DCS Eyes has matched the cockpit camera with the aircraft position and attitude.

Under **Advanced → Cockpit behavior**, enable **Only Controls When in Cockpit** to limit gaze aiming to mapped controls. With snapping on, short-press the mode switch to turn on this behavior. When there is no snap target, DCS Eyes parks the cursor in an upper corner of the DCS window. Hold the mode switch for free aiming. This option is off by default.

Open **Manage aircraft maps** to import a cockpit JSON, export an installed aircraft module, or save a copy of an existing map. To pick up the corrected cockpit origin in an existing UH-60L or TF-51D custom map, use **Export DCS module** again. For TF-51D, you can also use **Delete selected JSON** to revert to the updated bundled map.

### Recenter the cockpit view

VR recenter starts a new alignment. Markers may briefly disappear, especially during rapid changes in motion. A sustained ground turn, even a slow one, can give a persistent offset after recentering. This is a known limitation.

1. Wait for straight, steady motion or, preferably, stop on the ground.
2. Sit normally and recenter once more. Wait for markers to return.
3. Check alignment at several separated locations. If markers remain offset, disable snapping until you can realign.

### Use in-mission panels

When DCS draws the pause menu into the stereo projection, use the X and Y scales under **Advanced → Menu mapping** to tune the cursor. Increase a scale if the cursor falls short of the target along that axis.

For a panel that ignores head movement, bind and hold **Menu mapping override** while using it. If you enable **Toggle menu mapping instead of holding**, press the binding when you open the panel and again when you close it.

## Reset settings

Open **Advanced → Configuration → Reset config** and confirm to clear bindings, tuning, headset calibration, and custom aircraft maps. If the layer is installed, DCS Eyes writes the built-in settings so you can follow Setup again.

## Check problems

- **DCS is connected but the cursor is idle.** Check that eye tracking is on, **Use Mouse** is enabled, and the DCS window and headset are focused. Tap your gaze control binding and check **Diagnostics → Live status**.
- **The cockpit controls do not snap.** Enter the cockpit and check the status in **Diagnostics**. In multiplayer, snapping depends on the server allowing ownship export. For unsupported aircraft, check your aircraft maps.
- **You want to see what the plugin sees.** Use **Diagnostics → Headset overlays** and save. In the snapping view, cyan dots are available controls, the green ring is the selected control, and the magenta cross is the unsnapped aim. **Show gaze target in VR** adds a separate magenta cross on a plane one metre in front of the headset. **Show depth in VR** adds a distance readout.
- **An in-cockpit menu ignores head movement.** Enable **Show menu surfaces in VR** and save. The upper-right readout shows the layer counts submitted by DCS, the active mapping, and why each listed quad or cylinder was rejected or selected. Compare the counts with the panel closed and open. If both **Quad** and **Cylinder** stay at zero, DCS Eyes received no separate quad or cylinder for that panel.
- **You need to share a log.** Choose **Diagnostics → Open log**. The diagnostic file includes UTC timestamps, the plugin version, and mission boundaries.

## Language

DCS Eyes follows your Windows display language preferences. The supported languages are English and Simplified Chinese. To choose a language for one launch, start the EXE with `--language en-US` or `--language zh-CN`.
