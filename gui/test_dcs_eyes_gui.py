import codecs
import json
import os
from pathlib import Path
import socket
import tempfile
import threading
import time
import tkinter as tk
from tkinter import ttk
import unittest
from types import SimpleNamespace
from unittest.mock import patch

from dcs_eyes_gui import (
    DEFAULTS, EMBER, LINE, Calibration, CockpitWindow, Device, Layer, Sample, SettingsFile, SettingsWindow, Telemetry,
    read_headset_calibration, reset_configuration, settings_mutex, validate_gaze, validate_joystick, validate_keyboard,
)
import cockpit_config
from localization import Translator, choose_language, system_language
from settings_defaults import defaults_path, generate_build_defaults


GUID = "{12345678-1234-1234-1234-123456789ABC}"
PAYLOAD = {
    "version": 1,
    "type": "snapshot",
    "status": "tracking",
    "enabled": False,
    "xr_focused": True,
    "foreground": False,
    "gaze": [12.0, -8.5],
    "target": [0.6, 0.7],
    "cursor": [0.58, 0.68],
    "devices": [{"index": 1, "guid": GUID, "name": "Test stick", "buttons": 32}],
    "recording": None,
}


def recording_sample(identifier, status="captured", button=4):
    return json.dumps({
        **PAYLOAD,
        "recording": {"id": identifier, "status": status, "device": PAYLOAD["devices"][0], "button": button},
    })


def write_fit(path, yaw, pitch, coupling):
    with settings_mutex():
        document = SettingsFile.read(path)
        for key, value in (("Version", "1"), ("YawGain", yaw), ("YawOffsetRadians", "0.04"),
                           ("PitchGain", pitch), ("PitchOffsetRadians", "-0.03"), ("PitchToYawGain", coupling)):
            document.set("Calibration", key, value)
        document.save(path)


class SettingsTests(unittest.TestCase):
    def test_language_selection_uses_the_first_supported_display_language(self):
        self.assertEqual(choose_language(["fr-FR", "zh-Hans-CN", "en-US"]), "zh-CN")
        self.assertEqual(choose_language(["en-GB", "zh-CN"]), "en-US")
        self.assertEqual(choose_language(["zh-TW", "ja-JP"]), "en-US")
        self.assertIn(system_language(), ("en-US", "zh-CN"))

    def test_atomic_edit_preserves_existing_content(self):
        initial = "[Bindings]\r\n; 用户\r\n  toggleKey = F1\r\nOther = keep\r\n\r\n[Custom]\r\nField=你好"
        with tempfile.TemporaryDirectory() as directory:
            path = Path(directory) / "dcs-eyes.ini"
            path.write_bytes(codecs.BOM_UTF16_LE + initial.encode("utf-16-le"))
            document = SettingsFile.read(path)
            self.assertEqual(document.get("Bindings", "ToggleKey", "F8"), "F1")
            document.set("Bindings", "ToggleKey", "Ctrl+F2")
            document.save(path)

            expected = initial.replace("F1", "Ctrl+F2")
            self.assertEqual(path.read_bytes(), codecs.BOM_UTF16_LE + expected.encode("utf-16-le"))
            self.assertEqual(list(Path(directory).iterdir()), [path])

    def test_device_and_gaze_validation(self):
        self.assertEqual(validate_keyboard("Ctrl+Alt+F24"), "Ctrl+Alt+F24")
        self.assertEqual(validate_keyboard(""), "none")
        for key in ("LWin+C", "RWin+C", "Win+C", "Ctrl+LWin+NumPad5", "LAlt+Apostrophe"):
            self.assertEqual(validate_keyboard(key), key)
        for digit in range(10):
            key = f"Shift+NumPad{digit}"
            self.assertEqual(validate_keyboard(key), key)
        self.assertEqual(validate_joystick(GUID, "128"), f"{GUID}:128")
        self.assertEqual(validate_joystick("None", ""), "none")
        self.assertEqual(validate_gaze(" .5 ", -1, 1), ".5")
        for function, args in (
            (validate_keyboard, ("Ctrl+Ctrl+F8",)),
            (validate_keyboard, ("LWin+LWin+C",)),
            (validate_keyboard, ("Win+",)),
            (validate_keyboard, ("RWin",)),
            (validate_keyboard, ("F25",)),
            (validate_keyboard, ("NumPad10",)),
            (validate_keyboard, ("NumPadA",)),
            (validate_joystick, ("0", "129")),
            (validate_gaze, ("nan", -1, 1)),
        ):
            with self.subTest(function=function, args=args), self.assertRaises(ValueError):
                function(*args)

    def test_calibration_prefers_even_an_incomplete_main_section(self):
        with tempfile.TemporaryDirectory() as directory:
            config = Path(directory) / "dcs-eyes.ini"
            write_fit(config.with_name("dcs-eyes-calibration.ini"), "'+1.2' ; preferred", "0.9 # fitted", "0.100000001")
            fields, valid, status = read_headset_calibration(SettingsFile.read(config), config)
            self.assertTrue(valid)
            self.assertIn("legacy", status)
            self.assertEqual(fields["YawGain"], "+1.2")
            self.assertEqual(fields["PitchGain"], "0.9")
            self.assertEqual(fields["PitchToYawGain"], "0.1")
            config.write_text("[calibration]\nPitchGain=1.6\n", encoding="ascii")
            fields, valid, status = read_headset_calibration(SettingsFile.read(config), config)
            self.assertFalse(valid)
            self.assertIn("incomplete", status)
            self.assertEqual(fields["YawGain"], "1")
            self.assertEqual(fields["PitchGain"], "1.6")

    @unittest.skipUnless(os.name == "nt", "Windows named settings mutex")
    def test_settings_mutex_times_out_for_a_concurrent_writer(self):
        result = []

        def contender():
            try:
                with settings_mutex(wait_ms=50):
                    result.append("acquired")
            except TimeoutError:
                result.append("busy")

        with settings_mutex():
            worker = threading.Thread(target=contender)
            worker.start()
            worker.join(timeout=2)
            self.assertFalse(worker.is_alive())
            self.assertEqual(result, ["busy"])
        with settings_mutex(wait_ms=50):
            self.assertEqual(result, ["busy"])


class TelemetryTests(unittest.TestCase):
    def test_snapshot_keeps_distinct_gaze_and_cursor(self):
        sample = Sample.decode(json.dumps(PAYLOAD))
        self.assertEqual(sample.gaze, (12, -8.5))
        self.assertEqual(sample.target, (0.6, 0.7))
        self.assertEqual(sample.cursor, (0.58, 0.68))
        self.assertEqual(sample.devices, (Device("1", GUID, "Test stick", 32),))
        self.assertFalse(sample.enabled)
        self.assertTrue(sample.recording_supported)
        self.assertIsNone(sample.recording)
        self.assertIsNone(sample.view)
        self.assertIsNone(sample.menu_mapping)
        self.assertIsNone(sample.calibration)
        self.assertIsNone(Sample.decode(recording_sample(1, button=33)).recording)
        with self.assertRaises(ValueError):
            Sample.decode('{"version": 2, "type": "snapshot"}')

    def test_snapshot_decodes_optional_view(self):
        for view, expected in (("menu", "menu"), ("cockpit", "cockpit"), (None, None), ("unknown", None)):
            with self.subTest(view=view):
                sample = Sample.decode(json.dumps({**PAYLOAD, "view": view}))
                self.assertEqual(sample.view, expected)
                self.assertEqual(sample.gaze, (12, -8.5))

    def test_snapshot_decodes_optional_menu_mapping(self):
        for value, expected in (("surface", "surface"), ("projection", "projection"), ("legacy", "legacy"),
                                ("panel", "panel"), ("loadout", None), ("map", None),
                                ("unknown", None), (None, None), ([], None)):
            with self.subTest(mapping=value):
                sample = Sample.decode(json.dumps({**PAYLOAD, "view": "menu", "menu_mapping": value}))
                self.assertEqual(sample.menu_mapping, expected)
                self.assertEqual(sample.view, "menu")

    def test_snapshot_decodes_optional_openxr_gaze_status(self):
        self.assertIsNone(Sample.decode(json.dumps(PAYLOAD)).eye_gaze_interaction)
        for value in ("not_detected", "unavailable", "waiting", "available"):
            with self.subTest(status=value):
                sample = Sample.decode(json.dumps({**PAYLOAD, "eye_gaze_interaction": value}))
                self.assertEqual(sample.eye_gaze_interaction, value)
        sample = Sample.decode(json.dumps({**PAYLOAD, "eye_gaze_interaction": []}))
        self.assertIsNone(sample.eye_gaze_interaction)

    def test_snapshot_decodes_cockpit_snap(self):
        absent = Sample.decode(json.dumps(PAYLOAD))
        self.assertIsNone(absent.snap_state)
        self.assertIsNone(absent.snap_control)
        self.assertIsNone(absent.snap_issue)
        self.assertIsNone(absent.snap_candidates)
        active = Sample.decode(json.dumps({**PAYLOAD, "snap_state": "active", "snap_control": "Landing light",
                                          "snap_candidates": 24, "snap_issue": "Old issue"}))
        self.assertEqual(active.snap_state, "active")
        self.assertEqual(active.snap_control, "Landing light")
        self.assertEqual(active.snap_candidates, 24)
        self.assertIsNone(active.snap_issue)
        waiting = Sample.decode(json.dumps({**PAYLOAD, "snap_state": "waiting", "snap_control": "Old selection",
                                           "snap_issue": "  Waiting for camera data.  ", "snap_candidates": 4}))
        self.assertEqual(waiting.snap_state, "waiting")
        self.assertIsNone(waiting.snap_control)
        self.assertEqual(waiting.snap_issue, "Waiting for camera data.")
        self.assertIsNone(waiting.snap_candidates)
        for candidates in (True, -1, 1.0, "15", None):
            with self.subTest(candidates=candidates):
                sample = Sample.decode(json.dumps({**PAYLOAD, "snap_state": "debug", "snap_candidates": candidates}))
                self.assertIsNone(sample.snap_candidates)

    def test_snapshot_decodes_optional_calibration(self):
        valid = [("collecting", 1), ("collecting", 9), ("collecting", None)]
        valid.extend((state, None) for state in ("saved", "failed", "cancelled", "unavailable"))
        for state, point in valid:
            with self.subTest(state=state, point=point):
                sample = Sample.decode(json.dumps({**PAYLOAD, "calibration": {"state": state, "point": point}}))
                self.assertEqual(sample.calibration, Calibration(state, point))
                self.assertEqual(sample.gaze, (12, -8.5))
        for calibration in (None, [], {"state": "unknown"}, {"state": "collecting", "point": True},
                            {"state": "collecting", "point": 0}, {"state": "collecting", "point": 10}):
            with self.subTest(calibration=calibration):
                sample = Sample.decode(json.dumps({**PAYLOAD, "calibration": calibration}))
                self.assertIsNone(sample.calibration)

    def test_snapshot_decodes_optional_depth(self):
        sample = Sample.decode(json.dumps(PAYLOAD))
        self.assertIsNone(sample.depth_state)
        self.assertIsNone(sample.depth_metres)
        for state in ("off", "menu", "waiting", "unavailable", "unknown"):
            with self.subTest(state=state):
                sample = Sample.decode(json.dumps({**PAYLOAD, "depth_state": state, "depth_metres": 2.5}))
                self.assertEqual(sample.depth_state, state if state != "unknown" else None)
                self.assertIsNone(sample.depth_metres)
        active = {**PAYLOAD, "depth_state": "active"}
        sample = Sample.decode(json.dumps({**active, "depth_metres": 1.5}))
        self.assertEqual(sample.depth_state, "active")
        self.assertEqual(sample.depth_metres, 1.5)
        for distance in (None, True, "2.5", 0, -1, float("nan"), float("inf"), 10**400):
            with self.subTest(distance=distance):
                sample = Sample.decode(json.dumps({**active, "depth_metres": distance}))
                self.assertIsNone(sample.depth_metres)

    def test_client_reassembles_partial_lines(self):
        with socket.socket() as listener:
            listener.bind(("127.0.0.1", 0))
            listener.listen()
            listener.settimeout(2)
            telemetry = Telemetry(listener.getsockname()[1])
            telemetry.start()
            try:
                connection, _ = listener.accept()
                with connection:
                    message = json.dumps(PAYLOAD).encode("utf-8")
                    connection.sendall(b"invalid\n" + message[:10])
                    connection.sendall(message[10:] + b"\n")
                    end = time.monotonic() + 2
                    collected = ()
                    while not collected and time.monotonic() < end:
                        _, collected = telemetry.snapshot()
                        time.sleep(0.01)
                    self.assertEqual(collected, (Sample.decode(message),))
            finally:
                telemetry.close()
                telemetry.worker.join(timeout=2)
            self.assertFalse(telemetry.worker.is_alive())

    def test_recording_commands_and_captured_reply(self):
        with socket.socket() as listener:
            listener.bind(("127.0.0.1", 0))
            listener.listen()
            listener.settimeout(2)
            telemetry = Telemetry(listener.getsockname()[1])
            self.assertFalse(telemetry.recording_command("record", 7))
            telemetry.start()
            try:
                connection, _ = listener.accept()
                with connection, connection.makefile("rb") as incoming:
                    connection.settimeout(2)
                    end = time.monotonic() + 2
                    while telemetry.snapshot()[0] != "Connected" and time.monotonic() < end:
                        time.sleep(0.01)
                    self.assertTrue(telemetry.recording_command("record", 7))
                    self.assertEqual(incoming.readline(), b"record 7\n")
                    connection.sendall(recording_sample(7).encode("utf-8") + b"\n")
                    end = time.monotonic() + 2
                    samples = ()
                    while not samples and time.monotonic() < end:
                        _, samples = telemetry.snapshot()
                        time.sleep(0.01)
                    self.assertEqual(samples[0].recording, Sample.decode(recording_sample(7)).recording)
                    self.assertTrue(telemetry.recording_command("cancel", 7))
                    self.assertEqual(incoming.readline(), b"cancel 7\n")
            finally:
                telemetry.close()
                telemetry.worker.join(timeout=2)


class SilentTelemetry:
    def __init__(self):
        self.commands = []
        self.samples = ()

    def start(self):
        pass

    def close(self):
        pass

    def snapshot(self):
        if self.samples:
            samples, self.samples = self.samples, ()
            return "Connected", samples
        return "Waiting for DCS Eyes", ()

    def recording_command(self, command, identifier):
        self.commands.append((command, identifier))
        return True


class WindowTests(unittest.TestCase):
    def test_cockpit_manager_deletes_only_the_selected_custom_map(self):
        root = tk.Tk()
        root.withdraw()
        window = None
        try:
            with tempfile.TemporaryDirectory() as directory:
                folder = Path(directory)
                fixture = {
                    "format": "dcs-cockpit-controls/1",
                    "frame": cockpit_config.export_cockpit.FRAME,
                    "aircraft": "Test aircraft",
                    "unit_type": "Test aircraft",
                    "seats": [{"seat": 1, "eye_point": [0, 0, 0], "cockpit_local_point": [0, 0, 0],
                               "head_limits": {axis: [-1, 1] for axis in "xyz"}}],
                    "controls": [{"name": "Test switch", "position": [1, 0, 0], "commands": [1]}],
                }
                bundled = folder / cockpit_config.DEFAULTS / "test.json"
                override = folder / cockpit_config.CUSTOM / "override.json"
                other = folder / cockpit_config.CUSTOM / "other.json"
                cockpit_config.save(fixture, bundled)
                cockpit_config.save(fixture, override)
                cockpit_config.save({**fixture, "unit_type": "Other aircraft"}, other)
                window = CockpitWindow(root, folder, Translator("en-US"))
                self.assertTrue(window.delete_button.instate(["disabled"]))

                window.table.selection_set(fixture["unit_type"])
                root.update()
                self.assertFalse(window.delete_button.instate(["disabled"]))
                with patch("dcs_eyes_gui.messagebox.askyesno", return_value=False):
                    window.delete_button.invoke()
                self.assertTrue(override.is_file())

                with patch("dcs_eyes_gui.messagebox.askyesno", return_value=True) as confirm:
                    window.delete_button.invoke()
                    self.assertIn(str(override), confirm.call_args.args[1])
                    self.assertFalse(override.exists())
                    self.assertTrue(bundled.is_file())
                    self.assertTrue(other.is_file())
                    self.assertEqual(window.selected_entry().path, bundled)
                    self.assertTrue(window.delete_button.instate(["disabled"]))
                    window.delete_button.invoke()
                    confirm.assert_called_once()

                window.table.selection_set("Other aircraft")
                root.update()
                with patch("dcs_eyes_gui.messagebox.askyesno", return_value=True):
                    window.delete_button.invoke()
                self.assertFalse(other.exists())
                self.assertFalse(window.table.exists("Other aircraft"))
                self.assertTrue(window.delete_button.instate(["disabled"]))
        finally:
            if window is not None:
                window.close()
            root.destroy()

    def test_setup_guides_the_first_unfinished_step(self):
        root = tk.Tk()
        root.withdraw()
        window = None
        try:
            with tempfile.TemporaryDirectory() as directory:
                folder = Path(directory)
                config = folder / "dcs-eyes.ini"
                layer = Layer(folder / "dcs-eyes.json", folder / "dcs_eyes.dll", 34, "1.12.0")
                deployment = SimpleNamespace(directory=folder, manifest=layer.manifest, bundled=layer,
                                             config_path=lambda active: config)
                telemetry = SilentTelemetry()
                with patch("dcs_eyes_gui.registered_layers", return_value=()) as registered, \
                        patch("dcs_eyes_gui.Layer.read", return_value=None) as read_layer, \
                        patch("dcs_eyes_gui.hook_status", return_value="Hook installed"):
                    window = SettingsWindow(root, config, telemetry, deployment)

                    def expect(step):
                        self.assertEqual(window.setup_step, step)
                        for name, panel in window.setup_panels.items():
                            self.assertEqual(panel.cget("background"), EMBER if name == step else LINE)

                    expect("install")
                    self.assertTrue(window.cockpit_depth_correction.get())
                    self.assertTrue(window.cockpit_snap.get())
                    self.assertEqual(window.calibration_summary.get(), "Not calibrated")
                    for name in ("Toggle", "LeftClick", "RightClick", "MenuRecenter"):
                        self.assertEqual(window.bindings[name].key.get(), "")
                        self.assertEqual(window.bindings[name].row.cget("highlightbackground"), EMBER)

                    registered.return_value = (layer,)
                    read_layer.return_value = layer
                    window.refresh_deployment()
                    expect("connect")
                    self.assertEqual(window.eye_gaze_label.winfo_manager(), "")
                    sample = Sample.decode(json.dumps({**PAYLOAD, "eye_gaze_interaction": "available"}))
                    telemetry.samples = (sample,)
                    root.after_cancel(window.live_job)
                    window.update_live()
                    expect("bindings")
                    self.assertEqual(window.eye_gaze_label.winfo_manager(), "pack")
                    self.assertEqual(window.eye_gaze_status.get(), "OpenXR Gaze Interaction · Detected and available")
                    for name, key in (("Toggle", "Ctrl+F8"), ("LeftClick", "F9"), ("RightClick", "F10")):
                        window.bindings[name].key.set(key)
                    window.select_device(window.bindings["MenuRecenter"], GUID)
                    window.bindings["MenuRecenter"].button.set("3")
                    self.assertIn("Save changes", window.setup_hint.get())
                    window.save_settings()
                    expect("calibration")
                    collecting = Sample.decode(json.dumps({**PAYLOAD, "calibration": {"state": "collecting", "point": 4}}))
                    telemetry.samples = (collecting,)
                    root.after_cancel(window.live_job)
                    window.update_live()
                    self.assertEqual(window.calibration_summary.get(), "Calibrating · Point 4 of 9")
                    write_fit(config, "1.2", "0.9", "0.03")
                    saved = Sample.decode(json.dumps({**PAYLOAD, "calibration": {"state": "saved"}}))
                    telemetry.samples = (saved,)
                    root.after_cancel(window.live_job)
                    window.update_live()
                    expect(None)
                    self.assertEqual(window.calibration_summary.get(), "Calibrated")
                    with patch("dcs_eyes_gui.messagebox.askyesno", return_value=True):
                        window.reset_button.invoke()
                    expect("bindings")
                    self.assertEqual(window.calibration_summary.get(), "Not calibrated")
                    self.assertTrue(config.is_file())
                    self.assertEqual(window.bindings["Toggle"].key.get(), "")
        finally:
            window.close() if window else root.destroy()

    def test_keyboard_recording_and_clearing_both_inputs(self):
        root = tk.Tk()
        root.attributes("-alpha", 0.0)
        window = None
        try:
            with tempfile.TemporaryDirectory() as directory:
                config = Path(directory) / "dcs-eyes.ini"
                config.write_text(f"[Bindings]\nToggleJoystick={GUID}:3\n", encoding="ascii")
                window = SettingsWindow(root, config, SilentTelemetry())
                root.update()
                window.record_keyboard("Toggle")
                dialog = window.keyboard_dialog
                dialog.focus_force()
                root.update()
                with patch("dcs_eyes_gui.held_shortcut_modifiers", return_value=["Ctrl", "Shift"]):
                    dialog.event_generate("<KeyPress-F8>")
                self.assertIsNone(window.keyboard_dialog)
                self.assertEqual(window.bindings["Toggle"].key.get(), "Ctrl+Shift+F8")
                self.assertIsNone(SettingsFile.read(config).get("Bindings", "ToggleKey", None))
                window.save_settings()
                self.assertEqual(SettingsFile.read(config).get("Bindings", "ToggleKey", None), "Ctrl+Shift+F8")
                window.clear_binding("Toggle")
                self.assertEqual(window.bindings["Toggle"].row.cget("highlightbackground"), EMBER)
                window.save_settings()
                document = SettingsFile.read(config)
                self.assertEqual(document.get("Bindings", "ToggleKey", None), "none")
                self.assertEqual(document.get("Bindings", "ToggleJoystick", None), "none")
        finally:
            window.close() if window else root.destroy()

    def test_reset_configuration_rolls_back_and_restores_factory_defaults(self):
        with tempfile.TemporaryDirectory() as directory:
            folder = Path(directory)
            config = folder / "dcs-eyes.ini"
            legacy = folder / "dcs-eyes-calibration.ini"
            custom = folder / "cockpits" / "custom.json"
            bundled = folder / "cockpits-defaults" / "default.json"
            for path in (config, legacy, custom, bundled):
                path.parent.mkdir(parents=True, exist_ok=True)
                path.write_text("original", encoding="ascii")
            with patch.object(SettingsFile, "save", side_effect=OSError("Reset write failed")):
                with self.assertRaises(OSError):
                    reset_configuration(config, installed=True)
            for path in (config, legacy, custom, bundled):
                self.assertEqual(path.read_text(encoding="ascii"), "original")

            reset_configuration(config, installed=True)
            self.assertFalse(legacy.exists())
            self.assertFalse(custom.exists())
            self.assertTrue(bundled.exists())
            document = SettingsFile.read(config)
            build = folder / "build"
            generate_build_defaults(defaults_path(), build)
            factory = SettingsFile.read(build / "dcs-eyes.ini")
            for section, key in DEFAULTS:
                self.assertEqual(document.get(section, key, None), factory.get(section, key, None))
            self.assertFalse(document.has_section("Calibration"))
            reset_configuration(config, installed=False)
            self.assertFalse(config.exists())
            self.assertTrue(bundled.exists())

    def test_stale_form_preserves_and_merges_against_the_latest_calibration(self):
        try:
            root = tk.Tk()
        except tk.TclError as error:
            self.skipTest(str(error))
        root.withdraw()
        window = None
        try:
            with tempfile.TemporaryDirectory() as directory:
                config = Path(directory) / "dcs-eyes.ini"
                legacy = config.with_name("dcs-eyes-calibration.ini")
                write_fit(legacy, "1.1", "0.85", "0.02")
                telemetry = SilentTelemetry()
                window = SettingsWindow(root, config, telemetry)
                fields = window.headset_calibration
                self.assertEqual(fields["YawGain"].get(), "1.1")
                self.assertIn("legacy", window.calibration_status.get())
                for key in ("CockpitSnapGainX", "CockpitSnapGainY", "HeadDragGain", "HeadScrollGain"):
                    self.assertEqual(window.gaze[key].get(), DEFAULTS["Gaze", key], key)
                window.gaze["HeadDragGain"].set("1.4")
                window.gaze["HeadScrollGain"].set("18")
                window.show_gaze_target_in_vr.set(True)
                window.menu_override_toggle.set(True)
                window.save_settings()
                document = SettingsFile.read(config)
                for key, value in (("HeadDragGain", "1.4"), ("HeadScrollGain", "18"), ("ShowGazeTargetInVr", "1"),
                                   ("MenuOverrideToggle", "1")):
                    self.assertEqual(document.get("Gaze", key, None), value, key)
                self.assertFalse(document.has_section("Calibration"))
                window.load_settings()
                self.assertTrue(window.show_gaze_target_in_vr.get())
                self.assertTrue(window.menu_override_toggle.get())

                write_fit(config, "1.3", "0.95", "0.03")
                window.gaze["CockpitSnapGainY"].set("1.25")
                window.save_settings()
                document = SettingsFile.read(config)
                self.assertEqual(document.get("Calibration", "YawGain", None), "1.3")
                self.assertEqual(document.get("Calibration", "PitchGain", None), "0.95")
                self.assertEqual(document.get("Gaze", "CockpitSnapGainY", None), "1.25")

                fields["YawGain"].set("1.4")
                self.assertIn("Unsaved", window.calibration_status.get())
                write_fit(config, "1.5", "1.15", "0.04")
                window.save_settings()
                document = SettingsFile.read(config)
                self.assertEqual(document.get("Calibration", "Version", None), "1")
                self.assertEqual(document.get("Calibration", "YawGain", None), "1.4")
                self.assertEqual(document.get("Calibration", "YawOffsetRadians", None), "0.04")
                self.assertEqual(document.get("Calibration", "PitchGain", None), "1.15")
                self.assertEqual(document.get("Calibration", "PitchOffsetRadians", None), "-0.03")
                self.assertEqual(document.get("Calibration", "PitchToYawGain", None), "0.04")
                self.assertEqual(fields["PitchGain"].get(), "1.15")
                self.assertEqual(window.calibration_status.get(), "Headset calibration saved.")

                def publish_calibration(*states):
                    telemetry.samples = tuple(Sample.decode(json.dumps({**PAYLOAD, "calibration": {"state": state}}))
                                              for state in states)
                    root.after_cancel(window.live_job)
                    window.update_live()

                window.gaze["OffsetX"].set("0.25")
                write_fit(config, "1.6", "1.2", "0.05")
                publish_calibration("collecting", "saved")
                self.assertEqual(fields["YawGain"].get(), "1.6")
                self.assertEqual(window.gaze["OffsetX"].get(), "0.25")

                fields["PitchGain"].set("1.3")
                write_fit(config, "1.7", "1.4", "0.06")
                publish_calibration("collecting", "saved")
                self.assertEqual(fields["PitchGain"].get(), "1.3")
                self.assertIn("Unsaved", window.calibration_status.get())

                incomplete = "[Calibration]\nPitchGain=1.6 # keep this value\n[calibration]\nPitchGain=1.55\nUnknown=keep\n"
                config.write_text(incomplete, encoding="ascii")
                window.load_settings()
                fields["YawGain"].set("2.51")
                window.save_settings()
                self.assertIn("Yaw gain", window.settings_status.get())
                self.assertEqual(config.read_text(encoding="ascii"), incomplete)
                fields["YawGain"].set("1.9")
                window.save_settings()
                document = SettingsFile.read(config)
                values, valid, _ = read_headset_calibration(document, config)
                self.assertTrue(valid)
                self.assertEqual(values, {"YawGain": "1.9", "YawOffsetRadians": "0", "PitchGain": "1.6",
                                          "PitchOffsetRadians": "0", "PitchToYawGain": "0"})
                self.assertTrue(any(key == "unknown" and value == "keep"
                                    for _, key, value in document.section_entries("Calibration")))
        finally:
            if window:
                window.close()
            else:
                root.destroy()

    def test_minimum_window_separates_setup_from_diagnostics_and_keeps_save_visible(self):
        try:
            root = tk.Tk()
        except tk.TclError as error:
            self.skipTest(str(error))
        root.attributes("-alpha", 0.0)
        window = None
        try:
            with tempfile.TemporaryDirectory() as directory:
                window = SettingsWindow(root, Path(directory) / "dcs-eyes.ini", SilentTelemetry())
                width, height = root.minsize()
                root.geometry(f"{width}x{height}")
                root.update()

                def widgets(parent):
                    for child in parent.winfo_children():
                        yield child
                        yield from widgets(child)

                def bound_widget(page, variable, options):
                    return next(widget for widget in widgets(window.pages[page])
                                if isinstance(widget, options[0]) and widget.cget(options[1]) == str(variable))

                self.assertEqual(window.active_page, "Setup")
                self.assertTrue(window.bindings["Toggle"].menu.winfo_viewable())
                self.assertTrue(window.bindings["MenuRecenter"].menu.winfo_viewable())
                show_snap = bound_widget("Diagnostics", window.show_cockpit_snap, (ttk.Checkbutton, "variable"))
                self.assertFalse(show_snap.winfo_viewable())
                self.assertFalse(window.gaze_plot.winfo_viewable())
                for page in window.pages:
                    window.page_buttons[page].invoke()
                    root.update()
                    save_bottom = window.save_button.winfo_rooty() + window.save_button.winfo_height()
                    self.assertGreater(window.save_button.winfo_height(), 1)
                    self.assertLessEqual(save_bottom, root.winfo_rooty() + root.winfo_height())

                window.page_buttons["Advanced"].invoke()
                root.update()
                canvas = window.page_canvases["Advanced"]
                canvas.event_generate("<MouseWheel>", delta=-120)
                root.update()
                self.assertGreater(canvas.yview()[0], 0.0)

                canvas.yview_moveto(0)
                root.update()
                calibration = bound_widget("Advanced", window.headset_calibration["PitchToYawGain"],
                                           (ttk.Entry, "textvariable"))
                calibration.event_generate("<FocusIn>")
                root.update()
                calibration_bottom = calibration.winfo_rooty() + calibration.winfo_height()
                self.assertLessEqual(calibration_bottom, canvas.winfo_rooty() + canvas.winfo_height())

                window.page_buttons["Diagnostics"].invoke()
                root.update()
                self.assertTrue(show_snap.winfo_viewable())
                self.assertTrue(window.gaze_plot.winfo_viewable())
                self.assertFalse(window.bindings["Toggle"].menu.winfo_viewable())
                snap_label = bound_widget("Diagnostics", window.snap_status, (ttk.Label, "textvariable"))
                line_height = snap_label.winfo_reqheight()
                issue = ("The JF-17 camera is outside the recorded pilot seat bounds. "
                         "Camera relative to aircraft: forward 0.11 m, up 0.09 m, right 0.00 m.")
                window.show_sample(Sample.decode(json.dumps({**PAYLOAD, "snap_state": "unavailable",
                                                             "snap_issue": issue})))
                root.update()
                self.assertEqual(window.snap_status.get(), f"Cockpit snap · {issue}")
                self.assertGreater(snap_label.winfo_reqheight(), line_height)
                self.assertGreaterEqual(snap_label.winfo_height(), snap_label.winfo_reqheight())
        finally:
            if window:
                window.close()
            else:
                root.destroy()

    def test_chinese_interface_keeps_binding_values_and_localizes_diagnostics(self):
        try:
            root = tk.Tk()
        except tk.TclError as error:
            self.skipTest(str(error))
        root.withdraw()
        window = None
        try:
            with tempfile.TemporaryDirectory() as directory:
                config = Path(directory) / "dcs-eyes.ini"
                config.write_text(f"[Bindings]\nMenuRecenterJoystick={GUID}:3\n", encoding="ascii")
                window = SettingsWindow(root, config, SilentTelemetry(), language="zh-CN")
                self.assertEqual(window.page_title.get(), "快速设置")
                self.assertEqual(window.save_button.cget("text"), "保存更改")
                sample = Sample.decode(json.dumps({**PAYLOAD, "snap_state": "active",
                                                   "snap_control": "Landing light", "snap_candidates": 3}))
                window.update_devices(sample.devices)
                recenter = window.bindings["MenuRecenter"]
                self.assertEqual(window.selected_device(recenter), GUID)
                recenter.device.set("无")
                window.save_settings()
                self.assertEqual(SettingsFile.read(config).get("Bindings", "MenuRecenterJoystick", ""), "none")
                self.assertEqual(window.settings_status.get(), "设置已保存。")
                window.page_buttons["Diagnostics"].invoke()
                window.show_sample(sample)
                self.assertEqual(window.page_title.get(), "诊断")
                self.assertIn("已吸附到 Landing light", window.snap_status.get())
                self.assertIn("3 个候选点", window.snap_status.get())
        finally:
            if window:
                window.close()
            else:
                root.destroy()

    def test_enabled_snap_explains_missing_telemetry(self):
        try:
            root = tk.Tk()
        except tk.TclError as error:
            self.skipTest(str(error))
        root.withdraw()
        window = None
        try:
            with tempfile.TemporaryDirectory() as directory:
                config = Path(directory) / "dcs-eyes.ini"
                config.write_text("[Gaze]\nShowCockpitSnapInVr=1\n", encoding="ascii")
                window = SettingsWindow(root, config, SilentTelemetry())
                self.assertEqual(window.snap_status.get(), "Cockpit snap · Waiting for live data.")
                for view, expected in (("cockpit", "No status received from DCS Eyes."),
                                       ("menu", "Enter the cockpit to see status.")):
                    with self.subTest(view=view):
                        window.show_sample(Sample.decode(json.dumps({**PAYLOAD, "view": view})))
                        self.assertEqual(window.snap_status.get(), f"Cockpit snap · {expected}")
                window.show_cockpit_snap.set(False)
                window.cockpit_snap.set(False)
                window.save_settings()
                self.assertEqual(window.snap_status.get(), "")
        finally:
            if window:
                window.close()
            else:
                root.destroy()

    def test_window_loads_binds_previews_and_saves(self):
        try:
            root = tk.Tk()
        except tk.TclError as error:
            self.skipTest(str(error))
        root.withdraw()
        window = None
        try:
            with tempfile.TemporaryDirectory() as directory:
                path = Path(directory) / "dcs-eyes.ini"
                path.write_text("[Bindings]\nToggleJoystick=1:7\nMapViewKey=F10\nMapViewJoystick=1:2\n"
                                "CockpitViewKey=F1\nCockpitViewJoystick=1:3\n"
                                "[Gaze]\nOffsetX=0.2\nMenuDepthCorrection=1\nMenuDepthGainPerMetre=0.65\n"
                                "LoadoutMenuScaleX=1.1\nLoadoutMenuScaleY=1.2\nMapMenuScaleX=1.3\nMapMenuScaleY=1.4\n"
                                "[gaze]\nmapmenuscaley=1.5\n[Custom]\nUnknown=keep\nMapViewKey=keep\n",
                                encoding="ascii")
                telemetry = SilentTelemetry()
                window = SettingsWindow(root, path, telemetry)
                window.save_settings()
                saved = SettingsFile.read(path)
                for section, keys in (("Bindings", ("MapViewKey", "MapViewJoystick", "CockpitViewKey", "CockpitViewJoystick")),
                                      ("Gaze", ("MenuDepthCorrection", "MenuDepthGainPerMetre", "LoadoutMenuScaleX",
                                                "LoadoutMenuScaleY", "MapMenuScaleX", "MapMenuScaleY"))):
                    fields = {key for _, key, _ in saved.section_entries(section)}
                    for key in keys:
                        self.assertNotIn(key.casefold(), fields)
                        self.assertNotIn((section, key), DEFAULTS)
                self.assertEqual(saved.get("Custom", "MapViewKey", None), "keep")
                self.assertEqual(saved.get("Bindings", "ToggleJoystick", None), "1:7")
                sample = Sample.decode(json.dumps(PAYLOAD))
                window.update_devices(sample.devices)
                window.show_sample(sample)
                root.update_idletasks()
                self.assertIn("Preview only", window.activity_status.get())
                self.assertEqual(window.view_status.get(), "Gaze reference unavailable")
                self.assertEqual(window.depth_status.get(), "")
                live = {**PAYLOAD, "enabled": True, "foreground": True}
                collecting = Sample.decode(json.dumps({**live, "calibration": {"state": "collecting", "point": 4}}))
                window.show_sample(collecting)
                self.assertEqual(window.activity_status.get(), "Headset calibration · Point 4 of 9\nGaze mouse paused.")
                for state in ("saved", "failed", "cancelled", "unavailable"):
                    with self.subTest(calibration_state=state):
                        result = Sample.decode(json.dumps({**live, "calibration": {"state": state, "point": None}}))
                        window.show_sample(result)
                        self.assertEqual(window.activity_status.get(),
                                         f"Headset calibration {state}\nCursor control enabled.")
                menu = Sample.decode(json.dumps({**PAYLOAD, "view": "menu"}))
                cockpit = Sample.decode(json.dumps({**PAYLOAD, "view": "cockpit", "gaze": [1, 2]}))
                telemetry.samples = (menu,)
                root.after_cancel(window.live_job)
                window.update_live()
                self.assertIn("Menu mapping", window.view_status.get())
                self.assertIn("OpenXR tracking space", window.view_status.get())
                for mapping, label in (("surface", "Menu surface mapping"),
                                       ("projection", "Menu projection mapping"), ("legacy", "Menu angular fallback")):
                    with self.subTest(mapping=mapping):
                        active = {**PAYLOAD, "view": "menu", "menu_mapping": mapping,
                                  "depth_state": "active", "depth_metres": 1.25}
                        window.show_sample(Sample.decode(json.dumps(active)))
                        self.assertEqual(window.view_status.get(), label)
                        depth = ("Menu surface depth · 1.25 m" if mapping == "surface"
                                 else "Stereo depth is unavailable in this view.")
                        self.assertEqual(window.depth_status.get(), depth)
                miss = {**PAYLOAD, "view": "menu", "menu_mapping": "surface", "depth_state": "waiting", "target": None}
                window.show_sample(Sample.decode(json.dumps(miss)))
                self.assertEqual(window.depth_status.get(), "Waiting for gaze on the menu surface.")
                telemetry.samples = (cockpit,)
                root.after_cancel(window.live_job)
                window.update_live()
                self.assertIn("Cockpit mapping", window.view_status.get())
                self.assertIn("headset view", window.view_status.get())
                self.assertEqual(tuple(window.gaze_plot.trail), ((1, 2),))
                self.assertTrue(window.cockpit_depth_correction.get())
                self.assertFalse(window.show_depth_in_vr.get())
                self.assertTrue(window.cockpit_snap.get())
                self.assertFalse(window.show_cockpit_snap.get())
                self.assertEqual(window.cockpit_snap_degrees.get(), DEFAULTS["Gaze", "CockpitSnapDegrees"])
                window.show_sample(Sample.decode(json.dumps({**PAYLOAD, "snap_state": "active",
                                                             "snap_control": "Landing light"})))
                self.assertEqual(window.snap_status.get(), "Cockpit snap · Snapped to Landing light")
                for state, count, expected in (
                    ("ready", 255, "No cockpit control within the snap angle.\n255 candidate points"),
                    ("debug", 0, "Cursor snapping is off.\n0 candidate points"),
                    ("active", 1, "Snapped to Landing light\n1 candidate point"),
                ):
                    with self.subTest(snap_state=state):
                        window.show_sample(Sample.decode(json.dumps({**PAYLOAD, "snap_state": state,
                                                                     "snap_control": "Landing light",
                                                                     "snap_candidates": count})))
                        self.assertEqual(window.snap_status.get(), f"Cockpit snap · {expected}")
                window.show_sample(Sample.decode(json.dumps({**PAYLOAD, "snap_state": "unsupported"})))
                self.assertEqual(window.snap_status.get(),
                                 "Cockpit snap · Cockpit positions are unavailable for this aircraft.")
                for depth_state, expected in (("off", "is off"), ("menu", "unavailable in this view"),
                                              ("waiting", "Waiting for stereo depth"),
                                              ("unavailable", "Using standard gaze mapping"),
                                              ("active", "Stereo depth estimate · 1.50 m")):
                    with self.subTest(depth_state=depth_state):
                        window.show_sample(Sample.decode(json.dumps({**PAYLOAD, "depth_state": depth_state,
                                                                     "depth_metres": 1.5})))
                        self.assertIn(expected, window.depth_status.get())
                window.show_sample(None)
                self.assertEqual(window.depth_status.get(), "")
                self.assertEqual(window.snap_status.get(), "Cockpit snap · Waiting for live data.")
                self.assertEqual(window.gaze["OffsetX"].get(), "0.2")
                for key in ("OffsetY", "ScaleX", "ScaleY", "SmoothMilliseconds"):
                    self.assertEqual(window.gaze[key].get(), DEFAULTS["Gaze", key], key)
                self.assertEqual(window.bindings["Toggle"].device.get(), "Test stick [1]")
                self.assertEqual(window.bindings["MenuRecenter"].key.get(), "")
                window.bindings["LeftClick"].device.set("Test stick [1]")
                window.bindings["LeftClick"].button.set("33")
                window.save_settings()
                self.assertIn("reports 32 buttons", window.settings_status.get())
                window.bindings["LeftClick"].button.set("3")
                window.save_settings()
                result = SettingsFile.read(path)
                self.assertEqual(result.get("Bindings", "ToggleJoystick", ""), "1:7")
                self.assertEqual(result.get("Bindings", "LeftClickJoystick", ""), f"{GUID}:3")
                self.assertEqual(result.get("Gaze", "OffsetX", ""), "0.2")
                self.assertIsNone(result.get("Gaze", "ScaleX", None))
                self.assertEqual(result.get("Custom", "Unknown", ""), "keep")
                self.assertIsNone(result.get("Bindings", "MenuRecenterKey", None))
                self.assertIsNone(result.get("Gaze", "CockpitSnap", None))
                self.assertFalse(window.only_cockpit_controls.get())
                self.assertIsNone(result.get("Gaze", "OnlyCockpitControls", None))
                window.only_cockpit_controls.set(True)
                window.show_cockpit_snap.set(True)
                window.save_settings()
                self.assertEqual(SettingsFile.read(path).get("Gaze", "ShowCockpitSnapInVr", ""), "1")
                self.assertEqual(SettingsFile.read(path).get("Gaze", "OnlyCockpitControls", ""), "1")
                self.assertTrue(window.cockpit_snap.get())
                window.cockpit_snap_degrees.set("11")
                window.save_settings()
                self.assertIn("Snap angle", window.settings_status.get())
                self.assertIsNone(SettingsFile.read(path).get("Gaze", "CockpitSnapDegrees", None))
                window.cockpit_snap.set(True)
                window.cockpit_snap_degrees.set("0")
                window.save_settings()
                window.load_settings()
                self.assertTrue(window.cockpit_snap.get())
                self.assertTrue(window.only_cockpit_controls.get())
                self.assertEqual(window.cockpit_snap_degrees.get(), "0")
                self.assertTrue(window.show_cockpit_snap.get())
                window.bindings["MenuRecenter"].key.set("RWin+NumPad8")
                window.save_settings()
                window.load_settings()
                self.assertEqual(SettingsFile.read(path).get("Bindings", "MenuRecenterKey", ""), "RWin+NumPad8")
                self.assertEqual(window.bindings["MenuRecenter"].key.get(), "RWin+NumPad8")
                self.assertIsNone(result.get("Gaze", "CockpitDepthCorrection", None))
                self.assertIsNone(result.get("Gaze", "ShowCockpitDepthInVr", None))
                self.assertFalse(window.show_menu_surfaces_in_vr.get())
                self.assertIsNone(result.get("Gaze", "ShowMenuSurfacesInVr", None))
                window.bindings["MenuOverride"].key.set("F6")
                window.gaze["PauseMenuScaleY"].set("1.65")
                window.show_depth_in_vr.set(True)
                window.show_menu_surfaces_in_vr.set(True)
                window.save_settings()
                result = SettingsFile.read(path)
                self.assertEqual(result.get("Gaze", "ShowCockpitDepthInVr", ""), "1")
                self.assertEqual(result.get("Gaze", "ShowMenuSurfacesInVr", ""), "1")
                self.assertEqual(result.get("Gaze", "PauseMenuScaleY", ""), "1.65")
                self.assertEqual(result.get("Bindings", "MenuOverrideKey", ""), "F6")
                self.assertIsNone(result.get("Gaze", "CockpitDepthCorrection", None))
                window.show_depth_in_vr.set(False)
                window.show_menu_surfaces_in_vr.set(False)
                window.load_settings()
                self.assertTrue(window.show_depth_in_vr.get())
                self.assertTrue(window.show_menu_surfaces_in_vr.get())
                self.assertTrue(window.cockpit_depth_correction.get())
                window.cockpit_depth_correction.set(False)
                window.save_settings()
                result = SettingsFile.read(path)
                self.assertEqual(result.get("Gaze", "CockpitDepthCorrection", ""), "0")
                self.assertEqual(result.get("Gaze", "ShowCockpitDepthInVr", ""), "1")
                self.assertFalse(window.cockpit_depth_correction.get())
                window.show_depth_in_vr.set(False)
                window.show_menu_surfaces_in_vr.set(False)
                window.cockpit_depth_correction.set(True)
                window.save_settings()
                result = SettingsFile.read(path)
                self.assertEqual(result.get("Gaze", "ShowCockpitDepthInVr", ""), "0")
                self.assertEqual(result.get("Gaze", "ShowMenuSurfacesInVr", ""), "0")
                self.assertEqual(result.get("Gaze", "CockpitDepthCorrection", ""), "1")
                window.cockpit_depth_correction.set(False)
                window.save_settings()
                result = SettingsFile.read(path)
                self.assertEqual(result.get("Gaze", "CockpitDepthCorrection", ""), "0")
                self.assertEqual(result.get("Custom", "Unknown", ""), "keep")
        finally:
            if window is None:
                root.destroy()
            else:
                window.close()

    def test_recording_only_updates_selected_binding_until_save(self):
        try:
            root = tk.Tk()
        except tk.TclError as error:
            self.skipTest(str(error))
        root.withdraw()
        window = None
        try:
            with tempfile.TemporaryDirectory() as directory:
                path = Path(directory) / "dcs-eyes.ini"
                initial = b"[Bindings]\nToggleJoystick=1:7\n[Custom]\nUnknown=keep\n"
                path.write_bytes(initial)
                telemetry = SilentTelemetry()
                window = SettingsWindow(root, path, telemetry)
                root.update_idletasks()
                window.update_devices(Sample.decode(json.dumps(PAYLOAD)).devices)
                window.set_recording_available(True)
                window.record_button("Toggle")
                identifier = window.recording_request.id
                self.assertEqual(telemetry.commands[-1], ("record", identifier))
                self.assertEqual(window.bindings["Toggle"].record.cget("text"), "Cancel")
                self.assertTrue(window.bindings["RightClick"].record.instate(["disabled"]))
                window.handle_recording(Sample.decode(recording_sample(identifier, "listening")).recording)
                self.assertIn("Press a joystick button", window.recording_status.get())
                stale = identifier + 1 if identifier < 0xFFFFFFFF else 1
                window.handle_recording(Sample.decode(recording_sample(stale)).recording)
                self.assertEqual(window.bindings["Toggle"].button.get(), "7")
                window.handle_recording(Sample.decode(recording_sample(identifier)).recording)
                self.assertIsNone(window.recording_request)
                self.assertEqual(window.form_values()["Bindings", "ToggleJoystick"], (GUID, "4"))
                self.assertEqual(window.form_values()["Bindings", "RightClickJoystick"], ("none", "1"))
                self.assertEqual(path.read_bytes(), initial)

                window.record_button("MenuRecenter")
                recenter = window.recording_request.id
                self.assertEqual(telemetry.commands[-1], ("record", recenter))
                window.handle_recording(Sample.decode(recording_sample(recenter, button=6)).recording)
                self.assertEqual(window.form_values()["Bindings", "MenuRecenterJoystick"], (GUID, "6"))
                self.assertEqual(path.read_bytes(), initial)

                window.record_button("RightClick")
                cancelled = window.recording_request.id
                window.record_button("RightClick")
                self.assertEqual(telemetry.commands[-1], ("cancel", cancelled))
                window.handle_recording(Sample.decode(recording_sample(cancelled)).recording)
                self.assertEqual(window.form_values()["Bindings", "RightClickJoystick"], ("none", "1"))

                window.record_button("LeftClick")
                disconnected = window.recording_request.id
                window.set_recording_available(False)
                self.assertIn("disconnected", window.recording_status.get())
                window.handle_recording(Sample.decode(recording_sample(disconnected)).recording)
                self.assertEqual(window.form_values()["Bindings", "LeftClickJoystick"], ("none", "1"))

                window.save_settings()
                result = SettingsFile.read(path)
                self.assertEqual(result.get("Bindings", "ToggleJoystick", ""), f"{GUID}:4")
                self.assertEqual(result.get("Bindings", "MenuRecenterJoystick", ""), f"{GUID}:6")
                self.assertEqual(result.get("Custom", "Unknown", ""), "keep")
        finally:
            if window is None:
                root.destroy()
            else:
                window.close()


if __name__ == "__main__":
    unittest.main()
