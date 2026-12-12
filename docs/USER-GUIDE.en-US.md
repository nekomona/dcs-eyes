# DCS Eyes user guide

[简体中文使用指南](USER-GUIDE.zh-CN.md) · [Project README](../README.md)

## Install and get ready

1. Enable and calibrate eye tracking in your headset software. Start DCS in its OpenXR VR mode and enable **Use Mouse** in the DCS VR settings.
2. Close DCS and open the standalone DCS Eyes EXE as your regular Windows user. Under **Setup**, choose **Install DCS Eyes** or **Update DCS Eyes**.
3. If DCS uses a custom Saved Games profile, choose **Advanced → Installation options → Choose DCS profile** before installing. Select the profile folder itself.
4. Start DCS in VR. The **Setup guide** marks the next step with an orange border. Keep the game window in the foreground while using gaze to control the mouse. DCS Eyes can run with the settings window closed.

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
3. Look steadily at each dot until the tone signals completion. The guide shows nine dots, one at a time. Use the gaze control binding to cancel.

DCS Eyes saves a successful calibration automatically and shows **Calibrated** in **Setup → VR calibration**. Recalibrate when the headset fit changes. For manual adjustment, open **Advanced → Headset calibration**. Select **Reload settings** to read the latest fit and **Save changes** to apply your edits.

## Aim at cockpit controls

**Snap to nearby cockpit controls** and **Stereo depth correction** are enabled by default. When you look near a mapped switch or knob, DCS Eyes places the mouse over it. On a fresh airborne start, standard gaze aiming is available while the cockpit pose is being measured.

Use **Advanced → Cockpit behavior** to change either switch, adjust the snap angle, or open **Manage aircraft maps**. You can import a cockpit JSON, export an installed aircraft module, or save a copy of an existing map.

### Use in-mission panels

When DCS draws menus into the stereo projection, **Advanced → In-mission panels** has separate X and Y scales for pause, loadout, and F10. Increase a scale if the cursor falls short of the target along that axis. These values leave the main-menu and cockpit calibration in place.

Under **Advanced → Menu shortcuts**, match **Open F10 map** and **Return to cockpit** to the corresponding DCS shortcuts (usually `F10` and `F1`). DCS Eyes follows those inputs to switch mapping. For loadout, the game hook follows dialog visibility when DCS exposes it. **Hold menu mapping** is available for a temporary switch.

## Reset settings

Open **Advanced → Configuration → Reset config** and confirm to clear bindings, tuning, headset calibration, and custom aircraft maps. If the layer is installed, DCS Eyes writes the built-in settings so you can follow Setup again.

## Check problems

- **DCS is connected but the cursor is idle.** Check that eye tracking is on, **Use Mouse** is enabled, and the DCS window and headset are focused. Tap your gaze control binding and check **Diagnostics → Live status**.
- **The cockpit controls do not snap.** Enter the cockpit and check the status in **Diagnostics**. In multiplayer, snapping depends on the server allowing ownship export. For unsupported aircraft, check your aircraft maps.
- **You want to see what the plugin sees.** Use **Diagnostics → Headset overlays** and save. Cyan dots are available controls, the green ring is the selected control, and the magenta cross is the unsnapped aim. **Show depth in VR** adds a distance readout.
- **An in-cockpit menu ignores head movement.** Enable **Show menu surfaces in VR** and save. The upper-right readout shows the layer counts submitted by DCS, the active mapping, and why each listed quad or cylinder was rejected or selected. Compare the counts with the panel closed and open. If both **Quad** and **Cylinder** stay at zero, DCS Eyes received no separate quad or cylinder for that panel.
- **You need to share a log.** Choose **Diagnostics → Open log**. The diagnostic file includes UTC timestamps, the plugin version, and mission boundaries.

## Language

DCS Eyes follows your Windows display language preferences. The supported languages are English and Simplified Chinese. To choose a language for one launch, start the EXE with `--language en-US` or `--language zh-CN`.
