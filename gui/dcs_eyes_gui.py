"""Edit DCS Eyes settings and display its live OpenXR telemetry."""

import argparse
import codecs
from collections import deque
from contextlib import contextmanager
import ctypes
from ctypes import wintypes
from dataclasses import dataclass
import json
import locale
import math
import os
from pathlib import Path
from queue import Empty, SimpleQueue
import re
import secrets
import socket
import sys
import tempfile
import threading
import time
import tkinter as tk
from tkinter import filedialog, font as tkfont, messagebox, simpledialog, ttk
from typing import Optional

from deployment import Deployment, Layer, SETTINGS, bundled_tk_libraries, registered_layers, hook_status
from localization import LANGUAGES, Translator, system_language
from settings_defaults import defaults_path, ini_value, load_defaults
import cockpit_config


ACTIONS = (
    ("Gaze control", "Toggle"),
    ("Left click", "LeftClick"),
    ("Right click", "RightClick"),
    ("Recenter VR menus", "MenuRecenter"),
    ("Menu mapping override", "MenuOverride"),
)
SETUP_ACTIONS = ACTIONS[:4]
GAZE_FIELDS = (
    ("Smoothing (ms)", "SmoothMilliseconds", 0.0, 1000.0),
    ("Horizontal offset", "OffsetX", -1.0, 1.0),
    ("Vertical offset", "OffsetY", -1.0, 1.0),
    ("Horizontal scale", "ScaleX", 0.01, 10.0),
    ("Vertical scale", "ScaleY", 0.01, 10.0),
    ("Snap X gain", "CockpitSnapGainX", 0.01, 10.0),
    ("Snap Y gain", "CockpitSnapGainY", 0.01, 10.0),
    ("Head drag gain", "HeadDragGain", 0.01, 10.0),
    ("Head scroll gain", "HeadScrollGain", 0.01, 120.0),
)
PAUSE_MENU_FIELDS = (
    ("Pause menu X scale", "PauseMenuScaleX", 0.1, 10.0),
    ("Pause menu Y scale", "PauseMenuScaleY", 0.1, 10.0),
)
RETIRED_SETTINGS = {
    "Bindings": ("MapViewKey", "MapViewJoystick", "CockpitViewKey", "CockpitViewJoystick"),
    "Gaze": ("LoadoutMenuScaleX", "LoadoutMenuScaleY", "MapMenuScaleX", "MapMenuScaleY",
             "MenuDepthCorrection", "MenuDepthGainPerMetre"),
}
CALIBRATION_SECTION = "Calibration"
LEGACY_CALIBRATION = "dcs-eyes-calibration.ini"
CALIBRATION_FIELDS = (
    ("Yaw gain", "YawGain", "1", 0.4, 2.5, "×"),
    ("Yaw offset", "YawOffsetRadians", "0", -0.45, 0.45, "rad"),
    ("Pitch gain", "PitchGain", "1", 0.4, 2.5, "×"),
    ("Pitch offset", "PitchOffsetRadians", "0", -0.45, 0.45, "rad"),
    ("Pitch-to-yaw gain", "PitchToYawGain", "0", -0.10, 0.10, "rad/rad"),
)
CALIBRATION_KEYS = {"version"} | {key.casefold() for _, key, *_ in CALIBRATION_FIELDS}
COCKPIT_DEPTH_SETTING = ("Gaze", "CockpitDepthCorrection")
SHOW_COCKPIT_DEPTH_SETTING = ("Gaze", "ShowCockpitDepthInVr")
SHOW_MENU_SURFACES_SETTING = ("Gaze", "ShowMenuSurfacesInVr")
SHOW_GAZE_TARGET_SETTING = ("Gaze", "ShowGazeTargetInVr")
MENU_OVERRIDE_TOGGLE_SETTING = ("Gaze", "MenuOverrideToggle")
COCKPIT_SNAP_SETTING = ("Gaze", "CockpitSnap")
ONLY_COCKPIT_CONTROLS_SETTING = ("Gaze", "OnlyCockpitControls")
COCKPIT_SNAP_DEGREES_SETTING = ("Gaze", "CockpitSnapDegrees")
SHOW_COCKPIT_SNAP_SETTING = ("Gaze", "ShowCockpitSnapInVr")
DEFAULTS = {
    (section, key): ini_value(value)
    for section, settings in load_defaults(defaults_path()).items()
    for key, value in settings.items()
}
HEADER = re.compile(r"^\s*\[([^\]\r\n]+)\]\s*(?:[;#].*)?$")
GUID = r"\{[0-9A-F]{8}-[0-9A-F]{4}-[0-9A-F]{4}-[0-9A-F]{4}-[0-9A-F]{12}\}"
DEVICE_LOG = re.compile(rf"^DirectInput joystick (\d+) ({GUID}) (.+)$", re.IGNORECASE)
LAYER_LOG_PREFIX = re.compile(r"^\[[^\]]+\] \[DCS Eyes [^\]]+\] ")
NAMED_KEYS = set(
    "INSERT DELETE HOME END PAGEUP PAGEDOWN SPACE TAB ENTER BACKSPACE ESCAPE APOSTROPHE "
    "LEFT RIGHT UP DOWN LSHIFT RSHIFT LCTRL RCTRL LALT RALT".split()
)
MODIFIERS = {"CTRL", "ALT", "LALT", "RALT", "SHIFT", "WIN", "LWIN", "RWIN"}
MODIFIER_KEYSYMS = {
    "Shift_L": "LShift", "Shift_R": "RShift", "Control_L": "LCtrl", "Control_R": "RCtrl",
    "Alt_L": "LAlt", "Alt_R": "RAlt", "Meta_L": "LAlt", "Meta_R": "RAlt",
}
MODIFIER_CODES = {0x10, 0x11, 0x12, 0x5B, 0x5C, *range(0xA0, 0xA6)}
SHORTCUT_KEYS = {
    0x08: "Backspace", 0x09: "Tab", 0x0D: "Enter", 0x1B: "Escape", 0x20: "Space", 0xDE: "Apostrophe",
    0x21: "PageUp", 0x22: "PageDown", 0x23: "End", 0x24: "Home", 0x25: "Left",
    0x26: "Up", 0x27: "Right", 0x28: "Down", 0x2D: "Insert", 0x2E: "Delete",
}
HOST = "127.0.0.1"
PORT = 47865
MAX_LINE = 64 * 1024
MAX_RECORD_ID = 0xFFFFFFFF
RECORD_GRACE_SECONDS = 15
SETTINGS_MUTEX = r"Local\DcsEyes.Settings"
PAGE_BACKGROUND = "#f2f5fa"
SURFACE = "#ffffff"
INK = "#17243b"
MUTED_INK = "#53637b"
LINE = "#dbe3ee"
ACCENT = "#2459cc"
SIDEBAR = "#142138"
EMBER = "#c25e22"
EMBER_BACKGROUND = "#fff3e7"


@contextmanager
def settings_mutex(wait_ms=2000):
    if os.name != "nt":
        yield
        return
    kernel = ctypes.WinDLL("kernel32", use_last_error=True)
    kernel.CreateMutexW.argtypes = (wintypes.LPVOID, wintypes.BOOL, wintypes.LPCWSTR)
    kernel.CreateMutexW.restype = wintypes.HANDLE
    kernel.WaitForSingleObject.argtypes = (wintypes.HANDLE, wintypes.DWORD)
    kernel.WaitForSingleObject.restype = wintypes.DWORD
    kernel.ReleaseMutex.argtypes = (wintypes.HANDLE,)
    kernel.ReleaseMutex.restype = wintypes.BOOL
    kernel.CloseHandle.argtypes = (wintypes.HANDLE,)
    kernel.CloseHandle.restype = wintypes.BOOL

    handle = kernel.CreateMutexW(None, False, SETTINGS_MUTEX)
    if not handle:
        raise ctypes.WinError(ctypes.get_last_error())
    try:
        acquired = kernel.WaitForSingleObject(handle, wait_ms)
        if acquired == 0x102:  # WAIT_TIMEOUT
            raise TimeoutError("DCS Eyes settings are busy. Try again.")
        if acquired not in (0, 0x80):  # WAIT_OBJECT_0, WAIT_ABANDONED
            raise ctypes.WinError(ctypes.get_last_error())
        try:
            yield
        finally:
            kernel.ReleaseMutex(handle)
    finally:
        kernel.CloseHandle(handle)


class SettingsFile:
    def __init__(self, content=b"", exists=False):
        self.exists = exists
        self.bom = b""
        if content.startswith(codecs.BOM_UTF8):
            self.encoding, self.bom = "utf-8", codecs.BOM_UTF8
        elif content.startswith(codecs.BOM_UTF32_LE):
            self.encoding, self.bom = "utf-32-le", codecs.BOM_UTF32_LE
        elif content.startswith(codecs.BOM_UTF32_BE):
            self.encoding, self.bom = "utf-32-be", codecs.BOM_UTF32_BE
        elif content.startswith(codecs.BOM_UTF16_LE):
            self.encoding, self.bom = "utf-16-le", codecs.BOM_UTF16_LE
        elif content.startswith(codecs.BOM_UTF16_BE):
            self.encoding, self.bom = "utf-16-be", codecs.BOM_UTF16_BE
        else:
            self.encoding = locale.getpreferredencoding(False)
        source = content[len(self.bom):].decode(self.encoding, errors="surrogateescape")
        self.newline = "\r\n" if not source or "\r\n" in source else "\n"
        self.lines = source.splitlines(keepends=True)

    @classmethod
    def read(cls, path):
        try:
            return cls(path.read_bytes(), exists=True)
        except FileNotFoundError:
            return cls()

    def _indices(self, section, key):
        start, end, match = None, len(self.lines), None
        for index, line in enumerate(self.lines):
            text = line.rstrip("\r\n")
            header = HEADER.fullmatch(text)
            if header:
                if start is not None:
                    end = index
                    break
                if header[1].strip().casefold() == section.casefold():
                    start = index
            elif start is not None and not text.lstrip().startswith((";", "#")):
                name, separator, _ = text.partition("=")
                if separator and name.strip().casefold() == key.casefold() and match is None:
                    match = index
        return start, end, match

    def get(self, section, key, default):
        _, _, match = self._indices(section, key)
        if match is None:
            return default
        value = self.lines[match].partition("=")[2].strip()
        if len(value) >= 2 and value[0] in "\"'" and value[-1] == value[0]:
            return value[1:-1]
        return value

    def has_section(self, section):
        start, _, _ = self._indices(section, "")
        return start is not None

    def section_entries(self, section):
        active = False
        for index, line in enumerate(self.lines):
            text = line.strip()
            header = HEADER.fullmatch(text)
            if header:
                active = header[1].strip().casefold() == section.casefold()
            elif active and not text.startswith((";", "#")):
                key, separator, value = text.partition("=")
                if separator:
                    yield index, key.strip().casefold(), value

    def remove_fields(self, section, fields):
        keys = {key.casefold() for key in fields}
        indices = [index for index, key, _ in self.section_entries(section) if key in keys]
        for index in reversed(indices):
            del self.lines[index]
        return len(indices)

    def replace_fields(self, section, fields):
        self.remove_fields(section, fields)
        for key, value in fields.items():
            self.set(section, key, value)

    def set(self, section, key, value):
        start, end, match = self._indices(section, key)
        if match is not None:
            line = self.lines[match]
            header, separator, old = line.partition("=")
            suffix = old[len(old.rstrip("\r\n")):]
            prefix = old[:len(old) - len(old.lstrip(" \t"))]
            self.lines[match] = f"{header}{separator}{prefix}{value}{suffix}"
            return
        if start is None:
            if self.lines:
                self._end_line(len(self.lines) - 1)
                if self.lines[-1].strip():
                    self.lines.append(self.newline)
            self.lines.extend((f"[{section}]{self.newline}", f"{key}={value}{self.newline}"))
            return
        while end > start + 1 and not self.lines[end - 1].strip():
            end -= 1
        self._end_line(end - 1)
        self.lines.insert(end, f"{key}={value}{self.newline}")

    def _end_line(self, index):
        if not self.lines[index].endswith(("\r", "\n")):
            self.lines[index] += self.newline

    def save(self, path):
        content = self.bom + "".join(self.lines).encode(self.encoding, errors="surrogateescape")
        path.parent.mkdir(parents=True, exist_ok=True)
        temporary_path = None
        try:
            with tempfile.NamedTemporaryFile(dir=path.parent, prefix=".dcs-eyes-", delete=False) as temporary:
                temporary_path = Path(temporary.name)
                temporary.write(content)
                temporary.flush()
                os.fsync(temporary.fileno())
            temporary_path.replace(path)
        finally:
            if temporary_path is not None:
                temporary_path.unlink(missing_ok=True)


def reset_configuration(config, installed):
    with settings_mutex():
        if not installed and not config.parent.exists():
            return
        config.parent.mkdir(parents=True, exist_ok=True)
        custom = config.parent / cockpit_config.CUSTOM
        if custom.resolve() != config.parent.resolve() / custom.name:
            raise OSError(f"The aircraft maps folder points outside the settings folder: {custom}")
        files = [config.with_name(LEGACY_CALIBRATION), *custom.glob("*.json")]
        if not installed:
            files.append(config)
        stage = Path(tempfile.mkdtemp(dir=config.parent, prefix=".dcs-eyes-reset-"))
        moved = []
        try:
            for index, path in enumerate(files):
                if path.is_file() or path.is_symlink():
                    backup = stage / str(index)
                    path.replace(backup)
                    moved.append((path, backup))
            if installed:
                defaults = SettingsFile()
                for pair, value in DEFAULTS.items():
                    defaults.set(*pair, value)
                defaults.save(config)
        except OSError:
            for path, backup in reversed(moved):
                backup.replace(path)
            stage.rmdir()
            raise
        else:
            for _, backup in moved:
                backup.unlink()
            stage.rmdir()


def validate_keyboard(text):
    value = text.strip()
    if not value or value.casefold() == "none":
        return "none"
    *modifiers, key = value.upper().split("+")
    if any(modifier not in MODIFIERS for modifier in modifiers) or len(set(modifiers)) != len(modifiers):
        raise ValueError("Use Ctrl, Alt, LAlt, RAlt, Shift, Win, LWin, or RWin once per modifier.")
    if key in NAMED_KEYS or re.fullmatch(r"[A-Z0-9]|NUMPAD[0-9]", key):
        return value
    if re.fullmatch(r"F[0-9]+", key) and 1 <= int(key[1:]) <= 24:
        return value
    if re.fullmatch(r"0X[0-9A-F]+", key):
        code = int(key[2:], 16)
        if 0 <= code <= 0xFE and (code or not modifiers):
            return value if code else "none"
    raise ValueError("Use a key such as F8, Ctrl+Alt+F8, LWin+C, NumPad5, or none.")


def validate_joystick(device, button):
    device = device.strip()
    if not device or device.casefold() == "none":
        return "none"
    if not (re.fullmatch(GUID, device, re.IGNORECASE) or re.fullmatch(r"[0-9]{1,3}", device)):
        raise ValueError("Select a device or enter its index or instance GUID.")
    if not re.fullmatch(r"[0-9]{1,3}", button.strip()) or not 1 <= int(button) <= 128:
        raise ValueError("Use a joystick button from 1 to 128.")
    return f"{device}:{int(button)}"


def shortcut_key(code):
    if 0x30 <= code <= 0x39 or 0x41 <= code <= 0x5A:
        return chr(code)
    if 0x60 <= code <= 0x69:
        return f"NumPad{code - 0x60}"
    if 0x70 <= code <= 0x87:
        return f"F{code - 0x70 + 1}"
    return SHORTCUT_KEYS.get(code, f"0x{code:02X}")


def held_shortcut_modifiers():
    get_key_state = ctypes.windll.user32.GetKeyState
    return [label for code, label in ((0x11, "Ctrl"), (0x12, "Alt"), (0x10, "Shift"),
                                    (0x5B, "LWin"), (0x5C, "RWin")) if get_key_state(code) & 0x8000]


def validate_gaze(value, low, high, translate=Translator("en-US")):
    value = value.strip()
    if re.fullmatch(r"[+-]?(?:[0-9]+(?:\.[0-9]*)?|\.[0-9]+)(?:[eE][+-]?[0-9]+)?", value):
        number = float(value)
        if math.isfinite(number) and low <= number <= high:
            return value
    raise ValueError(translate("Enter a number from {low:g} to {high:g}.", low=low, high=high))


def setting_enabled(value):
    try:
        return float(validate_gaze(value, 0.0, 1.0)) == 1.0
    except ValueError:
        return False


def read_headset_calibration(document, path, translate=Translator("en-US")):
    legacy = not document.has_section(CALIBRATION_SECTION)
    if legacy:
        try:
            document = SettingsFile.read(path.with_name(LEGACY_CALIBRATION))
        except (OSError, UnicodeError) as error:
            values = {key: default for _, key, default, *_ in CALIBRATION_FIELDS}
            return values, False, translate("Could not read legacy headset calibration. {error}", error=error)
    entries = {}
    duplicate = False
    for _, key, value in document.section_entries(CALIBRATION_SECTION):
        if key in CALIBRATION_KEYS:
            value = re.split(r"[;#]", value, maxsplit=1)[0].strip()
            if len(value) >= 2 and value[0] in "\"'" and value[-1] == value[0]:
                value = value[1:-1]
            duplicate = duplicate or key in entries
            entries.setdefault(key, value)
    values = {}
    valid = not duplicate and entries.get("version") == "1"
    for _, key, default, low, high, _ in CALIBRATION_FIELDS:
        value = entries.get(key.casefold())
        if value is None:
            valid = valid and key == "PitchToYawGain"
            value = default
        try:
            validate_gaze(value, low, high)
        except ValueError:
            # A native float exactly at a range limit can serialize just outside it.
            try:
                number = float(validate_gaze(value, -math.inf, math.inf))
            except ValueError:
                number = math.nan
            if (math.isfinite(number) and
                    ctypes.c_float(low).value <= ctypes.c_float(number).value <= ctypes.c_float(high).value):
                value = f"{min(high, max(low, number)):g}"
            else:
                valid = False
        values[key] = value
    if valid:
        status = "Loaded from the legacy calibration file." if legacy else "Headset calibration saved."
        return values, True, translate(status)
    if document.has_section(CALIBRATION_SECTION):
        return values, False, translate("Stored calibration is incomplete or invalid. Check the values before saving.")
    return values, False, translate("No saved headset calibration. Showing defaults.")


@dataclass(frozen=True)
class Device:
    index: str
    guid: str
    name: str
    buttons: Optional[int] = None

    @property
    def label(self):
        return f"{self.name} [{self.index}]"

    @classmethod
    def decode(cls, fields):
        if not isinstance(fields, dict):
            return None
        index, guid, name, buttons = (fields.get(key) for key in ("index", "guid", "name", "buttons"))
        if (type(index) is int and 0 <= index <= 999 and isinstance(guid, str) and
                re.fullmatch(GUID, guid, re.IGNORECASE) and isinstance(name, str)):
            count = buttons if type(buttons) is int and 1 <= buttons <= 128 else None
            return cls(str(index), guid, name, count)
        return None


def read_devices(log_path):
    devices = {}
    try:
        with log_path.open("rb") as log:
            log.seek(max(0, log.seek(0, os.SEEK_END) - 256 * 1024))
            for line in log.read().decode("utf-8", errors="replace").splitlines():
                line = LAYER_LOG_PREFIX.sub("", line, count=1)
                if line == "No DirectInput joysticks found":
                    devices.clear()
                elif match := DEVICE_LOG.fullmatch(line):
                    index, guid, name = match.groups()
                    if index == "0":
                        devices.clear()
                    devices[index] = Device(index, guid, name)
    except OSError:
        pass
    return tuple(devices.values())


def vector(data, count):
    if not isinstance(data, (tuple, list)) or len(data) != count:
        return None
    if not all(isinstance(value, (int, float)) and not isinstance(value, bool) and math.isfinite(value)
               for value in data):
        return None
    return tuple(data)


@dataclass(frozen=True)
class Recording:
    id: int
    status: str
    device: Optional[Device]
    button: Optional[int]

    @classmethod
    def decode(cls, fields):
        if not isinstance(fields, dict):
            return None
        identifier, status, button = (fields.get(key) for key in ("id", "status", "button"))
        if type(identifier) is not int or not 1 <= identifier <= MAX_RECORD_ID:
            return None
        if status == "captured":
            device = Device.decode(fields.get("device"))
            if device is None or type(button) is not int or not 1 <= button <= (device.buttons or 128):
                return None
            return cls(identifier, status, device, button)
        if status in ("listening", "cancelled", "unavailable", "timeout"):
            return cls(identifier, status, None, None)
        return None


@dataclass(frozen=True)
class Calibration:
    state: str
    point: Optional[int]

    @classmethod
    def decode(cls, fields):
        if not isinstance(fields, dict):
            return None
        state, point = fields.get("state"), fields.get("point")
        if state not in ("collecting", "saved", "failed", "cancelled", "unavailable"):
            return None
        if point is not None and (type(point) is not int or not 1 <= point <= 9):
            return None
        return cls(state, point)


@dataclass(frozen=True)
class Sample:
    gaze: Optional[tuple]
    target: Optional[tuple]
    cursor: Optional[tuple]
    enabled: bool
    xr_focused: bool
    foreground: bool
    status: str
    devices: tuple
    recording_supported: bool
    recording: Optional[Recording]
    view: Optional[str] = None
    calibration: Optional[Calibration] = None
    depth_state: Optional[str] = None
    depth_metres: Optional[float] = None
    menu_mapping: Optional[str] = None
    snap_state: Optional[str] = None
    snap_control: Optional[str] = None
    snap_issue: Optional[str] = None
    snap_candidates: Optional[int] = None
    config_path: Optional[str] = None
    plugin_version: Optional[str] = None
    eye_gaze_interaction: Optional[str] = None

    @classmethod
    def decode(cls, data):
        fields = json.loads(data)
        if not isinstance(fields, dict) or fields.get("version") != 1 or fields.get("type") != "snapshot":
            raise ValueError("Unrecognized telemetry message.")
        devices = tuple(device for item in fields.get("devices", ()) if (device := Device.decode(item)) is not None)
        view = fields.get("view")
        menu_mapping = fields.get("menu_mapping")
        if menu_mapping not in ("surface", "projection", "legacy", "pause", "panel"):
            menu_mapping = None
        eye_gaze = fields.get("eye_gaze_interaction")
        if eye_gaze not in ("not_detected", "unavailable", "waiting", "available"):
            eye_gaze = None
        depth_state = fields.get("depth_state")
        if depth_state not in ("off", "menu", "waiting", "unavailable", "active"):
            depth_state = None
        if view == "menu" and menu_mapping != "surface" and depth_state in ("waiting", "unavailable", "active"):
            depth_state = "menu"
        depth_metres = None
        distance = fields.get("depth_metres")
        if depth_state == "active" and type(distance) in (float, int):
            try:
                distance = float(distance)
            except OverflowError:
                distance = 0.0
            if math.isfinite(distance) and distance > 0.0:
                depth_metres = distance
        snap_state = fields.get("snap_state")
        if snap_state not in ("waiting", "registering", "unsupported", "unavailable", "ready", "debug", "active"):
            snap_state = None
        snap_control = fields.get("snap_control")
        if snap_state != "active" or not isinstance(snap_control, str):
            snap_control = None
        snap_issue = fields.get("snap_issue")
        if snap_state not in ("waiting", "unsupported", "unavailable") or not isinstance(snap_issue, str):
            snap_issue = None
        else:
            snap_issue = snap_issue.strip() or None
        snap_candidates = fields.get("snap_candidates")
        if snap_state not in ("ready", "debug", "active") or type(snap_candidates) is not int or snap_candidates < 0:
            snap_candidates = None
        return cls(vector(fields.get("gaze"), 2), vector(fields.get("target"), 2),
                   vector(fields.get("cursor"), 2), fields.get("enabled") is True,
                   fields.get("xr_focused") is True, fields.get("foreground") is True,
                   str(fields.get("status", "waiting")), devices, "recording" in fields,
                   Recording.decode(fields.get("recording")), view if view in ("menu", "cockpit") else None,
                   Calibration.decode(fields.get("calibration")), depth_state, depth_metres, menu_mapping,
                   snap_state, snap_control, snap_issue, snap_candidates,
                   fields.get("config_path") if isinstance(fields.get("config_path"), str) else None,
                   fields.get("plugin_version") if isinstance(fields.get("plugin_version"), str) else None,
                   eye_gaze)


class Telemetry:
    def __init__(self, port=PORT):
        self.port = port
        self.lock = threading.Lock()
        self.stopped = threading.Event()
        self.samples = deque(maxlen=90)
        self.commands = deque()
        self.status = "Waiting for DCS Eyes"
        self.worker = threading.Thread(target=self._run, name="DCS Eyes telemetry", daemon=True)

    def start(self):
        self.worker.start()

    def close(self):
        self.stopped.set()

    def snapshot(self):
        with self.lock:
            samples = tuple(self.samples)
            self.samples.clear()
            return self.status, samples

    def recording_command(self, command, identifier):
        if command not in ("record", "cancel") or type(identifier) is not int or not 1 <= identifier <= MAX_RECORD_ID:
            raise ValueError("Invalid recording command.")
        with self.lock:
            if self.status != "Connected" or self.stopped.is_set():
                return False
            self.commands.append(f"{command} {identifier}\n".encode("ascii"))
            return True

    def _set_status(self, status):
        with self.lock:
            self.status = status
            if status != "Connected":
                self.samples.clear()
                self.commands.clear()

    def _run(self):
        while not self.stopped.is_set():
            try:
                with socket.create_connection((HOST, self.port), timeout=0.5) as connection:
                    connection.settimeout(0.1)
                    self._set_status("Connected")
                    self._receive(connection)
            except (OSError, ValueError):
                pass
            self._set_status("Waiting for DCS Eyes")
            self.stopped.wait(0.75)

    def _receive(self, connection):
        buffer = bytearray()
        while not self.stopped.is_set():
            with self.lock:
                commands = b"".join(self.commands)
                self.commands.clear()
            if commands:
                connection.sendall(commands)
            try:
                received = connection.recv(4096)
            except socket.timeout:
                continue
            if not received:
                return
            buffer.extend(received)
            while (newline := buffer.find(b"\n")) >= 0:
                if newline > MAX_LINE:
                    raise ValueError("Telemetry line exceeded its limit.")
                line = bytes(buffer[:newline])
                del buffer[:newline + 1]
                try:
                    sample = Sample.decode(line)
                except (ValueError, TypeError, OverflowError, RecursionError):
                    continue
                with self.lock:
                    self.samples.append(sample)
            if len(buffer) > MAX_LINE:
                raise ValueError("Telemetry line exceeded its limit.")


class Plot(tk.Canvas):
    def __init__(self, parent, gaze=False):
        super().__init__(parent, width=270, height=185, background="#f7f9fd", highlightthickness=0)
        self.gaze = gaze
        self.trail = deque(maxlen=20)
        self.target = None
        self.bind("<Configure>", self.redraw)

    def add(self, position, target=None):
        self.target = target
        if position is None:
            self.trail.clear()
        elif not self.trail or position != self.trail[-1]:
            self.trail.append(position)

    def redraw(self, _event=None):
        self.delete("all")
        width = self.winfo_width()
        height = self.winfo_height()
        left, top, right, bottom = 44, 18, width - 18, height - 24
        if right <= left or bottom <= top:
            return
        self.create_rectangle(left, top, right, bottom, fill=SURFACE, outline=LINE)
        for fraction in (0.25, 0.5, 0.75):
            x = left + fraction * (right - left)
            y = top + fraction * (bottom - top)
            shade = "#aab9cb" if fraction == 0.5 else "#e5ebf2"
            self.create_line(x, top, x, bottom, fill=shade)
            self.create_line(left, y, right, y, fill=shade)
        short_font = "TkSmallCaptionFont"
        if self.gaze:
            self.create_text(left, bottom + 10, text="−60°", anchor="w", font=short_font, fill="#41566d")
            self.create_text(right, bottom + 10, text="60°", anchor="e", font=short_font, fill="#41566d")
            self.create_text(left - 4, top, text="60°", anchor="e", font=short_font, fill="#41566d")
            self.create_text(left - 4, bottom, text="−60°", anchor="e", font=short_font, fill="#41566d")
        else:
            self.create_text(left, bottom + 10, text="0%", anchor="w", font=short_font, fill="#41566d")
            self.create_text(right, bottom + 10, text="100%", anchor="e", font=short_font, fill="#41566d")
            self.create_text(left - 4, top, text="0%", anchor="e", font=short_font, fill="#41566d")
            self.create_text(left - 4, bottom, text="100%", anchor="e", font=short_font, fill="#41566d")

        def point(position):
            x, y = position
            if self.gaze:
                x, y = 0.5 + x / 120, 0.5 - y / 120
            return (left + min(1, max(0, x)) * (right - left),
                    top + min(1, max(0, y)) * (bottom - top))

        points = [point(position) for position in self.trail]
        if len(points) > 1:
            self.create_line(*[value for pair in points for value in pair], fill="#91b7e9", width=2)
        if self.target is not None:
            x, y = point(self.target)
            self.create_oval(x - 7, y - 7, x + 7, y + 7, outline="#26578a", width=2)
        if points:
            x, y = points[-1]
            self.create_oval(x - 4, y - 4, x + 4, y + 4, fill=ACCENT, outline=ACCENT)


@dataclass
class BindingControls:
    key: tk.StringVar
    device: tk.StringVar
    button: tk.StringVar
    menu: ttk.Combobox
    spin: ttk.Spinbox
    record: ttk.Button
    row: tk.Frame
    label: ttk.Label
    required: bool
    device_key: str = "none"
    device_label: str = "None"


@dataclass(frozen=True)
class RecordingRequest:
    id: int
    action: str
    deadline: float


class CockpitWindow:
    def __init__(self, parent, directory, translate):
        self.tr = translate
        self.root = tk.Toplevel(parent)
        self.root.title(self.tr("Cockpit configurations"))
        self.root.geometry("740x430")
        self.directory = directory
        self.dcs = cockpit_config.export_cockpit.default_dcs_folder()
        self.entries = []
        self.files = None
        self.status = tk.StringVar(value=self.tr("Import a cockpit JSON file or export an installed aircraft module."))
        self.automatic_status = tk.StringVar()
        self.results = SimpleQueue()

        frame = ttk.Frame(self.root, padding=12)
        frame.pack(fill="both", expand=True)
        frame.rowconfigure(0, weight=1)
        frame.columnconfigure(0, weight=1)
        self.table = ttk.Treeview(frame, columns=("aircraft", "module", "controls", "source"), show="headings",
                                  selectmode="browse")
        for key, label, width in (("aircraft", "DCS unit type", 195), ("module", "Module", 165),
                                  ("controls", "Controls", 70), ("source", "File", 100)):
            self.table.heading(key, text=self.tr(label))
            self.table.column(key, width=width)
        scrollbar = ttk.Scrollbar(frame, orient="vertical", command=self.table.yview)
        self.table.configure(yscrollcommand=scrollbar.set)
        self.table.grid(row=0, column=0, sticky="nsew")
        scrollbar.grid(row=0, column=1, sticky="ns")
        buttons = ttk.Frame(frame)
        buttons.grid(row=1, column=0, columnspan=2, sticky="w", pady=(8, 4))
        self.import_button = ttk.Button(buttons, text=self.tr("Load or update JSON…"), command=self.import_file)
        self.import_button.pack(side="left", padx=(0, 6))
        ttk.Button(buttons, text=self.tr("Save selected JSON as…"), command=self.save_file).pack(side="left", padx=(0, 6))
        self.export_button = ttk.Button(buttons, text=self.tr("Export DCS module…"), command=self.export_module)
        self.export_button.pack(side="left", padx=(0, 6))
        self.delete_button = ttk.Button(buttons, text=self.tr("Delete selected JSON…"), command=self.delete_file,
                                        state="disabled")
        self.delete_button.pack(side="left")
        self.table.bind("<<TreeviewSelect>>", self.update_delete_button)
        ttk.Label(frame, textvariable=self.status, wraplength=690).grid(row=2, column=0, sticky="w")
        ttk.Label(frame, textvariable=self.automatic_status, wraplength=690).grid(row=3, column=0, sticky="w")
        ttk.Label(frame, text=str(directory / cockpit_config.CUSTOM), wraplength=690).grid(row=4, column=0, sticky="w")
        self.root.protocol("WM_DELETE_WINDOW", self.close)
        self.poll()

    def close(self):
        self.root.after_cancel(self.job)
        self.root.destroy()

    def selected_entry(self):
        selected = next(iter(self.table.selection()), None)
        return next((entry for entry in self.entries if entry.unit_type == selected), None)

    def update_delete_button(self, _event=None):
        entry = self.selected_entry()
        enabled = entry is not None and entry.custom and not self.export_button.instate(["disabled"])
        self.delete_button.state(["!disabled" if enabled else "disabled"])

    def refresh_entries(self):
        try:
            files = tuple((path, path.stat().st_mtime_ns, path.stat().st_size)
                          for folder in (cockpit_config.DEFAULTS, cockpit_config.CUSTOM)
                          for path in sorted((self.directory / folder).glob("*.json")))
            if files == self.files:
                return
            entries = cockpit_config.list_cockpits(self.directory)
        except FileNotFoundError:
            return
        except OSError as error:
            self.status.set(str(error))
            return
        selected = next(iter(self.table.selection()), "")
        self.entries = entries
        for item in self.table.get_children():
            self.table.delete(item)
        for entry in entries:
            self.table.insert("", "end", iid=entry.unit_type, values=(
                entry.unit_type, entry.module, entry.controls, self.tr("Custom" if entry.custom else "Bundled")))
        if selected and self.table.exists(selected):
            self.table.selection_set(selected)
        self.files = files
        self.update_delete_button()

    def poll(self):
        try:
            error, message = self.results.get_nowait()
        except Empty:
            pass
        else:
            self.export_button.state(["!disabled"])
            self.import_button.state(["!disabled"])
            self.update_delete_button()
            self.status.set(message if not error else self.tr("Could not export this cockpit. {error}", error=message))
        self.refresh_entries()
        try:
            with (self.directory / cockpit_config.EXPORT_LOG).open("rb") as log:
                log.seek(max(0, log.seek(0, 2) - 8192))
                lines = log.read().decode("utf-8", errors="replace").splitlines()
                self.automatic_status.set(self.tr("Startup scan · {result}", result=lines[-1]) if lines else "")
        except FileNotFoundError:
            pass
        except OSError as error:
            self.status.set(str(error))
        self.job = self.root.after(1000, self.poll)

    def import_file(self):
        chosen = filedialog.askopenfilename(parent=self.root, title=self.tr("Load a cockpit controls JSON"),
                                            filetypes=[(self.tr("Cockpit JSON"), "*.json")])
        if chosen:
            try:
                data = cockpit_config.load(Path(chosen))
                _, unit, count = cockpit_config.validate(data)
                cockpit_config.save(data, cockpit_config.installed_path(self.directory, unit))
                self.status.set(self.tr("Saved {unit} with {count} controls.", unit=unit, count=count))
            except (OSError, ValueError) as error:
                self.status.set(self.tr("Could not load cockpit file. {error}", error=error))

    def save_file(self):
        entry = self.selected_entry()
        if entry is None:
            self.status.set(self.tr("Select an aircraft first."))
            return
        chosen = filedialog.asksaveasfilename(parent=self.root, title=self.tr("Save cockpit controls"),
                                             defaultextension=".json", initialfile="controls.json",
                                             filetypes=[(self.tr("Cockpit JSON"), "*.json")])
        if chosen:
            try:
                cockpit_config.save(cockpit_config.load(entry.path), Path(chosen))
                self.status.set(self.tr("Saved {unit} to {path}.", unit=entry.unit_type, path=chosen))
            except (OSError, ValueError) as error:
                self.status.set(self.tr("Could not save cockpit file. {error}", error=error))

    def delete_file(self):
        entry = self.selected_entry()
        if entry is None or not entry.custom:
            return
        if not messagebox.askyesno(self.tr("Delete cockpit file"),
                                   self.tr("Permanently delete the custom cockpit map for {unit}?\n\n{path}",
                                           unit=entry.unit_type, path=entry.path),
                                   parent=self.root, default=messagebox.NO):
            return
        try:
            entry.path.unlink(missing_ok=True)
        except OSError as error:
            self.status.set(self.tr("Could not delete cockpit file. {error}", error=error))
            return
        self.status.set(self.tr("Deleted {file}.", file=entry.path.name))
        self.refresh_entries()

    def export_module(self):
        dcs = filedialog.askdirectory(parent=self.root, title=self.tr("Select the DCS World installation"),
                                      initialdir=self.dcs or "")
        if not dcs:
            return
        self.dcs = dcs
        module = filedialog.askdirectory(parent=self.root, title=self.tr("Select an aircraft module folder"),
                                         initialdir=Path(dcs) / "Mods" / "aircraft")
        if not module:
            return
        try:
            variants = cockpit_config.export_cockpit.variant_units(module)
        except (OSError, ValueError) as error:
            self.status.set(self.tr("Could not export this cockpit. {error}", error=error))
            return
        variant = None
        if len(variants) > 1:
            choices = "\n".join(f"{i}. {unit}" for i, unit in enumerate(variants, 1))
            index = simpledialog.askinteger(Path(module).name, self.tr("Choose a variant by number:") + "\n" + choices,
                                            minvalue=1, maxvalue=len(variants), parent=self.root)
            if index is None:
                return
            variant = variants[index - 1]
        self.status.set(self.tr("Exporting {module}…", module=variant or Path(module).name))
        self.export_button.state(["disabled"])
        self.import_button.state(["disabled"])
        self.update_delete_button()

        def work():
            try:
                data = cockpit_config.export(Path(dcs), Path(module), variant)
                _, unit, count = cockpit_config.validate(data)
                cockpit_config.save(data, cockpit_config.installed_path(self.directory, unit))
            except (OSError, RuntimeError, ValueError) as error:
                self.results.put((True, str(error)))
            else:
                self.results.put((False, self.tr("Saved {unit} with {count} controls.", unit=unit, count=count)))

        threading.Thread(target=work, name="Cockpit export").start()


class SettingsWindow:
    def __init__(self, root, config, telemetry, deployment=None, language="en-US"):
        self.root = root
        self.language = language
        self.tr = Translator(language)
        self.config = config
        self.telemetry = telemetry
        self.cockpit_window = None
        self.deployment = deployment
        self.deployment_status = tk.StringVar()
        self.setup_install_status = tk.StringVar()
        self.setup_install_hint = tk.StringVar()
        self.setup_heading = tk.StringVar()
        self.setup_hint = tk.StringVar()
        self.setup_step = None
        self.setup_panels = {}
        self.setup_install_ready = deployment is None
        self.dcs_connected = False
        self.deployment_profile = None
        self.deployment_pending = False
        self.deployment_results = SimpleQueue()
        self.config_path_label = tk.StringVar(value=str(config))
        self.live_install_status = tk.StringVar()
        self.reported_config_path = None
        self.active_config_mismatch = False
        self.log_devices = read_devices(config.with_name("dcs-eyes.log"))
        self.devices = ()
        self.source_devices = None
        self.bindings = {}
        self.gaze = {}
        self.headset_calibration = {}
        self.calibration_baseline = {}
        self.saved_calibration_status = ""
        self.calibration_saved_seen = False
        self.calibration_valid = False
        self.calibration_progress = None
        self.calibration_summary = tk.StringVar()
        self.cockpit_depth_correction = tk.BooleanVar(value=setting_enabled(DEFAULTS[COCKPIT_DEPTH_SETTING]))
        self.show_depth_in_vr = tk.BooleanVar(value=setting_enabled(DEFAULTS[SHOW_COCKPIT_DEPTH_SETTING]))
        self.show_menu_surfaces_in_vr = tk.BooleanVar(value=setting_enabled(DEFAULTS[SHOW_MENU_SURFACES_SETTING]))
        self.show_gaze_target_in_vr = tk.BooleanVar(value=setting_enabled(DEFAULTS[SHOW_GAZE_TARGET_SETTING]))
        self.menu_override_toggle = tk.BooleanVar(value=setting_enabled(DEFAULTS[MENU_OVERRIDE_TOGGLE_SETTING]))
        self.cockpit_snap = tk.BooleanVar(value=setting_enabled(DEFAULTS[COCKPIT_SNAP_SETTING]))
        self.only_cockpit_controls = tk.BooleanVar(value=setting_enabled(DEFAULTS[ONLY_COCKPIT_CONTROLS_SETTING]))
        self.cockpit_snap_degrees = tk.StringVar(value=DEFAULTS[COCKPIT_SNAP_DEGREES_SETTING])
        self.show_cockpit_snap = tk.BooleanVar(value=setting_enabled(DEFAULTS[SHOW_COCKPIT_SNAP_SETTING]))
        self.baseline = None
        self.last_sample = 0.0
        self.preview_is_live = False
        self.live_view = None
        self.recording_available = False
        self.recording_request = None
        self.keyboard_dialog = None
        self.recording_id = secrets.randbelow(MAX_RECORD_ID)
        self.settings_status = tk.StringVar()
        self.calibration_status = tk.StringVar()
        self.recording_status = tk.StringVar(value=self.tr("Start DCS in VR to record a joystick button."))
        self.connection_status = tk.StringVar(value=self.tr("Waiting for DCS"))
        self.eye_gaze_status = tk.StringVar()
        self.activity_status = tk.StringVar(value=self.tr("Live data is unavailable"))
        self.view_status = tk.StringVar()
        self.depth_status = tk.StringVar()
        self.snap_status = tk.StringVar()
        self.gaze_value = tk.StringVar(value=self.tr("Yaw —   Pitch —"))
        self.cursor_value = tk.StringVar(value="X —   Y —")
        self.build()
        self.refresh_deployment()
        self.update_devices(self.log_devices)
        self.load_settings()
        self.telemetry.start()
        self.root.protocol("WM_DELETE_WINDOW", self.close)
        self.live_job = self.root.after(33, self.update_live)

    def build(self):
        self.root.title("DCS Eyes")
        resources = Path(os.environ["TK_LIBRARY"]).parent if getattr(sys, "frozen", False) else Path(__file__).parent
        self.root.iconbitmap(default=str(resources / "dcs-eyes.ico"))
        self.root.geometry("1040x750")
        self.root.minsize(900, 640)
        self.configure_theme()
        self.root.columnconfigure(1, weight=1)
        self.root.rowconfigure(0, weight=1)

        navigation = ttk.Frame(self.root, width=186, padding=(16, 24, 16, 16), style="Sidebar.TFrame")
        navigation.grid(row=0, column=0, sticky="ns")
        navigation.pack_propagate(False)
        ttk.Label(navigation, text="DCS Eyes", style="Brand.Sidebar.TLabel").pack(anchor="w", padx=8, pady=(0, 24))
        self.connection_label = ttk.Label(navigation, textvariable=self.connection_status, style="Status.Sidebar.TLabel")
        self.connection_label.pack(side="bottom", anchor="w", padx=8)

        main = ttk.Frame(self.root)
        main.grid(row=0, column=1, sticky="nsew")
        main.columnconfigure(0, weight=1)
        main.rowconfigure(1, weight=1)
        header = ttk.Frame(main, padding=(26, 20, 26, 12))
        header.grid(row=0, column=0, sticky="ew")
        self.page_title = tk.StringVar()
        self.page_description = tk.StringVar()
        ttk.Label(header, textvariable=self.page_title, style="PageTitle.TLabel").pack(anchor="w")
        ttk.Label(header, textvariable=self.page_description, style="Muted.TLabel", wraplength=590).pack(
            anchor="w", pady=(3, 0))

        deck = ttk.Frame(main)
        deck.grid(row=1, column=0, sticky="nsew")
        deck.columnconfigure(0, weight=1)
        deck.rowconfigure(0, weight=1)
        self.pages = {}
        self.page_canvases = {}
        self.page_buttons = {}
        self.page_descriptions = {}
        self.active_page = None
        for title, description, build in (
            ("Setup", "Get DCS Eyes ready and choose how you’ll control the cursor.", self.build_setup),
            ("Advanced", "Fine-tune the cursor, menu mapping, and headset calibration.", self.build_advanced),
            ("Diagnostics", "Check tracking, see what the cursor is doing, and turn on headset overlays.", self.build_diagnostics),
        ):
            button = ttk.Button(navigation, text=self.tr(title), style="Nav.TButton",
                                command=lambda page=title: self.show_page(page))
            button.pack(fill="x", pady=(0, 4))
            self.page_buttons[title] = button
            self.page_descriptions[title] = description
            build(self.scroll_page(deck, title))

        footer = ttk.Frame(main, padding=(24, 12), style="Card.TFrame")
        footer.grid(row=2, column=0, sticky="ew")
        footer.columnconfigure(0, weight=1)
        ttk.Label(footer, textvariable=self.settings_status, style="Muted.Card.TLabel", wraplength=420).grid(
            row=0, column=0, sticky="w", padx=(0, 18))
        ttk.Button(footer, text=self.tr("Reload settings"), command=self.load_settings).grid(
            row=0, column=1, padx=(0, 8), sticky="e")
        self.save_button = ttk.Button(footer, text=self.tr("Save changes"), style="Primary.TButton", command=self.save_settings)
        self.save_button.grid(row=0, column=2, sticky="e")
        self.show_page("Setup")
        self.root.update_idletasks()

    def configure_theme(self):
        style = ttk.Style(self.root)
        style.theme_use("clam")
        available_fonts = tkfont.families(self.root)
        preferred = ("Microsoft YaHei UI", "Microsoft YaHei", "Segoe UI") if self.language == "zh-CN" else ("Inter", "Segoe UI")
        family = next((name for name in preferred if name in available_fonts),
                      tkfont.nametofont("TkDefaultFont").actual("family"))
        normal = (family, 10)
        style.configure(".", font=normal, background=PAGE_BACKGROUND, foreground=INK)
        style.configure("TFrame", background=PAGE_BACKGROUND)
        style.configure("TLabel", background=PAGE_BACKGROUND, foreground=INK)
        style.configure("PageTitle.TLabel", font=(family, 24, "bold"))
        style.configure("Muted.TLabel", foreground=MUTED_INK)
        style.configure("Card.TFrame", background=SURFACE)
        style.configure("Card.TLabel", background=SURFACE, foreground=INK)
        style.configure("CardTitle.Card.TLabel", font=(family, 13, "bold"))
        style.configure("Muted.Card.TLabel", foreground=MUTED_INK)
        style.configure("Caption.Card.TLabel", foreground=MUTED_INK, font=(family, 9))
        style.configure("Required.Card.TLabel", background=EMBER_BACKGROUND, foreground="#8c3c16")
        style.configure("Setup.Card.TLabel", font=(family, 11, "bold"))
        style.configure("Card.TCheckbutton", background=SURFACE, foreground=INK, padding=(0, 4), indicatorsize=15)
        style.configure("Sidebar.TFrame", background=SIDEBAR)
        style.configure("Sidebar.TLabel", background=SIDEBAR, foreground="#f2f6ff")
        style.configure("Brand.Sidebar.TLabel", font=(family, 18, "bold"))
        style.configure("Status.Sidebar.TLabel", foreground="#b9cbe5", font=(family, 9))
        style.configure("Connected.Sidebar.TLabel", foreground="#9ce5c9", font=(family, 9))
        style.configure("TButton", background=SURFACE, foreground=INK, bordercolor=LINE,
                        lightcolor=LINE, darkcolor=LINE, padding=(10, 6))
        style.map("TButton", background=[("pressed", "#e5ecf8"), ("active", "#f2f6fc")],
                  foreground=[("disabled", "#77859a")])
        style.configure("Compact.TButton", padding=(7, 5))
        style.configure("Primary.TButton", background=ACCENT, foreground="#ffffff", bordercolor=ACCENT,
                        lightcolor=ACCENT, darkcolor=ACCENT, padding=(14, 7))
        style.map("Primary.TButton", background=[("disabled", "#e4eaf3"), ("pressed", "#19449f"), ("active", "#1b4dbb")],
                  foreground=[("disabled", "#657691")])
        style.configure("Nav.TButton", anchor="w", background=SIDEBAR, foreground="#dbe6f7", padding=(11, 9),
                        bordercolor=SIDEBAR, lightcolor=SIDEBAR, darkcolor=SIDEBAR)
        style.map("Nav.TButton", background=[("active", "#243958"), ("pressed", "#2b4062")])
        style.configure("Selected.Nav.TButton", background="#284671", foreground="#ffffff",
                        bordercolor="#284671", lightcolor="#284671", darkcolor="#284671",
                        font=(family, 10, "bold"))
        style.configure("TEntry", fieldbackground="#f7f9fc", padding=5, bordercolor=LINE,
                        lightcolor=LINE, darkcolor=LINE)
        style.configure("TCombobox", fieldbackground="#f7f9fc", padding=4, bordercolor=LINE,
                        lightcolor=LINE, darkcolor=LINE, background="#eef3fa")
        style.configure("TSpinbox", fieldbackground="#f7f9fc", padding=4, bordercolor=LINE,
                        lightcolor=LINE, darkcolor=LINE, background="#eef3fa")
        style.configure("Page.Vertical.TScrollbar", arrowsize=11, background="#bdcbe0", troughcolor=PAGE_BACKGROUND,
                        bordercolor=PAGE_BACKGROUND, lightcolor=PAGE_BACKGROUND, darkcolor=PAGE_BACKGROUND)

    def scroll_page(self, deck, name):
        page = ttk.Frame(deck, padding=(24, 0, 12, 0))
        page.columnconfigure(0, weight=1)
        page.rowconfigure(0, weight=1)
        canvas = tk.Canvas(page, highlightthickness=0, background=PAGE_BACKGROUND, yscrollincrement=24)
        bar = ttk.Scrollbar(page, orient="vertical", style="Page.Vertical.TScrollbar", command=canvas.yview)
        canvas.grid(row=0, column=0, sticky="nsew")
        bar.grid(row=0, column=1, sticky="ns", padx=(8, 0))

        def set_scrollbar(first, last):
            bar.set(first, last)
            if float(first) <= 0.0 and float(last) >= 1.0:
                bar.grid_remove()
            else:
                bar.grid()

        canvas.configure(yscrollcommand=set_scrollbar)
        form = ttk.Frame(canvas)
        item = canvas.create_window(0, 0, window=form, anchor="nw")
        form.bind("<Configure>", lambda _event: canvas.configure(scrollregion=canvas.bbox(item)))
        canvas.bind("<Configure>", lambda event: canvas.itemconfigure(item, width=event.width))

        def in_form(widget):
            return str(widget).startswith(f"{form}.")

        def scroll(event):
            if self.active_page == name and event.delta and (event.widget in (canvas, bar) or in_form(event.widget)):
                steps = max(1, abs(event.delta) // 120)
                canvas.yview_scroll(-steps if event.delta > 0 else steps, "units")
                return "break"

        def reveal(event):
            if self.active_page == name and in_form(event.widget):
                top = event.widget.winfo_rooty() - canvas.winfo_rooty()
                bottom = top + event.widget.winfo_height()
                if top < 0:
                    canvas.yview_moveto((canvas.canvasy(0) + top) / form.winfo_height())
                elif bottom > canvas.winfo_height():
                    canvas.yview_moveto((canvas.canvasy(0) + bottom - canvas.winfo_height() + 24) / form.winfo_height())

        self.root.bind("<MouseWheel>", scroll, add=True)
        self.root.bind("<FocusIn>", reveal, add=True)
        self.pages[name] = page
        self.page_canvases[name] = canvas
        return form

    def show_page(self, name):
        if name == self.active_page:
            return
        if self.active_page is not None:
            self.pages[self.active_page].grid_remove()
            self.page_buttons[self.active_page].configure(style="Nav.TButton")
        self.active_page = name
        self.page_title.set(self.tr(name))
        self.page_description.set(self.tr(self.page_descriptions[name]))
        self.page_buttons[name].configure(style="Selected.Nav.TButton")
        self.pages[name].grid(row=0, column=0, sticky="nsew")
        if name == "Diagnostics":
            self.gaze_plot.redraw()
            self.cursor_plot.redraw()

    def card(self, parent, title):
        border = tk.Frame(parent, background=LINE, padx=1, pady=1)
        card = ttk.Frame(border, style="Card.TFrame", padding=(16, 12))
        card.pack(fill="both", expand=True)
        ttk.Label(card, text=self.tr(title), style="CardTitle.Card.TLabel").pack(anchor="w", pady=(0, 8))
        return border, card

    def section(self, parent, title, setup_step=None):
        border, card = self.card(parent, title)
        border.pack(fill="x", pady=(0, 12))
        if setup_step is not None:
            border.configure(padx=2, pady=2)
            self.setup_panels[setup_step] = border
        return card

    def build_setup(self, page):
        guide = self.section(page, "Setup guide")
        summary = ttk.Frame(guide, style="Card.TFrame")
        summary.pack(fill="x")
        summary.columnconfigure(0, weight=1)
        ttk.Label(summary, textvariable=self.setup_heading, style="Setup.Card.TLabel").grid(row=0, column=0, sticky="w")
        ttk.Label(summary, textvariable=self.setup_hint, style="Muted.Card.TLabel", wraplength=445).grid(
            row=1, column=0, sticky="w", padx=(0, 12), pady=(3, 0))
        self.setup_jump = ttk.Button(summary, text=self.tr("Go to step"), command=self.show_setup_step)
        self.setup_jump.grid(row=0, column=1, rowspan=2, sticky="e")

        if self.deployment is not None:
            install = self.section(page, "DCS installation", "install")
            content = ttk.Frame(install, style="Card.TFrame")
            content.pack(fill="x")
            content.columnconfigure(0, weight=1)
            ttk.Label(content, textvariable=self.setup_install_status, style="Card.TLabel").grid(
                row=0, column=0, sticky="w")
            ttk.Label(content, textvariable=self.setup_install_hint, style="Muted.Card.TLabel", wraplength=420).grid(
                row=1, column=0, sticky="w", pady=(4, 0), padx=(0, 14))
            self.install_button = ttk.Button(content, style="Primary.TButton", command=lambda: self.deploy("install"))
            self.install_button.grid(row=0, column=1, rowspan=2, sticky="e")

        connection = self.section(page, "DCS connection", "connect")
        ttk.Label(connection, textvariable=self.connection_status, style="Card.TLabel").pack(anchor="w")
        ttk.Label(connection, text=self.tr("Launch DCS in OpenXR VR with Use Mouse enabled in its VR settings."),
                  style="Muted.Card.TLabel", wraplength=590).pack(anchor="w", pady=(3, 0))
        self.eye_gaze_label = ttk.Label(connection, textvariable=self.eye_gaze_status,
                                       style="Muted.Card.TLabel", wraplength=590)

        controls = self.section(page, "Mouse controls", "bindings")
        self.build_bindings(controls, SETUP_ACTIONS, required=True)
        for hint in ("Assign a keyboard shortcut, a joystick button, or both to each action, then save.",
                     "Tap Gaze control to turn it on or off. Hold it to use gaze temporarily.",
                     "Use the same VR recenter shortcut here and in DCS."):
            ttk.Label(controls, text=self.tr(hint), style="Muted.Card.TLabel", wraplength=590).pack(
                anchor="w", pady=(5, 0))

        calibration = self.section(page, "VR calibration", "calibration")
        ttk.Label(calibration, textvariable=self.calibration_summary, style="Setup.Card.TLabel").pack(anchor="w")
        instructions = (
            "Put on the headset, focus DCS, and tap Gaze control to turn it on.",
            "Hold both click bindings for 3 seconds. Release them when the first dot appears.",
            "Follow each cyan dot as it shrinks. Keep looking at the small center until the tone.",
        )
        for index, instruction in enumerate(instructions, 1):
            ttk.Label(calibration, text=f"{index}. {self.tr(instruction)}", style="Card.TLabel", wraplength=590).pack(
                anchor="w", pady=(5, 0))
        ttk.Label(calibration, text=self.tr("Tap Gaze control to cancel. Repeat calibration if your headset fit changes."),
                  style="Muted.Card.TLabel", wraplength=590).pack(anchor="w", pady=(7, 0))

    def build_bindings(self, card, actions, required=False):
        bindings = ttk.Frame(card, style="Card.TFrame")
        bindings.pack(fill="x")
        bindings.columnconfigure(3, weight=1)
        for column, label in ((0, "Action"), (1, "Keyboard shortcut"), (3, "Joystick"), (4, "Button")):
            ttk.Label(bindings, text=self.tr(label), style="Caption.Card.TLabel").grid(
                row=0, column=column, sticky="w", padx=(5, 4), pady=(0, 5))
        for row, (label, action) in enumerate(actions, 1):
            key = tk.StringVar()
            device, button = tk.StringVar(value=self.tr("None")), tk.StringVar(value="1")
            outline = tk.Frame(bindings, background=SURFACE, highlightthickness=1, highlightbackground=SURFACE)
            outline.grid(row=row, column=0, columnspan=7, sticky="nsew", pady=(0, 3))
            title = ttk.Label(bindings, text=self.tr(label), style="Card.TLabel")
            title.grid(row=row, column=0, sticky="w", padx=(6, 8), pady=(4, 7))
            ttk.Entry(bindings, textvariable=key, width=12).grid(row=row, column=1, sticky="ew", padx=(0, 4), pady=(4, 7))
            ttk.Button(bindings, text=self.tr("Record key"), style="Compact.TButton",
                       command=lambda name=action: self.record_keyboard(name)).grid(
                row=row, column=2, sticky="ew", padx=(0, 8), pady=(4, 7))
            menu = ttk.Combobox(bindings, textvariable=device, width=10, values=(self.tr("None"),))
            menu.grid(row=row, column=3, sticky="ew", padx=(0, 4), pady=(4, 7))
            spin = ttk.Spinbox(bindings, textvariable=button, from_=1, to=128, width=4)
            spin.grid(row=row, column=4, sticky="ew", padx=(0, 4), pady=(4, 7))
            record = ttk.Button(bindings, text=self.tr("Record stick"), style="Compact.TButton", state="disabled",
                                command=lambda name=action: self.record_button(name))
            record.grid(row=row, column=5, sticky="ew", padx=(0, 4), pady=(4, 7))
            ttk.Button(bindings, text=self.tr("Clear"), style="Compact.TButton",
                       command=lambda name=action: self.clear_binding(name)).grid(
                row=row, column=6, sticky="ew", padx=(0, 6), pady=(4, 7))
            self.bindings[action] = BindingControls(key, device, button, menu, spin, record, outline, title, required)
            for variable in (key, device, button):
                variable.trace_add("write", lambda *_args, name=action: self.update_binding(name))
        feedback = ttk.Frame(card, style="Card.TFrame")
        feedback.pack(fill="x", pady=(8, 0))
        ttk.Label(feedback, textvariable=self.recording_status, style="Muted.Card.TLabel", wraplength=455).pack(
            side="left", anchor="w")
        if required:
            ttk.Button(feedback, text=self.tr("Refresh joysticks"), command=self.refresh_devices).pack(side="right")

    def build_advanced(self, page):
        menu = self.section(page, "Menu mapping")
        self.build_bindings(menu, ACTIONS[4:])
        ttk.Checkbutton(menu, text=self.tr("Toggle menu mapping instead of holding"), variable=self.menu_override_toggle,
                        style="Card.TCheckbutton").pack(anchor="w", pady=(4, 0))
        ttk.Label(menu, text=self.tr("Use the menu override when an in-mission panel ignores head movement."),
                  style="Muted.Card.TLabel", wraplength=590).pack(anchor="w", pady=(4, 0))
        fields = ttk.Frame(menu, style="Card.TFrame")
        fields.pack(fill="x")
        for row, (label, key, low, high) in enumerate(PAUSE_MENU_FIELDS):
            value = self.gaze[key] = tk.StringVar(value=DEFAULTS["Gaze", key])
            self.add_numeric_field(fields, row, label, value, self.tr("{low:g} to {high:g}", low=low, high=high))

        tuning = self.section(page, "Pointer tuning")
        fields = ttk.Frame(tuning, style="Card.TFrame")
        fields.pack(fill="x")
        for column, group in enumerate((GAZE_FIELDS[:5], GAZE_FIELDS[5:])):
            group_frame = ttk.Frame(fields, style="Card.TFrame")
            group_frame.grid(row=0, column=column, sticky="nw", padx=(0, 24) if column == 0 else 0)
            for row, (label, key, low, high) in enumerate(group):
                value = self.gaze[key] = tk.StringVar(value=DEFAULTS["Gaze", key])
                hint = self.tr("notches/rad") if key == "HeadScrollGain" else self.tr("{low:g} to {high:g}", low=low, high=high)
                self.add_numeric_field(group_frame, row, label, value, hint)

        cockpit = self.section(page, "Cockpit behavior")
        ttk.Checkbutton(cockpit, text=self.tr("Snap to nearby cockpit controls"), variable=self.cockpit_snap,
                        style="Card.TCheckbutton").pack(anchor="w")
        ttk.Checkbutton(cockpit, text=self.tr("Only Controls When in Cockpit"), variable=self.only_cockpit_controls,
                        style="Card.TCheckbutton").pack(anchor="w")
        ttk.Label(cockpit, text=self.tr("With snapping on, a short press limits gaze to controls. Hold the mode switch to aim freely."),
                  style="Muted.Card.TLabel", wraplength=590).pack(anchor="w", pady=(0, 4))
        ttk.Checkbutton(cockpit, text=self.tr("Stereo depth correction"), variable=self.cockpit_depth_correction,
                        style="Card.TCheckbutton").pack(anchor="w")
        fields = ttk.Frame(cockpit, style="Card.TFrame")
        fields.pack(fill="x")
        self.add_numeric_field(fields, 0, "Snap angle", self.cockpit_snap_degrees, self.tr("Degrees · 0 turns snapping off"))
        ttk.Button(cockpit, text=self.tr("Manage aircraft maps…"), command=self.open_cockpit_window).pack(anchor="w", pady=(8, 0))

        headset = self.section(page, "Headset calibration")
        fields = ttk.Frame(headset, style="Card.TFrame")
        fields.pack(fill="x")
        for row, (label, key, default, low, high, unit) in enumerate(CALIBRATION_FIELDS):
            value = self.headset_calibration[key] = tk.StringVar(value=default)
            bounds = self.tr("{low:g} to {high:g}", low=low, high=high)
            self.add_numeric_field(fields, row, label, value, f"{bounds} {self.tr(unit)}")
            value.trace_add("write", self.update_calibration_status)
        ttk.Label(headset, textvariable=self.calibration_status, style="Muted.Card.TLabel", wraplength=590).pack(
            anchor="w", pady=(6, 0))

        if self.deployment is not None:
            install = self.section(page, "Installation options")
            ttk.Label(install, textvariable=self.deployment_status, style="Muted.Card.TLabel", wraplength=590).pack(
                anchor="w", pady=(0, 8))
            buttons = ttk.Frame(install, style="Card.TFrame")
            buttons.pack(anchor="w")
            self.profile_button = ttk.Button(buttons, text=self.tr("Choose DCS profile…"), command=self.select_profile)
            self.profile_button.pack(side="left", padx=(0, 8))
            ttk.Button(buttons, text=self.tr("Refresh installation"), command=self.refresh_deployment).pack(side="left", padx=(0, 8))
            self.remove_button = ttk.Button(buttons, text=self.tr("Remove DCS Eyes"), command=lambda: self.deploy("uninstall"))
            self.remove_button.pack(side="left")

        reset = self.section(page, "Configuration")
        ttk.Label(reset, text=self.tr("Clear saved bindings, calibration, tuning, and custom aircraft maps."),
                  style="Muted.Card.TLabel", wraplength=590).pack(anchor="w", pady=(0, 8))
        self.reset_button = ttk.Button(reset, text=self.tr("Reset config…"), command=self.reset_config)
        self.reset_button.pack(anchor="w")

    def add_numeric_field(self, parent, row, label, value, hint):
        ttk.Label(parent, text=self.tr(label), style="Card.TLabel").grid(row=row, column=0, sticky="w", padx=(0, 18), pady=3)
        ttk.Entry(parent, textvariable=value, width=15).grid(row=row, column=1, sticky="ew")
        ttk.Label(parent, text=hint, style="Caption.Card.TLabel").grid(row=row, column=2, sticky="w", padx=(10, 0))

    def build_diagnostics(self, page):
        overlays = self.section(page, "Headset overlays")
        options = ttk.Frame(overlays, style="Card.TFrame")
        options.pack(fill="x")
        for index, (label, variable) in enumerate((
                ("Show depth in VR", self.show_depth_in_vr), ("Show gaze target in VR", self.show_gaze_target_in_vr),
                ("Show snapping points in VR", self.show_cockpit_snap),
                ("Show menu surfaces in VR", self.show_menu_surfaces_in_vr))):
            ttk.Checkbutton(options, text=self.tr(label), variable=variable, style="Card.TCheckbutton").grid(
                row=index // 2, column=index % 2, sticky="w", padx=(0, 20), pady=(0, 3))

        charts = ttk.Frame(page)
        charts.pack(fill="x", pady=(0, 12))
        charts.columnconfigure((0, 1), weight=1, uniform="charts")
        self.gaze_plot = self.place_plot(charts, 0, "Eye direction", self.gaze_value, gaze=True)
        self.cursor_plot = self.place_plot(charts, 1, "Mouse position", self.cursor_value)

        status = self.section(page, "Live status")
        details = ttk.Frame(status, style="Card.TFrame")
        details.pack(fill="x")
        details.columnconfigure((0, 1), weight=1, uniform="status")
        for column, variables in enumerate(((self.activity_status, self.view_status), (self.depth_status, self.snap_status))):
            for row, value in enumerate(variables):
                ttk.Label(details, textvariable=value, style="Muted.Card.TLabel", wraplength=280, justify="left").grid(
                    row=row, column=column, sticky="nw", padx=(0, 10), pady=(0, 4))

        files = self.section(page, "Settings and logs")
        ttk.Label(files, text=self.tr("Settings file"), style="Card.TLabel").pack(anchor="w")
        ttk.Label(files, textvariable=self.config_path_label, style="Muted.Card.TLabel", wraplength=590).pack(
            anchor="w", pady=(3, 0))
        ttk.Label(files, textvariable=self.live_install_status, style="Muted.Card.TLabel", wraplength=590).pack(
            anchor="w", pady=(3, 0))
        ttk.Button(files, text=self.tr("Open log"), command=self.open_log).pack(anchor="w", pady=(8, 0))

    def place_plot(self, parent, column, title, readout, gaze=False):
        border, card = self.card(parent, title)
        border.grid(row=0, column=column, sticky="nsew", padx=(0, 6) if column == 0 else (6, 0))
        ttk.Label(card, textvariable=readout, style="Muted.Card.TLabel").pack(anchor="w", pady=(0, 6))
        plot = Plot(card, gaze=gaze)
        plot.pack(fill="both", expand=True)
        if not gaze:
            ttk.Label(card, text=self.tr("○  Aim point     ●  Cursor"), style="Caption.Card.TLabel").pack(anchor="w", pady=(6, 0))
        return plot

    def open_log(self):
        path = self.config.with_name("dcs-eyes.log")
        try:
            os.startfile(str(path))
        except OSError as error:
            messagebox.showerror(self.tr("Open DCS Eyes log"), self.tr("Could not open {path}. {error}", path=path, error=error),
                                 parent=self.root)

    def display_device(self, key):
        for device in self.devices:
            if key.casefold() in (device.guid.casefold(), device.index):
                return device.label
        return self.tr("None") if not key or key.casefold() == "none" else key

    def selected_device(self, controls):
        choice = controls.device.get().strip()
        if choice == controls.device_label:
            return controls.device_key
        if choice == self.tr("None"):
            return "none"
        return next((device.guid for device in self.devices if device.label == choice), choice)

    def select_device(self, controls, key, label=None):
        controls.device_key = key
        controls.device_label = label if label is not None else self.display_device(key)
        controls.device.set(controls.device_label)

    def binding_values(self, action):
        controls = self.bindings[action]
        return controls.key.get(), (self.selected_device(controls), controls.button.get())

    def has_binding(self, keyboard, joystick):
        for validate, args in ((validate_keyboard, (keyboard,)), (validate_joystick, joystick)):
            try:
                if validate(*args) != "none":
                    return True
            except ValueError:
                pass
        return False

    def update_setup(self):
        assigned = all(action in self.bindings and self.has_binding(*self.binding_values(action))
                       for _, action in SETUP_ACTIONS)
        saved = assigned and self.baseline is not None and all(
            self.binding_values(action) == (self.baseline["Bindings", f"{action}Key"],
                                            self.baseline["Bindings", f"{action}Joystick"])
            for _, action in SETUP_ACTIONS)
        if not self.setup_install_ready:
            step, heading, hint = "install", "Install DCS Eyes", "Close DCS and use the installation panel below."
        elif not self.dcs_connected and not self.calibration_valid:
            step, heading, hint = "connect", "Start DCS in VR", "Wait for DCS Eyes to connect before continuing."
        elif not saved:
            step, heading = "bindings", "Set your four controls"
            hint = ("Select Save changes to apply all four bindings." if assigned else
                    "Set gaze control, left click, right click, and VR menu recentering.")
        elif not self.calibration_valid:
            step, heading, hint = "calibration", "Calibrate in VR", "Follow the steps in the VR calibration panel."
        else:
            step, heading, hint = None, "Setup complete", "DCS Eyes is ready to use in VR."
        if self.calibration_progress is not None:
            calibration = self.tr("Calibrating · Point {point} of 9", point=self.calibration_progress)
        else:
            calibration = self.tr("Calibrated" if self.calibration_valid else "Not calibrated")
        self.calibration_summary.set(calibration)
        self.setup_heading.set(self.tr(heading))
        self.setup_hint.set(self.tr(hint))
        self.setup_jump.state(["disabled"] if step is None else ["!disabled"])
        if step != self.setup_step:
            self.setup_step = step
            for name, panel in self.setup_panels.items():
                panel.configure(background=EMBER if name == step else LINE)

    def show_setup_step(self):
        panel = self.setup_panels.get(self.setup_step)
        if panel is not None:
            self.root.update_idletasks()
            self.page_canvases["Setup"].yview_moveto(panel.winfo_y() / panel.master.winfo_height())

    def update_binding(self, action):
        controls = self.bindings[action]
        self.update_button(action)
        missing = controls.required and not self.has_binding(*self.binding_values(action))
        controls.row.configure(background=EMBER_BACKGROUND if missing else SURFACE,
                               highlightbackground=EMBER if missing else SURFACE)
        controls.label.configure(style="Required.Card.TLabel" if missing else "Card.TLabel")
        self.update_setup()

    def clear_binding(self, action):
        if self.recording_request is not None and self.recording_request.action == action:
            self.cancel_recording()
        controls = self.bindings[action]
        controls.key.set("")
        self.select_device(controls, "none")
        controls.button.set("1")
        self.settings_status.set(self.tr("Select Save changes to clear this binding."))

    def record_keyboard(self, action):
        if self.keyboard_dialog is not None:
            return
        self.cancel_recording()
        label = self.tr(next(label for label, name in ACTIONS if name == action))
        dialog = self.keyboard_dialog = tk.Toplevel(self.root)
        dialog.title(self.tr("Record keyboard shortcut"))
        dialog.transient(self.root)
        dialog.resizable(False, False)
        content = ttk.Frame(dialog, style="Card.TFrame", padding=18)
        content.pack(fill="both", expand=True)
        ttk.Label(content, text=self.tr("Press a shortcut for {action}.", action=label),
                  style="Setup.Card.TLabel", wraplength=360).pack(anchor="w")
        ttk.Label(content, text=self.tr("If Windows intercepts a shortcut, type it into the field instead."),
                  style="Muted.Card.TLabel", wraplength=360).pack(anchor="w", pady=(6, 14))
        ttk.Button(content, text=self.tr("Cancel"), command=self.cancel_keyboard_recording).pack(anchor="e")
        candidate = None

        def finish(shortcut):
            self.bindings[action].key.set(shortcut)
            self.settings_status.set(self.tr("Select Save changes to use the recorded shortcut."))
            self.cancel_keyboard_recording()

        def press(event):
            nonlocal candidate
            code = event.keycode
            modifiers = held_shortcut_modifiers()
            if code in MODIFIER_CODES or event.keysym in MODIFIER_KEYSYMS:
                candidate = (event.keysym, MODIFIER_KEYSYMS.get(event.keysym, shortcut_key(code))) if len(modifiers) <= 1 else None
            elif 0 < code <= 0xFE:
                finish("+".join((*modifiers, shortcut_key(code))))
            return "break"

        def release(event):
            if candidate and event.keysym == candidate[0]:
                finish(candidate[1])
            return "break"

        dialog.bind("<KeyPress>", press)
        dialog.bind("<KeyRelease>", release)
        dialog.protocol("WM_DELETE_WINDOW", self.cancel_keyboard_recording)
        dialog.update_idletasks()
        dialog.grab_set()
        dialog.focus_set()

    def cancel_keyboard_recording(self):
        if self.keyboard_dialog is not None:
            dialog, self.keyboard_dialog = self.keyboard_dialog, None
            dialog.destroy()

    def update_button(self, name):
        controls = self.bindings[name]
        selected = self.selected_device(controls).casefold()
        device = next((item for item in self.devices if selected in (item.guid.casefold(), item.index)), None)
        controls.spin.configure(to=device.buttons if device is not None and device.buttons else 128)
        controls.spin.state(["disabled"] if selected in ("", "none") else ["!disabled"])

    def update_devices(self, devices):
        if devices == self.devices:
            return
        previous = {action: self.selected_device(row) for action, row in self.bindings.items()}
        self.devices = devices
        for action, controls in self.bindings.items():
            controls.menu.configure(values=[self.tr("None"), *(device.label for device in devices)])
            self.select_device(controls, previous[action])
            self.update_button(action)

    def refresh_devices(self):
        self.log_devices = read_devices(self.config.with_name("dcs-eyes.log"))
        self.update_devices(self.log_devices if self.source_devices is None else self.source_devices)

    def update_record_buttons(self):
        for name, controls in self.bindings.items():
            current = self.recording_request is not None and self.recording_request.action == name
            enabled = self.recording_available and (current or self.recording_request is None)
            controls.record.configure(text=self.tr("Cancel" if current else "Record stick"),
                                      state="normal" if enabled else "disabled")

    def record_button(self, action):
        request = self.recording_request
        if request is not None:
            if request.action == action:
                self.cancel_recording()
            return
        if not self.recording_available:
            return
        self.recording_id = self.recording_id % MAX_RECORD_ID + 1
        if not self.telemetry.recording_command("record", self.recording_id):
            self.set_recording_available(False)
            return
        self.recording_request = RecordingRequest(self.recording_id, action, time.monotonic() + RECORD_GRACE_SECONDS)
        self.recording_status.set(self.tr("Starting joystick recording…"))
        self.update_record_buttons()

    def finish_recording(self, message):
        self.recording_request = None
        self.recording_status.set(self.tr(message))
        self.update_record_buttons()

    def cancel_recording(self, message="Joystick recording cancelled."):
        if self.recording_request is not None:
            self.telemetry.recording_command("cancel", self.recording_request.id)
            self.finish_recording(message)

    def set_recording_available(self, available):
        if self.recording_available == available:
            return
        self.recording_available = available
        if self.recording_request is not None and not available:
            self.finish_recording("DCS disconnected. Joystick recording stopped.")
        elif available:
            self.recording_status.set(self.tr("Choose Record stick and press a joystick button."))
        else:
            self.recording_status.set(self.tr("Start DCS in VR to record a joystick button."))
        self.update_record_buttons()

    def handle_recording(self, result):
        request = self.recording_request
        if request is None or result is None or result.id != request.id:
            return
        label = next(label for label, action in ACTIONS if action == request.action)
        action = self.tr(label) if self.language == "zh-CN" else label.lower()
        if result.status == "listening":
            self.recording_status.set(self.tr("Press a joystick button for {action}.", action=action))
        elif result.status == "captured":
            controls = self.bindings[request.action]
            self.select_device(controls, result.device.guid, result.device.label)
            controls.button.set(str(result.button))
            self.settings_status.set(self.tr("Select Save changes to use the recorded button."))
            self.finish_recording(self.tr("Recorded {device} button {button} for {action}.",
                                          device=result.device.name, button=result.button, action=action))
        else:
            messages = {"cancelled": "Joystick recording cancelled.",
                        "unavailable": "Joystick recording is unavailable. Check your controller and DCS session.",
                        "timeout": "No joystick button was captured. Choose Record to try again."}
            self.finish_recording(messages[result.status])

    def calibration_values(self):
        return {key: value.get() for key, value in self.headset_calibration.items()}

    def calibration_edits(self):
        return {key: value for key, value in self.calibration_values().items()
                if value != self.calibration_baseline.get(key)}

    def update_calibration_status(self, *_args):
        message = (self.tr("Unsaved calibration changes. Select Save changes to apply.")
                   if self.calibration_edits() else self.saved_calibration_status)
        self.calibration_status.set(message)

    def load_calibration_values(self, values, valid, status):
        self.calibration_baseline = values
        self.calibration_valid = valid
        self.saved_calibration_status = status
        for key, value in values.items():
            self.headset_calibration[key].set(value)
        self.update_calibration_status()
        self.update_setup()

    def refresh_headset_calibration(self):
        try:
            with settings_mutex():
                values, valid, status = read_headset_calibration(SettingsFile.read(self.config), self.config, self.tr)
            if self.calibration_edits():
                self.calibration_valid = valid
                self.update_setup()
            else:
                self.load_calibration_values(values, valid, status)
        except (OSError, UnicodeError) as error:
            self.calibration_status.set(self.tr(
                "Could not refresh the saved calibration. {error} Select Reload settings to retry.", error=error))

    def open_cockpit_window(self):
        if self.cockpit_window and self.cockpit_window.root.winfo_exists():
            self.cockpit_window.root.lift()
        else:
            self.cockpit_window = CockpitWindow(self.root, self.config.parent, self.tr)

    def refresh_deployment(self):
        if self.deployment is None or self.deployment_pending:
            return
        tr = self.tr
        try:
            active = registered_layers()
            installed = Layer.read(self.deployment.manifest)
            bundled = self.deployment.bundled
            canonical_registered = any(layer.manifest == self.deployment.manifest for layer in active)
            self.setup_install_ready = bool(active)
            summary = "DCS Eyes is not installed"
            hint = "Close DCS, then install the plug-in for VR."
            if canonical_registered:
                hook = hook_status(self.deployment.directory, tr)
                status = tr("Installed {version} · {hook}", version=installed.label, hook=hook)
                summary = tr("Installed · {version}", version=installed.label)
                hint = ("Start DCS in VR and enable Use Mouse in the DCS VR settings."
                        if hook != tr("Saved Games hook missing") else "Close DCS and choose Repair to reconnect the game.")
            elif active:
                status = tr("Registered outside the standard folder · {version}", version=active[0].label)
                summary = tr("Installed in a custom folder · {version}", version=active[0].label)
                hint = "Start DCS in VR. Diagnostics shows which settings file is in use."
            elif installed:
                status = tr("Files for {version} present · OpenXR registration or DLL missing", version=installed.label)
                summary = "Installation needs repair"
                hint = "Close DCS, then choose Repair."
            else:
                status = tr("OpenXR layer is not installed")
            if len(active) > 1:
                status += " · " + tr("{count} active manifests", count=len(active))
            if bundled:
                status += " · " + tr("Bundled {version}", version=bundled.label)
            if self.deployment_profile:
                status += "\n" + tr("Additional profile {path}", path=self.deployment_profile)
            self.deployment_status.set(status)
            newer = bundled and installed and installed.implementation > bundled.implementation
            action = "Install" if not installed else (
                "Update" if bundled and bundled.implementation > installed.implementation else "Repair")
            if not bundled:
                hint = "Open the standalone DCS Eyes installer to manage installation."
            elif action == "Update":
                hint = tr("Version {version} is ready. Close DCS before updating.", version=bundled.label)
            self.setup_install_status.set(tr(summary))
            self.setup_install_hint.set(tr(hint))
            self.install_button.configure(text=tr(f"{action} DCS Eyes"), state="normal" if bundled and not newer else "disabled")
            self.remove_button.configure(state="normal" if bundled and installed else "disabled")
            self.profile_button.configure(state="normal" if bundled else "disabled")
            path = self.deployment.config_path(active)
            if path != self.config and self.reported_config_path is None:
                if self.baseline is None or (self.form_values() == self.baseline and not self.calibration_edits()):
                    self.set_config_path(path)
        except (OSError, UnicodeError, ValueError) as error:
            self.setup_install_ready = False
            self.deployment_status.set(tr("Could not inspect the installation. {error}", error=error))
            self.setup_install_status.set(tr("Installation status unavailable"))
            self.setup_install_hint.set(tr("Open Advanced and refresh the installation to try again."))
            self.install_button.configure(state="disabled")
            self.remove_button.configure(state="disabled")
        self.update_setup()

    def select_profile(self):
        selected = filedialog.askdirectory(parent=self.root, title=self.tr("Select a DCS Saved Games profile"))
        if selected:
            self.deployment_profile = Path(selected)
            self.refresh_deployment()

    def deploy(self, action):
        if self.deployment_pending:
            return
        if action == "uninstall" and not messagebox.askyesno(
                self.tr("Remove DCS Eyes"),
                self.tr("Remove the OpenXR layer and Saved Games hook? Settings and logs will be kept."),
                parent=self.root):
            return
        self.deployment_pending = True
        self.install_button.configure(state="disabled")
        self.remove_button.configure(state="disabled")
        self.profile_button.configure(state="disabled")
        self.update_edit_buttons()
        message = self.tr("Installing DCS Eyes…" if action == "install" else "Removing DCS Eyes…")
        self.deployment_status.set(message)
        self.setup_install_status.set(message)
        self.setup_install_hint.set("")
        profile = self.deployment_profile if action == "install" else None

        def work():
            try:
                self.deployment.run(action, profile)
            except (OSError, ValueError) as error:
                self.deployment_results.put(str(error))
            else:
                self.deployment_results.put(None)

        threading.Thread(target=work, name="DCS Eyes deployment").start()

    def finish_deployment(self):
        try:
            error = self.deployment_results.get_nowait()
        except Empty:
            return
        self.deployment_pending = False
        self.refresh_deployment()
        self.update_edit_buttons()
        if error:
            messagebox.showerror(self.tr("DCS Eyes installation"), self.tr(error), parent=self.root)
        elif self.baseline is not None and self.form_values() == self.baseline and not self.calibration_edits():
            self.load_settings()

    def set_config_path(self, path):
        self.config = path
        self.config_path_label.set(str(path))
        self.log_devices = read_devices(path.with_name("dcs-eyes.log"))
        self.load_settings()

    def follow_running_layer(self, sample):
        reported = sample.config_path if sample else None
        if reported != self.reported_config_path:
            previous_mismatch = self.active_config_mismatch
            self.reported_config_path = reported
            self.active_config_mismatch = False
            if reported:
                try:
                    path = Path(reported).resolve()
                    if path != self.config:
                        registered = self.deployment and any(layer.config == path for layer in registered_layers())
                        clean = self.baseline is None or (
                            self.form_values() == self.baseline and not self.calibration_edits())
                        if registered and clean and not self.deployment_pending:
                            self.set_config_path(path)
                        else:
                            self.active_config_mismatch = True
                except (OSError, ValueError):
                    self.active_config_mismatch = True
            self.update_edit_buttons()
            if self.active_config_mismatch:
                self.settings_status.set(self.tr("DCS is using a different settings file. See Diagnostics."))
            elif previous_mismatch:
                self.settings_status.set(self.tr("Settings are ready to edit."))
        version = self.tr("Running {version}", version=sample.plugin_version) if sample and sample.plugin_version else ""
        if self.active_config_mismatch:
            mismatch = self.tr("DCS uses {path}. Settings editing is disabled for this session.", path=reported)
            version = f"{version} · {mismatch}" if version else mismatch
        self.live_install_status.set(version)

    def update_edit_buttons(self):
        blocked = self.deployment_pending or self.active_config_mismatch
        self.save_button.state(["disabled"] if blocked or self.baseline is None else ["!disabled"])
        self.reset_button.state(["disabled"] if blocked else ["!disabled"])

    def reset_config(self):
        if self.deployment_pending or self.active_config_mismatch:
            return
        do_reset = messagebox.askyesno(
            self.tr("Reset config"),
            self.tr("Delete all saved bindings, tuning, calibration, and custom aircraft maps? "
                    "An installed DCS Eyes will start again with its built-in settings."),
            parent=self.root)
        if not do_reset or self.deployment_pending or self.active_config_mismatch:
            return
        self.cancel_recording()
        self.cancel_keyboard_recording()
        try:
            installed = any(layer.config == self.config for layer in registered_layers())
            if not installed and self.deployment is not None:
                layer = Layer.read(self.deployment.manifest)
                installed = bool(layer and layer.config == self.config and layer.dll.is_file())
            reset_configuration(self.config, installed)
        except OSError as error:
            messagebox.showerror(self.tr("Reset config"), self.tr("Could not reset settings. {error}", error=error),
                                 parent=self.root)
            return
        if self.load_settings():
            self.show_page("Setup")
            self.page_canvases["Setup"].yview_moveto(0)
            self.settings_status.set(self.tr("Settings reset to defaults." if installed else "Saved settings cleared."))

    def load_settings(self):
        self.cancel_recording()
        self.cancel_keyboard_recording()
        try:
            with settings_mutex():
                document = SettingsFile.read(self.config)
                values = {pair: document.get(*pair, default) for pair, default in DEFAULTS.items()}
                calibration, valid, calibration_status = read_headset_calibration(document, self.config, self.tr)
        except (OSError, UnicodeError) as error:
            self.settings_status.set(self.tr("Could not read settings. {error}", error=error))
            self.baseline = None
            self.calibration_valid = False
            self.update_edit_buttons()
            self.update_setup()
            if not self.preview_is_live:
                self.show_snap_status(None)
            return False
        for action, controls in self.bindings.items():
            key = values["Bindings", f"{action}Key"]
            controls.key.set("" if key.casefold() == "none" else key)
            device, separator, button = values["Bindings", f"{action}Joystick"].rpartition(":")
            if not separator:
                device, button = button.strip() or "none", "1"
            self.select_device(controls, device)
            controls.button.set(button)
            self.update_binding(action)
        for key, value in self.gaze.items():
            value.set(values["Gaze", key])
        self.cockpit_depth_correction.set(setting_enabled(values[COCKPIT_DEPTH_SETTING]))
        self.show_depth_in_vr.set(setting_enabled(values[SHOW_COCKPIT_DEPTH_SETTING]))
        self.show_menu_surfaces_in_vr.set(setting_enabled(values[SHOW_MENU_SURFACES_SETTING]))
        self.show_gaze_target_in_vr.set(setting_enabled(values[SHOW_GAZE_TARGET_SETTING]))
        self.menu_override_toggle.set(setting_enabled(values[MENU_OVERRIDE_TOGGLE_SETTING]))
        self.cockpit_snap.set(setting_enabled(values[COCKPIT_SNAP_SETTING]))
        self.only_cockpit_controls.set(setting_enabled(values[ONLY_COCKPIT_CONTROLS_SETTING]))
        self.cockpit_snap_degrees.set(values[COCKPIT_SNAP_DEGREES_SETTING])
        self.show_cockpit_snap.set(setting_enabled(values[SHOW_COCKPIT_SNAP_SETTING]))
        self.baseline = self.form_values()
        self.load_calibration_values(calibration, valid, calibration_status)
        self.update_edit_buttons()
        if not self.preview_is_live:
            self.show_snap_status(None)
        message = "Settings loaded." if document.exists else "Select Save changes to create your settings."
        self.settings_status.set(self.tr(message))
        return True

    def form_values(self):
        values = {}
        for action in self.bindings:
            values["Bindings", f"{action}Key"], values["Bindings", f"{action}Joystick"] = self.binding_values(action)
        values.update({("Gaze", key): value.get() for key, value in self.gaze.items()})
        values[COCKPIT_DEPTH_SETTING] = self.cockpit_depth_correction.get()
        values[SHOW_COCKPIT_DEPTH_SETTING] = self.show_depth_in_vr.get()
        values[SHOW_MENU_SURFACES_SETTING] = self.show_menu_surfaces_in_vr.get()
        values[SHOW_GAZE_TARGET_SETTING] = self.show_gaze_target_in_vr.get()
        values[MENU_OVERRIDE_TOGGLE_SETTING] = self.menu_override_toggle.get()
        values[COCKPIT_SNAP_SETTING] = self.cockpit_snap.get()
        values[ONLY_COCKPIT_CONTROLS_SETTING] = self.only_cockpit_controls.get()
        values[COCKPIT_SNAP_DEGREES_SETTING] = self.cockpit_snap_degrees.get()
        values[SHOW_COCKPIT_SNAP_SETTING] = self.show_cockpit_snap.get()
        return values

    def save_settings(self):
        if self.baseline is None or self.deployment_pending or self.active_config_mismatch:
            return
        if self.recording_request is not None:
            self.settings_status.set(self.tr("Finish or cancel joystick recording before saving."))
            return
        raw = self.form_values()
        calibration_edits = self.calibration_edits()
        values = {}
        try:
            for action_label, action in ACTIONS:
                label = self.tr("{action} keyboard", action=self.tr(action_label))
                key = "Bindings", f"{action}Key"
                values[key] = validate_keyboard(raw[key])
                label = self.tr("{action} joystick", action=self.tr(action_label))
                key = "Bindings", f"{action}Joystick"
                values[key] = validate_joystick(*raw[key])
                if raw[key] != self.baseline[key] and values[key] != "none":
                    device_key, button = values[key].rsplit(":", 1)
                    device = next((item for item in self.devices
                                   if device_key.casefold() in (item.guid.casefold(), item.index)), None)
                    if device is not None and device.buttons and int(button) > device.buttons:
                        raise ValueError(self.tr("{device} reports {count} buttons.", device=device.name, count=device.buttons))
            for label, field, low, high in (*GAZE_FIELDS, *PAUSE_MENU_FIELDS):
                key = "Gaze", field
                values[key] = validate_gaze(raw[key], low, high, self.tr)
            values[COCKPIT_DEPTH_SETTING] = "1" if raw[COCKPIT_DEPTH_SETTING] else "0"
            values[SHOW_COCKPIT_DEPTH_SETTING] = "1" if raw[SHOW_COCKPIT_DEPTH_SETTING] else "0"
            values[SHOW_MENU_SURFACES_SETTING] = "1" if raw[SHOW_MENU_SURFACES_SETTING] else "0"
            for key in (SHOW_GAZE_TARGET_SETTING, MENU_OVERRIDE_TOGGLE_SETTING):
                values[key] = "1" if raw[key] else "0"
            values[COCKPIT_SNAP_SETTING] = "1" if raw[COCKPIT_SNAP_SETTING] else "0"
            values[ONLY_COCKPIT_CONTROLS_SETTING] = "1" if raw[ONLY_COCKPIT_CONTROLS_SETTING] else "0"
            values[SHOW_COCKPIT_SNAP_SETTING] = "1" if raw[SHOW_COCKPIT_SNAP_SETTING] else "0"
            label = "Snap angle"
            values[COCKPIT_SNAP_DEGREES_SETTING] = validate_gaze(raw[COCKPIT_SNAP_DEGREES_SETTING], 0.0, 10.0, self.tr)
            with settings_mutex():
                document = SettingsFile.read(self.config)
                updates = {key: value for key, value in values.items()
                           if not document.exists or raw[key] != self.baseline[key]}
                calibration_updates = {}
                if calibration_edits:
                    latest, valid, _ = read_headset_calibration(document, self.config)
                    calibration = latest if valid else self.calibration_values()
                    calibration.update(calibration_edits)
                    calibration_updates["Version"] = "1"
                    for label, key, _, low, high, _ in CALIBRATION_FIELDS:
                        calibration_updates[key] = validate_gaze(calibration[key], low, high, self.tr)
                for pair, value in updates.items():
                    document.set(*pair, value)
                if calibration_updates:
                    document.replace_fields(CALIBRATION_SECTION, calibration_updates)
                removed = sum(document.remove_fields(section, keys) for section, keys in RETIRED_SETTINGS.items())
                changed = bool(updates or calibration_updates or removed)
                if changed:
                    document.save(self.config)
            if self.load_settings():
                self.settings_status.set(self.tr("Settings saved." if changed else "There are no changes to save."))
        except ValueError as error:
            self.settings_status.set(self.tr("{label}. {error}", label=self.tr(label), error=self.tr(str(error))))
        except (OSError, UnicodeError) as error:
            self.settings_status.set(self.tr("Could not save settings. {error}", error=error))

    def update_live(self):
        if self.deployment_pending:
            self.finish_deployment()
        status, samples = self.telemetry.snapshot()
        connected = status == "Connected"
        setup_changed = self.dcs_connected != connected
        self.dcs_connected = connected
        progress = self.calibration_progress
        connection = self.tr("DCS connected" if connected else "Waiting for DCS")
        if self.connection_status.get() != connection:
            self.connection_status.set(connection)
            self.connection_label.configure(style="Connected.Sidebar.TLabel" if connected else "Status.Sidebar.TLabel")
        if setup_changed:
            if connected:
                self.eye_gaze_status.set(self.tr("OpenXR Gaze Interaction · Checking"))
                self.eye_gaze_label.pack(anchor="w", pady=(3, 0))
            else:
                self.eye_gaze_label.pack_forget()
        if status != "Connected":
            self.set_recording_available(False)
        if samples:
            self.last_sample = time.monotonic()
            self.preview_is_live = True
            latest = samples[-1]
            eye_gaze_labels = {
                "not_detected": "OpenXR Gaze Interaction · Extension not detected",
                "unavailable": "OpenXR Gaze Interaction · Detected, unavailable",
                "waiting": "OpenXR Gaze Interaction · Detected, waiting for tracked gaze",
                "available": "OpenXR Gaze Interaction · Detected and available",
            }
            message = self.tr(eye_gaze_labels.get(latest.eye_gaze_interaction,
                                                 "OpenXR Gaze Interaction · Status unavailable"))
            if self.eye_gaze_status.get() != message:
                self.eye_gaze_status.set(message)
            self.follow_running_layer(latest)
            self.set_recording_available(latest.recording_supported)
            self.source_devices = latest.devices
            self.update_devices(latest.devices)
            for sample in samples:
                if sample.view != self.live_view:
                    self.gaze_plot.add(None)
                    self.cursor_plot.add(None)
                    self.live_view = sample.view
                self.gaze_plot.add(sample.gaze)
                self.cursor_plot.add(sample.cursor, sample.target)
                self.handle_recording(sample.recording)
                calibration_saved = sample.calibration is not None and sample.calibration.state == "saved"
                if calibration_saved and not self.calibration_saved_seen and not self.active_config_mismatch:
                    self.refresh_headset_calibration()
                self.calibration_saved_seen = calibration_saved
            self.show_sample(latest)
            self.calibration_progress = (latest.calibration.point if latest.calibration is not None
                                         and latest.calibration.state == "collecting" else None)
        elif self.preview_is_live and (status != "Connected" or time.monotonic() - self.last_sample > 1.5):
            self.last_sample = 0.0
            self.preview_is_live = False
            self.calibration_saved_seen = False
            self.live_view = None
            self.source_devices = None
            self.update_devices(self.log_devices)
            self.gaze_plot.add(None)
            self.cursor_plot.add(None)
            self.follow_running_layer(None)
            self.show_sample(None)
            self.calibration_progress = None
        if setup_changed or progress != self.calibration_progress:
            self.update_setup()
        if self.recording_request is not None and time.monotonic() >= self.recording_request.deadline:
            self.cancel_recording("No joystick button was captured. Choose Record to try again.")
        self.live_job = self.root.after(33, self.update_live)

    def show_sample(self, sample):
        tr = self.tr
        if self.active_page == "Diagnostics":
            self.gaze_plot.redraw()
            self.cursor_plot.redraw()
        self.show_snap_status(sample)
        if sample is None:
            self.activity_status.set(tr("Live data is unavailable"))
            self.view_status.set("")
            self.depth_status.set("")
            self.gaze_value.set(tr("Yaw —   Pitch —"))
            self.cursor_value.set("X —   Y —")
            return
        labels = {"waiting": "Waiting for OpenXR", "unsupported": "Eye tracking is unavailable",
                  "inactive": "Waiting for active OpenXR frames", "no_gaze": "No valid gaze sample",
                  "tracking": "Tracking gaze"}
        message = tr(labels.get(sample.status, "Waiting for gaze"))
        if not sample.enabled:
            mode = "Preview only. Gaze control is disabled."
        elif not sample.xr_focused or not sample.foreground:
            mode = "Preview only. DCS needs headset and window focus."
        elif sample.cursor is None:
            mode = "Cursor control enabled. Waiting for a valid target."
        else:
            mode = "Cursor control enabled."
        if sample.calibration is not None:
            if sample.calibration.state == "collecting":
                message = tr("Headset calibration")
                if sample.calibration.point is not None:
                    message += " · " + tr("Point {point} of 9", point=sample.calibration.point)
                mode = "Gaze mouse paused."
            else:
                results = {"saved": "Headset calibration saved", "failed": "Headset calibration failed",
                           "cancelled": "Headset calibration cancelled", "unavailable": "Headset calibration unavailable"}
                message = tr(results.get(sample.calibration.state, message))
        self.activity_status.set(f"{message}\n{tr(mode)}")
        view_labels = {"menu": "Menu mapping · Yaw and pitch in OpenXR tracking space",
                       "cockpit": "Cockpit mapping · Yaw and pitch in the headset view"}
        menu_labels = {"surface": "Menu surface mapping", "projection": "Menu projection mapping",
                       "legacy": "Menu angular fallback", "pause": "Pause menu · Angular mapping",
                       "panel": "In-mission panel · Angular mapping"}
        view_message = view_labels.get(sample.view, "Gaze reference unavailable")
        self.view_status.set(tr(menu_labels.get(sample.menu_mapping, view_message)))
        depth_labels = {"off": "Stereo depth is off.",
                        "menu": "Stereo depth is unavailable in this view.",
                        "waiting": "Waiting for stereo depth. Using standard gaze mapping.",
                        "unavailable": "Stereo depth unavailable. Using standard gaze mapping."}
        depth_message = tr(depth_labels.get(sample.depth_state, ""))
        surface = sample.menu_mapping == "surface"
        source = tr("Menu surface depth" if surface else "Stereo depth estimate")
        if sample.depth_metres is not None:
            depth_message = f"{source} · {sample.depth_metres:.2f} m"
        elif sample.depth_state == "active":
            depth_message = tr("{source} available.", source=source)
        elif surface and sample.depth_state == "waiting":
            depth_message = tr("Waiting for gaze on the menu surface.")
        self.depth_status.set(depth_message)
        self.gaze_value.set(tr("Yaw {yaw:.1f}°   Pitch {pitch:.1f}°", yaw=sample.gaze[0], pitch=sample.gaze[1])
                            if sample.gaze else tr("Yaw —   Pitch —"))
        self.cursor_value.set("X {:.1%}   Y {:.1%}".format(*sample.cursor) if sample.cursor else "X —   Y —")

    def show_snap_status(self, sample):
        tr = self.tr
        prefix = tr("Cockpit snap") + " · "
        if sample is None or sample.snap_state is None:
            settings = self.baseline or {}
            if not (settings.get(COCKPIT_SNAP_SETTING) or settings.get(SHOW_COCKPIT_SNAP_SETTING)):
                self.snap_status.set("")
            elif sample is None:
                self.snap_status.set(prefix + tr("Waiting for live data."))
            elif sample.view == "menu":
                self.snap_status.set(prefix + tr("Enter the cockpit to see status."))
            else:
                self.snap_status.set(prefix + tr("No status received from DCS Eyes."))
            return
        snap_labels = {"waiting": "Waiting for the DCS cockpit camera.",
                       "unsupported": "Cockpit positions are unavailable for this aircraft.",
                       "unavailable": "Cockpit camera or seat is unavailable.",
                       "registering": "Measuring the airborne cockpit pose.",
                       "ready": "No cockpit control within the snap angle.",
                       "debug": "Cockpit points shown. Cursor snapping is off.",
                       "active": "Snapped to a cockpit control."}
        snap_message = tr(snap_labels.get(sample.snap_state, ""))
        if sample.snap_issue:
            snap_message = tr(sample.snap_issue)
        elif sample.snap_control:
            snap_message = tr("Snapped to {control}", control=sample.snap_control)
        if sample.snap_candidates is not None:
            if sample.snap_state == "debug":
                snap_message = tr("Cursor snapping is off.")
            points = "{count} candidate point" if sample.snap_candidates == 1 else "{count} candidate points"
            snap_message += "\n" + tr(points, count=sample.snap_candidates)
        self.snap_status.set(prefix + snap_message)

    def close(self):
        if self.deployment_pending:
            return
        self.cancel_keyboard_recording()
        self.root.after_cancel(self.live_job)
        self.telemetry.close()
        self.root.destroy()


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--config", type=Path, help="edit a specific INI for development")
    parser.add_argument("--language", choices=LANGUAGES, help="override the Windows display language")
    parser.add_argument("--scan-cockpits", action="store_true", help=argparse.SUPPRESS)
    parser.add_argument("--catalog-directory", type=Path, help=argparse.SUPPRESS)
    parser.add_argument("--dcs", type=Path, help=argparse.SUPPRESS)
    parser.add_argument("--profile", type=Path, help=argparse.SUPPRESS)
    args = parser.parse_args()
    if args.scan_cockpits:
        if not args.catalog_directory or not args.dcs:
            parser.error("The cockpit scan requires a catalog directory and DCS installation.")
        # Suppress Windows crash dialogs in the independent worker and its Lua subprocess.
        ctypes.windll.kernel32.SetErrorMode(0x0001 | 0x0002 | 0x8000)
        return cockpit_config.scan_cockpits(args.catalog_directory, args.dcs, args.profile)
    deployment = None if args.config else Deployment()
    config = args.config.expanduser().resolve() if args.config else deployment.config_path(registered_layers())
    with bundled_tk_libraries():
        root = tk.Tk()
        SettingsWindow(root, config, Telemetry(), deployment, args.language or system_language())
        root.mainloop()


if __name__ == "__main__":
    sys.exit(main())
