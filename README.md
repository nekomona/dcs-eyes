# DCS Eyes

[简体中文 README](README.zh-CN.md) · [English user guide](docs/USER-GUIDE.en-US.md) · [简体中文使用指南](docs/USER-GUIDE.zh-CN.md)

DCS Eyes is a Windows x64 OpenXR API layer for DCS World. It maps gaze to an absolute mouse position and uses separate projection settings for flat menus and the 3D cockpit. Keyboard and DirectInput joystick bindings can enable gaze and control the left and right mouse buttons. The standalone GUI installs the layer, edits bindings and calibration, and displays the active mapping.

## Requirements

- Windows 10 or later and DCS World running in its native OpenXR VR mode under your regular Windows account. The OpenXR loader reads per-user layer registrations for non-elevated processes. [Eagle Dynamics VR FAQ](https://www.digitalcombatsimulator.com/en/support/faq/VR/) · [OpenXR loader source](https://github.com/KhronosGroup/OpenXR-SDK-Source/blob/release-1.1.53/src/loader/manifest_file.cpp#L411-L417)
- An eye-tracking headset and an active OpenXR runtime that exposes `XR_EXT_eye_gaze_interaction` or `XR_FB_eye_tracking_social`. Enable eye tracking in the headset, grant runtime access when prompted, and complete calibration. [Khronos eye-gaze extension](https://registry.khronos.org/OpenXR/specs/1.1/html/xrspec.html#XR_EXT_eye_gaze_interaction) · [Meta eye-tracking extension](https://registry.khronos.org/OpenXR/specs/1.1/html/xrspec.html#XR_FB_eye_tracking_social)
- **Options → VR → Use Mouse** enabled in DCS. Keep the DCS mirror in the foreground. **Cursor Confined to Game Window** can help retain focus. [DCS user manual, page 54](https://shared.akamai.steamstatic.com/store_item_assets/steam/apps/223750/manuals/DCS_User_Manual_EN_2020.pdf#page=54) · [Eagle Dynamics VR FAQ](https://www.digitalcombatsimulator.com/en/support/faq/VR/)

## Build and install

Open the standalone `DcsEyes-<version>-Windows-x64.exe` as your regular Windows user with DCS closed. Under **Setup**, choose **Install DCS Eyes** or **Update DCS Eyes**. Open **Advanced → Installation options** to inspect the installed and bundled versions or remove the plug-in. For a custom Saved Games folder, choose **Choose DCS profile** before installing. Keep the EXE wherever you want to launch the GUI. It includes Python, Tk, and the layer's installation files.

Build with CMake 3.24 or later, Python 3.8 or later, and Visual Studio 2022 or its Build Tools with **Desktop development with C++** and the Windows SDK. CMake downloads the pinned Khronos SDK at configure time and copies the supplied cockpit JSON files from `cockpit-positions/data`.

```powershell
cmake -S . -B build -A x64
cmake --build build --config Release
ctest --test-dir build -C Release --output-on-failure
cmake --install build --config Release --prefix build/package
```

To build the standalone EXE, install PyInstaller in the CMake Python environment and run `cmake --build build --config Release --target standalone_gui`.

Edit [dcs-eyes-defaults.json](dcs-eyes-defaults.json) to change the defaults for a build. CMake generates the installer INI and the native layer's fallback values from it. The standalone EXE includes the JSON for the GUI and **Reset config**. Installed users continue to edit `dcs-eyes.ini`, and upgrades keep saved settings.

The [Windows workflow](.github/workflows/windows.yml) runs the tests and uploads the EXE for pull requests, pushes to `main`, and manual runs. Push a `v<version>` tag matching `project(DcsEyes VERSION ...)` in `CMakeLists.txt` to publish the EXE on GitHub Releases. Increment `DCS_EYES_LAYER_VERSION` with a new installable version so the GUI offers an update.

With MinGW-w64 and Ninja on `PATH`, replace the configure command with `cmake -S . -B build -G Ninja -DCMAKE_BUILD_TYPE=Release`.

For an offline configure, extract the Khronos OpenXR-SDK `release-1.1.53` source and add `-DFETCHCONTENT_SOURCE_DIR_OPENXR_HEADERS=C:/path/to/OpenXR-SDK` to the configure command.

Close DCS, then run this from the workspace root in a regular PowerShell window if you built the package locally.

```powershell
& .\build\package\install.ps1
```

The installer registers the layer for the current Windows user and adds a DCS GameGUI hook under the Saved Games profile's `Scripts\Hooks` directory. For a custom DCS profile, pass `-DcsProfilePath` with its full path. On upgrade, an installation still using the four previous calibration defaults receives the new defaults. Custom calibration stays in the existing settings file. [DCS Saved Games profiles](https://www.digitalcombatsimulator.com/en/support/faq/custom_settings/) · [DCS GameGUI callbacks](https://github.com/Zaretto/acEFM/blob/master/DCS-API/DCS_ControlAPI.md#gui-callbacks)

For Windows profiles with non-ASCII paths, the installer gives OpenXR and the DCS Lua hook an ASCII path to the same installation. It uses an existing short path when available or creates a private directory junction under `ProgramData`. The settings and logs stay in Local AppData.

## Configuration and live preview

Open the standalone EXE again to edit settings. **Setup** guides you through installation, the DCS VR connection, the four main bindings, and headset calibration. **Advanced** contains stereo depth correction, cockpit snapping, the menu mode override, aircraft maps, and fine-tuning. **Diagnostics** contains live graphs, headset overlays, and an **Open log** button. Settings are kept next to the layer DLL, typically in `%LOCALAPPDATA%\DcsEyes\dcs-eyes.ini`. Diagnostics shows the settings file and the version running in DCS.

**Advanced → Configuration → Reset config** clears the selected settings file, headset calibration, and custom aircraft maps. It writes the built-in settings back when the layer is installed.

The GUI uses the first supported Windows display language in your preference list. It supports English (`en-US`) and Simplified Chinese (`zh-CN`) and falls back to English. Launch the GUI with `--language en-US` or `--language zh-CN` to choose the language for that launch.

Edit keyboard shortcuts and joystick bindings, then select **Save changes**. To record a binding, start DCS in OpenXR mode, leave the GUI in the foreground, and select **Record** on the row you want. Press a joystick button within 12 seconds. Release a button you were already holding before pressing it again. Select **Save changes** to apply the new binding.

You can also select a DirectInput device and enter a button number manually. With DCS closed, enter the device GUID or zero-based index and button number.

The live preview displays the active mapping, yaw and pitch, the projected position in the DCS window, and the smoothed cursor target. The cursor target is a preview while gaze control is disabled or DCS lacks Windows foreground focus. OpenXR session focus and a valid eye-gaze sample are required for live tracking. The native layer reads `dcs-eyes.ini` beside the installed DLL and reloads changes on rendered frames, usually within a second. Gaze, snapping and saved calibration work with the GUI closed.

The layer streams newline-delimited JSON to one viewer at a time on `127.0.0.1:47865`. Version 1 snapshots include tracking and focus status, gaze angles in degrees, projected and smoothed positions normalized to the DCS client rectangle, the DirectInput device catalog, joystick recording, and headset calibration progress. The socket accepts `record <id>` and `cancel <id>` lines to control button capture. Gaze samples are transient.

## Calibrate for the current headset fit

1. Start DCS in its Direct3D 11 OpenXR mode and bring its mirror window to the foreground. Tap the **Gaze control** binding to switch gaze on.
2. Hold both configured left and right mouse bindings together for more than three seconds. Release them when the headset guide appears.
3. Hold your head and gaze steady on each dot for about three seconds. The guide displays one dot at a time and uses tones to signal entry and completion. Gaze cursor movement and the emulated mouse buttons pause during the sequence. Tap the **Gaze control** binding to cancel.

Each point discards the first second and averages stable readings in the following two seconds. The sequence retries the current point after movement or tracking loss interrupts the measurement. It fits yaw and pitch gains and offsets, plus a correction for horizontal drift when looking up or down. A successful fit is saved under `[Calibration]` in `%LOCALAPPDATA%\DcsEyes\dcs-eyes.ini`. DCS Eyes loads it at startup and after settings edits. The first launch copies a valid calibration from `dcs-eyes-calibration.ini` when the main settings file has no calibration section.

Use **Advanced → Headset calibration** to inspect or tune the five fitted values. Offsets are in radians. Select **Reload settings** to read the latest saved fit, and **Save changes** to apply manual edits.

The single dot is drawn in a transparent Direct3D 11 OpenXR layer using the same headset reference space as the calibration samples. Cues play on the default Windows audio output. [DCS system requirements](https://www.digitalcombatsimulator.com/en/downloads/world/stable/) · [OpenXR reference spaces](https://registry.khronos.org/OpenXR/specs/1.1/man/html/XrReferenceSpaceType.html)

Each calibration round adds a `DCS_EYES_CALIBRATION` JSON record to `%LOCALAPPDATA%\DcsEyes\dcs-eyes.log`. It includes each measured target, average gaze angle, and window predictions from raw gaze, the previous fit and the new fit. The `ideal_screen_uv` field projects the guide's known angle through the same menu or cockpit mapping. Window positions are modeled client-area fractions. The angular mapping includes out-of-bounds predictions, and a ray that misses a menu surface is recorded as `null`. The record also includes the fitted scales, offsets and pitch-to-yaw gain, sample counts, and fit participation for each point. A failed or interrupted round records the available measurements.

## Use and configure

Gaze starts disabled. Press the **Gaze control** binding to enable it immediately. Release before 0.5 seconds to toggle the state that was active before the press. Hold for 0.5 seconds or longer to use gaze while held and turn it off on release.

Press either mouse binding to send a mouse-button down event. The button stays down until its binding is released. The buttons also work with gaze off or temporarily unavailable while DCS has focus.

With gaze off, hold the physical left mouse button or its configured binding and turn your headset in the direction you want to drag. Dragging starts at the current cursor position. **Head drag gain** scales movement on both axes and defaults to 1.

With gaze off, hold the right mouse binding or physical RMB and turn right for wheel up or left for wheel down. The right mouse binding sends the normal button press and release while head movement adds wheel input. **Head scroll gain** defaults to 12 wheel notches per radian. The settings keys are `HeadDragGain` and `HeadScrollGain` under `[Gaze]`.

When DCS submits a separate 2D menu canvas, the layer intersects the gaze ray with its actual position and shape. This works with a shared canvas or matching left and right eye layers. In a mixed frame, a hit on a menu canvas above the cockpit uses the canvas coordinates and depth. Gaze outside those canvases uses cockpit mapping. The DCS pause hook selects menu mapping and uses the angular fallback when no separate canvas is available. [OpenXR frame layers](https://registry.khronos.org/OpenXR/specs/1.1/man/html/XrFrameEndInfo.html)

The Rearming and Refueling dialog uses menu mapping when DCS exposes its visibility to the Saved Games hook or submits a recognizable 2D panel. If the dialog is drawn into the cockpit image and the visibility signal is unavailable, assign **Hold menu mapping** under **Advanced → Menu shortcuts** and hold that binding while using the dialog. Releasing the binding restores cockpit mapping.

For angular menu mapping, the plugin anchors the menu heading to the first tracked headset heading in the OpenXR LOCAL reference space. Head turns move the gaze relative to this heading, including when a cockpit menu is drawn into the stereo images. In DCS, find **Recenter VR Headset** under **Controls → UI Layer**. Assign the same key or joystick button to **Recenter VR menus** under **Setup → Mouse controls** and select **Save changes**. Pressing that input in DCS resets the menu heading from the current headset direction. Diagnostics shows which menu mapping is active. If your settings still show `NumPad5` from v1.6.2, change it to `LWin+C` or to your DCS binding.

The cockpit mapping uses headset-relative gaze so DCS supplies the head turn. It halves angular movement around the same calibrated center to compensate for the reported 2× response.

### Stereo depth correction

**Stereo depth correction** is enabled by default for the cockpit and for menus drawn into a stereo projection. Change it under **Advanced → Cockpit behavior** and select **Save changes**. The `CockpitDepthCorrection=0` or `1` key under `[Gaze]` controls the switch. The submitted menu canvas provides its own depth regardless of this setting.

The layer estimates the distance to a surface along your gaze by matching small regions from the two rendered OpenXR eye views. It uses the matched point to aim from the headset center and preserves the one-metre reference of the headset calibration. DCS exposes a terrain raycast through its scripting API. Cockpit clicking still uses the game's normal mouse input. [DCS scripting terrain API](https://www.digitalcombatsimulator.com/en/support/faq/1257/) · [OpenXR projection views](https://registry.khronos.org/OpenXR/specs/1.1/man/html/XrCompositionLayerProjectionView.html)

The live preview shows the estimated distance in metres when a match is active. Stereo estimation needs readable, single-sampled Direct3D 11 stereo images and a valid gaze origin. A surface outside the roughly 0.22–3 m stereo range or a weak match uses angular mapping. Exact canvas coordinates require the menu to be submitted as a separate surface.

Under **Diagnostics → Headset overlays**, select **Show depth in VR** and save to see the estimated distance on a small panel to the right of the center of your headset view. The panel indicates when depth is pending or unavailable. It works with cursor correction off and hides in menus and during gaze calibration. This switch defaults off and is saved as `ShowCockpitDepthInVr=0` or `1` under `[Gaze]`.

### Cockpit snapping

Use **Advanced → Manage aircraft maps** to see the active aircraft maps. **Load or update JSON** accepts the exporter’s `controls.json` format, and **Save selected JSON as** saves a copy to edit or share. **Export DCS module** reads the selected aircraft’s local Lua files, EDM model and seat definitions. Select the DCS installation first, then the aircraft’s module folder under the installation or a Saved Games profile.

The layer loads its bundled files from `cockpits-defaults` and applies user files from `cockpits` next to the DLL. Files saved from the GUI take effect in DCS within about a second. Updates and removal preserve the custom files.

Once per DCS launch, the standalone installation scans the local DCS installation and Saved Games profiles in a separate background process. It skips aircraft with an existing map and saves new maps to `cockpits` as they finish. The cockpit window shows the latest result from `dcs-eyes-cockpit-export.log`. If a module export fails, the worker records the error and continues scanning. Export requires readable module assets and DCS’s `bin\luae.exe`.

**Snap to nearby cockpit controls** is enabled by default. The plugin uses the angle from your gaze ray to select the nearest clickable point within the configured threshold, then projects the selected 3D point through the submitted cockpit eye views to place the cursor. The default snap angle is 1.5°. Turn snapping off or set the angle to `0` in **Advanced → Cockpit behavior**. The F-16C, F/A-18C, JF-17, and TF-51D have clickable maps. The Su-25T export contains named connectors only.

Use **Snap X gain** and **Snap Y gain** to tune how far the snapped cursor moves from the calibrated center. The defaults are 1.5 and 8/7. Increase the gain on an axis if the cursor falls short along that axis. These values are saved as `CockpitSnapGainX` and `CockpitSnapGainY` under `[Gaze]`.

**Show snapping points in VR**, under **Diagnostics → Headset overlays**, works independently of snapping. Cyan dots mark nearby controls at their modeled positions, and a green ring marks the selected control. A magenta cross shows the unsnapped aim at the estimated scene depth or the range of a nearby mapped control. The cross is hidden when neither depth is available. Each marker occupies a small stereo quad at its own depth. The overlay prioritizes markers near the aim within the OpenXR layer limit. Snapping still considers the full control map. The markers hide in menus and during gaze calibration. The live preview displays the selected control's name or the reason cockpit data is unavailable.

If the headset shows only the magenta cross, check **Cockpit snap** under **Diagnostics → Live status**. It reports the candidate count or the stage that stopped the points from loading. The layer also records `DCS_EYES_SNAP` lines in `%LOCALAPPDATA%\DcsEyes\dcs-eyes.log`. Each line includes the UTC timestamp, plugin version, DCS process ID, and elapsed milliseconds since logging began. `DCS_EYES_MISSION` marks mission starts and stops. In multiplayer, both the DCS camera and aircraft pose require the server to allow ownship export. Single-player reads the local pose directly.

Cockpit tracking follows live OpenXR head motion from the same seat reference at rest, while taxiing, and in flight. A delayed DCS camera report can account for consistent sideways and vertical motion of the simulated camera while the headset is steady. For a fresh airborne start, the layer samples visible mapped controls from the Direct3D 11 stereo images. Standard gaze aiming remains available while the layer measures the cockpit. Four consistent control measurements can correct the fore/aft eye position at constant speed, even with stereo gaze correction turned off. After that, consistent timing-aligned camera samples in straight flight can refine the eye height. The measured registration survives a brief loss of cockpit data or OpenXR focus for the same aircraft model and seat. After the VR recenter binding is released, snapping resumes once a fresh camera pose registers to the cockpit. The log records raw and applied eye offsets, estimated camera delay, headset timing source, and OpenXR frame and session transitions. `mapped_from_stereo` identifies a stereo registration. Stale exports or a camera change inconsistent with head tracking and aircraft motion return the cursor to standard gaze mapping.

The Saved Games view hook reads the current cockpit camera through DCS's ownship export interface. When the current camera or seat is unavailable, the cursor uses the standard gaze mapping. Hidden controls and controls that move more than 1 cm require their live draw argument values. The matching relies on the supplied model positions and their aircraft/seat registration. The snapping overlay defaults off. The `[Gaze]` keys are `CockpitSnap`, `CockpitSnapDegrees`, and `ShowCockpitSnapInVr`. [DCS export interface](https://github.com/Zaretto/acEFM/blob/master/DCS-API/DCS_ControlAPI.md#luaexport-api-exportlo)

Keyboard and joystick bindings start unassigned. Under **Setup → Mouse controls**, use **Record key**, **Record stick**, or enter a binding manually. **Clear** removes both bindings for that action when you save.

| Action | Keyboard setting | Joystick setting |
| --- | --- | --- |
| Toggle gaze control | `ToggleKey` | `ToggleJoystick` |
| Left mouse button | `LeftClickKey` | `LeftClickJoystick` |
| Right mouse button | `RightClickKey` | `RightClickJoystick` |
| Recenter menu | `MenuRecenterKey` | `MenuRecenterJoystick` |
| Hold menu mapping | `MenuOverrideKey` | `MenuOverrideJoystick` |

You can also edit `%LOCALAPPDATA%\DcsEyes\dcs-eyes.ini` directly. Under `[Bindings]`, use `A` through `Z`, `0` through `9`, `NumPad0` through `NumPad9`, `F1` through `F24`, `0xNN` Windows virtual-key codes, or `none`. Add `Ctrl+`, `Alt+`, `Shift+`, `LWin+`, `RWin+`, or `Win+` before a key. `Win+` accepts either Windows key. The layer observes the bindings while DCS has focus. Share the recenter binding with DCS and use free assignments for the other actions.

Joystick bindings default to `none`. Set each action with a device and button separated by a colon, such as `ToggleJoystick=0:7`. The device index is zero-based and the button is one-based (`1` to `128`). The device's instance GUID also works, for example `ToggleJoystick={12345678-1234-1234-1234-123456789ABC}:7`. See `%LOCALAPPDATA%\DcsEyes\dcs-eyes.log` for enumerated devices and GUIDs.

Under `[Gaze]`, the default offsets are `OffsetX=-0.05` and `OffsetY=0`, and the default scales are `ScaleX=1.2` and `ScaleY=1.3`. Offsets are fractions of the client width and height. Positive values move right and down. Scale sets movement around the calibrated center. `SmoothMilliseconds` defaults to 35, and `0` disables smoothing. Mirror crop and aspect ratio can affect alignment.

## Troubleshooting and removal

- Check `%LOCALAPPDATA%\DcsEyes\dcs-eyes.log` for initialization and device details. If the layer does not load, check that DCS uses native OpenXR and runs without administrator elevation.
- If the GUI stays disconnected while DCS is running, check the log for a telemetry bind failure on local TCP port `47865`.
- If gaze never activates, confirm the runtime exposes a supported eye-tracking extension, eye tracking is calibrated and permitted, and DCS has focus in Windows and the headset.
- Other eye-tracking API layers can replace bindings for the same eye-gaze interaction profile. If you use a layer such as Quad-Views-Foveated and gaze fails, test DCS Eyes independently in the same runtime to isolate a layer-order or binding conflict.
- When DCS has no action sets attached, enabling gaze or the VR gaze debug displays through `XR_EXT_eye_gaze_interaction` attaches the gaze set. OpenXR allows one attachment per session. If your setup attaches controller action sets later, initialize those controllers before enabling gaze or the VR gaze debug displays. [Khronos action-set attachment](https://registry.khronos.org/OpenXR/specs/1.1/man/html/xrAttachSessionActionSets.html)
- If gaze moves the desktop cursor but the VR pointer behaves differently, check **Use Mouse** and test normal physical mouse movement in the same DCS view before adjusting `[Gaze]`.
- For a launch without the layer, set `DCS_EYES_DISABLE=1` in the environment of the process that launches DCS. [Khronos OpenXR API layer discovery](https://github.com/KhronosGroup/OpenXR-SDK-Source/blob/release-1.1.53/specification/loader/api_layer.adoc#api-layer-discovery)

To remove the layer and its DCS hook, close DCS and choose **Remove** in the standalone GUI. The script package also includes `uninstall.ps1`.

```powershell
& .\build\package\uninstall.ps1
```
