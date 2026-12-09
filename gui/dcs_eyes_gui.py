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
from tkinter import filedialog, messagebox, ttk
from typing import Optional

from deployment import Deployment, Layer, SETTINGS, registered_layers, hook_status
import cockpit_config


ACTIONS = (
    ("Toggle gaze", "Toggle", "Ctrl+Alt+F8"),
    ("Left click", "LeftClick", "Ctrl+Alt+F9"),
    ("Right click", "RightClick", "Ctrl+Alt+F10"),
    ("Recenter menu", "MenuRecenter", "LWin+C"),
    ("Hold menu mapping", "MenuOverride", "Ctrl+Alt+F11"),
)
GAZE_FIELDS = (
    ("Smoothing (ms)", "SmoothMilliseconds", "35", 0.0, 1000.0),
    ("Horizontal offset", "OffsetX", "-0.05", -1.0, 1.0),
    ("Vertical offset", "OffsetY", "0", -1.0, 1.0),
    ("Horizontal scale", "ScaleX", "1.2", 0.01, 10.0),
    ("Vertical scale", "ScaleY", "1.3", 0.01, 10.0),
    ("Snap X gain", "CockpitSnapGainX", "1.5", 0.01, 10.0),
    ("Snap Y gain", "CockpitSnapGainY", "1.1428571428571428", 0.01, 10.0),
    ("Head drag gain", "HeadDragGain", "1", 0.01, 10.0),
    ("Head scroll gain (notches/rad)", "HeadScrollGain", "12", 0.01, 120.0),
)
CALIBRATION_SECTION = "Calibration"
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
COCKPIT_SNAP_SETTING = ("Gaze", "CockpitSnap")
COCKPIT_SNAP_DEGREES_SETTING = ("Gaze", "CockpitSnapDegrees")
SHOW_COCKPIT_SNAP_SETTING = ("Gaze", "ShowCockpitSnapInVr")
DEFAULTS = {
    ("Bindings", action + suffix): default
    for _, action, key in ACTIONS
    for suffix, default in (("Key", key), ("Joystick", "none"))
}
DEFAULTS.update({("Gaze", key): default for _, key, default, _, _ in GAZE_FIELDS})
DEFAULTS.update({COCKPIT_DEPTH_SETTING: "0", SHOW_COCKPIT_DEPTH_SETTING: "0"})
DEFAULTS.update({COCKPIT_SNAP_SETTING: "0", COCKPIT_SNAP_DEGREES_SETTING: "1.5", SHOW_COCKPIT_SNAP_SETTING: "0"})
HEADER = re.compile(r"^\s*\[([^\]\r\n]+)\]\s*(?:[;#].*)?$")
GUID = r"\{[0-9A-F]{8}-[0-9A-F]{4}-[0-9A-F]{4}-[0-9A-F]{4}-[0-9A-F]{12}\}"
DEVICE_LOG = re.compile(rf"^DirectInput joystick (\d+) ({GUID}) (.+)$", re.IGNORECASE)
LAYER_LOG_PREFIX = re.compile(r"^\[[^\]]+\] \[DCS Eyes [^\]]+\] ")
NAMED_KEYS = set(
    "INSERT DELETE HOME END PAGEUP PAGEDOWN SPACE TAB ENTER BACKSPACE ESCAPE "
    "LEFT RIGHT UP DOWN LSHIFT RSHIFT LCTRL RCTRL LALT RALT".split()
)
MODIFIERS = {"CTRL", "ALT", "SHIFT", "WIN", "LWIN", "RWIN"}
HOST = "127.0.0.1"
PORT = 47865
MAX_LINE = 64 * 1024
MAX_RECORD_ID = 0xFFFFFFFF
RECORD_GRACE_SECONDS = 15
SETTINGS_MUTEX = r"Local\DcsEyes.Settings"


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

    def replace_fields(self, section, fields):
        keys = {key.casefold() for key in fields}
        indices = [index for index, key, _ in self.section_entries(section) if key in keys]
        for index in reversed(indices):
            del self.lines[index]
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


def validate_keyboard(text):
    value = text.strip()
    if not value or value.casefold() == "none":
        return "none"
    *modifiers, key = value.upper().split("+")
    if any(modifier not in MODIFIERS for modifier in modifiers) or len(set(modifiers)) != len(modifiers):
        raise ValueError("Use Ctrl, Alt, Shift, Win, LWin, or RWin once per modifier.")
    if key in NAMED_KEYS or re.fullmatch(r"[A-Z0-9]|NUMPAD[0-9]", key):
        return value
    if re.fullmatch(r"F[0-9]+", key) and 1 <= int(key[1:]) <= 24:
        return value
    if re.fullmatch(r"0X[0-9A-F]+", key):
        code = int(key[2:], 16)
        if 0 <= code <= 0xFE and (code or not modifiers):
            return value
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


def validate_gaze(value, low, high):
    value = value.strip()
    if re.fullmatch(r"[+-]?(?:[0-9]+(?:\.[0-9]*)?|\.[0-9]+)(?:[eE][+-]?[0-9]+)?", value):
        number = float(value)
        if math.isfinite(number) and low <= number <= high:
            return value
    raise ValueError(f"Enter a number from {low:g} to {high:g}.")


def setting_enabled(value):
    try:
        return float(validate_gaze(value, 0.0, 1.0)) == 1.0
    except ValueError:
        return False


def read_headset_calibration(document, path):
    legacy = not document.has_section(CALIBRATION_SECTION)
    if legacy:
        try:
            document = SettingsFile.read(path.with_name("dcs-eyes-calibration.ini"))
        except (OSError, UnicodeError) as error:
            values = {key: default for _, key, default, *_ in CALIBRATION_FIELDS}
            return values, False, f"Could not read legacy headset calibration. {error}"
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
        return values, True, status
    if document.has_section(CALIBRATION_SECTION):
        return values, False, "Stored calibration is incomplete or invalid. Check the values before saving."
    return values, False, "No saved headset calibration. Showing defaults."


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

    @classmethod
    def decode(cls, data):
        fields = json.loads(data)
        if not isinstance(fields, dict) or fields.get("version") != 1 or fields.get("type") != "snapshot":
            raise ValueError("Unrecognized telemetry message.")
        devices = tuple(device for item in fields.get("devices", ()) if (device := Device.decode(item)) is not None)
        view = fields.get("view")
        menu_mapping = fields.get("menu_mapping")
        if menu_mapping not in ("surface", "projection", "legacy", "loadout"):
            menu_mapping = None
        depth_state = fields.get("depth_state")
        if depth_state not in ("off", "menu", "waiting", "unavailable", "active"):
            depth_state = None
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
                   fields.get("plugin_version") if isinstance(fields.get("plugin_version"), str) else None)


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
        super().__init__(parent, width=350, height=140, background="#f5f8fc", highlightthickness=0)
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
        left, top, right, bottom = 30, 20, width - 22, height - 22
        if right <= left or bottom <= top:
            return
        self.create_rectangle(left, top, right, bottom, fill="#ffffff", outline="#b7c4d4")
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
            self.create_oval(x - 4, y - 4, x + 4, y + 4, fill="#085bba", outline="#085bba")


@dataclass
class BindingControls:
    key: tk.StringVar
    device: tk.StringVar
    button: tk.StringVar
    menu: ttk.Combobox
    spin: ttk.Spinbox
    record: ttk.Button
    device_key: str = "none"
    device_label: str = "None"


@dataclass(frozen=True)
class RecordingRequest:
    id: int
    action: str
    deadline: float


class CockpitWindow:
    def __init__(self, parent, directory):
        self.root = tk.Toplevel(parent)
        self.root.title("Cockpit configurations")
        self.root.geometry("740x430")
        self.directory = directory
        self.dcs = cockpit_config.export_cockpit.default_dcs_folder()
        self.entries = []
        self.files = None
        self.status = tk.StringVar(value="Import a cockpit JSON file or export an installed aircraft module.")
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
            self.table.heading(key, text=label)
            self.table.column(key, width=width)
        scrollbar = ttk.Scrollbar(frame, orient="vertical", command=self.table.yview)
        self.table.configure(yscrollcommand=scrollbar.set)
        self.table.grid(row=0, column=0, sticky="nsew")
        scrollbar.grid(row=0, column=1, sticky="ns")
        buttons = ttk.Frame(frame)
        buttons.grid(row=1, column=0, columnspan=2, sticky="w", pady=(8, 4))
        self.import_button = ttk.Button(buttons, text="Load or update JSON…", command=self.import_file)
        self.import_button.pack(side="left", padx=(0, 6))
        ttk.Button(buttons, text="Save selected JSON as…", command=self.save_file).pack(side="left", padx=(0, 6))
        self.export_button = ttk.Button(buttons, text="Export DCS module…", command=self.export_module)
        self.export_button.pack(side="left")
        ttk.Label(frame, textvariable=self.status, wraplength=690).grid(row=2, column=0, sticky="w")
        ttk.Label(frame, textvariable=self.automatic_status, wraplength=690).grid(row=3, column=0, sticky="w")
        ttk.Label(frame, text=str(directory / cockpit_config.CUSTOM), wraplength=690).grid(row=4, column=0, sticky="w")
        self.root.protocol("WM_DELETE_WINDOW", self.close)
        self.poll()

    def close(self):
        self.root.after_cancel(self.job)
        self.root.destroy()

    def poll(self):
        try:
            error, message = self.results.get_nowait()
        except Empty:
            pass
        else:
            self.export_button.state(["!disabled"])
            self.import_button.state(["!disabled"])
            self.status.set(message if not error else f"Could not export this cockpit. {message}")
        try:
            files = tuple((path, path.stat().st_mtime_ns, path.stat().st_size)
                          for folder in (cockpit_config.DEFAULTS, cockpit_config.CUSTOM)
                          for path in sorted((self.directory / folder).glob("*.json")))
            if files != self.files:
                selected = next(iter(self.table.selection()), "")
                self.entries = cockpit_config.list_cockpits(self.directory)
                for item in self.table.get_children():
                    self.table.delete(item)
                for entry in self.entries:
                    self.table.insert("", "end", iid=entry.unit_type, values=(
                        entry.unit_type, entry.module, entry.controls, "Custom" if entry.custom else "Bundled"))
                if selected and self.table.exists(selected):
                    self.table.selection_set(selected)
                self.files = files
            with (self.directory / cockpit_config.EXPORT_LOG).open("rb") as log:
                log.seek(max(0, log.seek(0, 2) - 8192))
                lines = log.read().decode("utf-8", errors="replace").splitlines()
                self.automatic_status.set(f"Startup scan · {lines[-1]}" if lines else "")
        except FileNotFoundError:
            pass
        except OSError as error:
            self.status.set(str(error))
        self.job = self.root.after(1000, self.poll)

    def import_file(self):
        chosen = filedialog.askopenfilename(parent=self.root, title="Load a cockpit controls JSON",
                                            filetypes=[("Cockpit JSON", "*.json")])
        if chosen:
            try:
                data = cockpit_config.load(Path(chosen))
                _, unit, count = cockpit_config.validate(data)
                cockpit_config.save(data, cockpit_config.installed_path(self.directory, unit))
                self.status.set(f"Saved {unit} with {count} controls.")
            except (OSError, ValueError) as error:
                self.status.set(f"Could not load cockpit file. {error}")

    def save_file(self):
        selected = next(iter(self.table.selection()), None)
        if selected is None:
            self.status.set("Select an aircraft first.")
            return
        chosen = filedialog.asksaveasfilename(parent=self.root, title="Save cockpit controls",
                                             defaultextension=".json", initialfile="controls.json",
                                             filetypes=[("Cockpit JSON", "*.json")])
        if chosen:
            try:
                entry = next(item for item in self.entries if item.unit_type == selected)
                cockpit_config.save(cockpit_config.load(entry.path), Path(chosen))
                self.status.set(f"Saved {entry.unit_type} to {chosen}.")
            except (OSError, ValueError) as error:
                self.status.set(f"Could not save cockpit file. {error}")

    def export_module(self):
        dcs = filedialog.askdirectory(parent=self.root, title="Select the DCS World installation",
                                      initialdir=self.dcs or "")
        if not dcs:
            return
        self.dcs = dcs
        module = filedialog.askdirectory(parent=self.root, title="Select an aircraft module folder",
                                         initialdir=Path(dcs) / "Mods" / "aircraft")
        if not module:
            return
        self.status.set(f"Exporting {Path(module).name}…")
        self.export_button.state(["disabled"])
        self.import_button.state(["disabled"])

        def work():
            try:
                data = cockpit_config.export(Path(dcs), Path(module))
                _, unit, count = cockpit_config.validate(data)
                cockpit_config.save(data, cockpit_config.installed_path(self.directory, unit))
            except (OSError, RuntimeError, ValueError) as error:
                self.results.put((True, str(error)))
            else:
                self.results.put((False, f"Saved {unit} with {count} controls."))

        threading.Thread(target=work, name="Cockpit export").start()


class SettingsWindow:
    def __init__(self, root, config, telemetry, deployment=None):
        self.root = root
        self.config = config
        self.telemetry = telemetry
        self.cockpit_window = None
        self.deployment = deployment
        self.deployment_status = tk.StringVar()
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
        self.cockpit_depth_correction = tk.BooleanVar(value=False)
        self.show_depth_in_vr = tk.BooleanVar(value=False)
        self.cockpit_snap = tk.BooleanVar(value=False)
        self.cockpit_snap_degrees = tk.StringVar(value=DEFAULTS[COCKPIT_SNAP_DEGREES_SETTING])
        self.show_cockpit_snap = tk.BooleanVar(value=False)
        self.baseline = None
        self.last_sample = 0.0
        self.preview_is_live = False
        self.live_view = None
        self.recording_available = False
        self.recording_request = None
        self.recording_id = secrets.randbelow(MAX_RECORD_ID)
        self.settings_status = tk.StringVar()
        self.calibration_status = tk.StringVar()
        self.recording_status = tk.StringVar(value="Start DCS in OpenXR to record joystick buttons.")
        self.connection_status = tk.StringVar(value="Waiting for DCS Eyes")
        self.activity_status = tk.StringVar(value="Live data is unavailable")
        self.view_status = tk.StringVar()
        self.depth_status = tk.StringVar()
        self.snap_status = tk.StringVar()
        self.gaze_value = tk.StringVar(value="Yaw —   Pitch —")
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
        self.root.geometry("1080x710")
        frame = ttk.Frame(self.root, padding=18)
        frame.pack(fill="both", expand=True)
        frame.columnconfigure(0, weight=1, minsize=545)
        frame.columnconfigure(1, weight=1, minsize=325)
        frame.rowconfigure(2, weight=1)

        ttk.Label(frame, text="DCS Eyes", font="TkHeadingFont").grid(row=0, column=0, sticky="w", pady=(0, 12))
        ttk.Label(frame, textvariable=self.connection_status).grid(row=0, column=1, sticky="e", pady=(0, 12))

        if self.deployment is not None:
            install = ttk.LabelFrame(frame, text="OpenXR layer", padding=(10, 6))
            install.grid(row=1, column=0, columnspan=2, sticky="ew", pady=(0, 12))
            ttk.Label(install, textvariable=self.deployment_status, wraplength=900).pack(anchor="w")
            buttons = ttk.Frame(install)
            buttons.pack(anchor="w", pady=(5, 0))
            self.install_button = ttk.Button(buttons, command=lambda: self.deploy("install"))
            self.install_button.pack(side="left", padx=(0, 6))
            self.remove_button = ttk.Button(buttons, text="Remove", command=lambda: self.deploy("uninstall"))
            self.remove_button.pack(side="left", padx=(0, 6))
            self.profile_button = ttk.Button(buttons, text="Select custom profile…", command=self.select_profile)
            self.profile_button.pack(side="left", padx=(0, 6))
            ttk.Button(buttons, text="Refresh", command=self.refresh_deployment).pack(side="left")

        controls = ttk.Frame(frame, padding=(0, 0, 14, 0))
        controls.grid(row=2, column=0, sticky="nsew")
        controls.columnconfigure(0, weight=1)
        controls.rowconfigure(0, weight=1)
        viewport = ttk.Frame(controls)
        viewport.grid(row=0, column=0, sticky="nsew")
        background = ttk.Style(viewport).lookup("TFrame", "background")
        canvas = tk.Canvas(viewport, width=1, height=1, highlightthickness=0, background=background)
        scrollbar = ttk.Scrollbar(viewport, orient="vertical", command=canvas.yview)
        canvas.configure(yscrollcommand=scrollbar.set)
        scrollbar.pack(side="right", fill="y")
        canvas.pack(side="left", fill="both", expand=True)
        form = ttk.Frame(canvas)
        form.columnconfigure(0, weight=1)
        form_item = canvas.create_window(0, 0, window=form, anchor="nw")
        form.bind("<Configure>", lambda _event: canvas.configure(scrollregion=canvas.bbox(form_item)))
        canvas.bind("<Configure>", lambda event: canvas.itemconfigure(form_item, width=event.width))

        def inside_form(widget):
            return str(widget).startswith(f"{form}.")

        def scroll_settings(event):
            if event.delta and (event.widget in (canvas, scrollbar) or inside_form(event.widget)):
                units = max(1, abs(event.delta) // 120)
                canvas.yview_scroll(-units if event.delta > 0 else units, "units")
                return "break"

        def reveal_setting(event):
            if inside_form(event.widget):
                top = event.widget.winfo_rooty() - canvas.winfo_rooty()
                bottom = top + event.widget.winfo_height()
                if top < 0:
                    canvas.yview_moveto((canvas.canvasy(0) + top) / form.winfo_height())
                elif bottom > canvas.winfo_height():
                    canvas.yview_moveto((canvas.canvasy(0) + bottom - canvas.winfo_height()) / form.winfo_height())

        self.root.bind("<MouseWheel>", scroll_settings, add=True)
        self.root.bind("<FocusIn>", reveal_setting, add=True)

        binding_box = ttk.LabelFrame(form, text="Bindings", padding=12)
        binding_box.grid(row=0, column=0, sticky="ew")
        binding_box.columnconfigure(2, weight=1)
        for column, label in enumerate(("Action", "Keyboard", "Joystick device", "Button")):
            ttk.Label(binding_box, text=label).grid(row=0, column=column, sticky="w", padx=(0, 7), pady=(0, 6))
        for row, (label, action, default) in enumerate(ACTIONS, 1):
            key, device, button = tk.StringVar(value=default), tk.StringVar(value="None"), tk.StringVar(value="1")
            ttk.Label(binding_box, text=label).grid(row=row, column=0, sticky="w", padx=(0, 9), pady=4)
            ttk.Entry(binding_box, textvariable=key, width=16).grid(row=row, column=1, sticky="ew", padx=(0, 7))
            menu = ttk.Combobox(binding_box, textvariable=device, width=17, values=("None",))
            menu.grid(row=row, column=2, sticky="ew", padx=(0, 7))
            spin = ttk.Spinbox(binding_box, textvariable=button, from_=1, to=128, width=5)
            spin.grid(row=row, column=3, sticky="ew", padx=(0, 7))
            record = ttk.Button(binding_box, text="Record…", width=9, state="disabled",
                                command=lambda name=action: self.record_button(name))
            record.grid(row=row, column=4, sticky="ew")
            self.bindings[action] = BindingControls(key, device, button, menu, spin, record)
            device.trace_add("write", lambda *_args, name=action: self.update_button(name))
        status_row = len(ACTIONS) + 1
        ttk.Label(binding_box, text="Select a joystick by name, index or GUID. Recenter menu can share DCS's recenter binding.",
                  wraplength=460).grid(row=status_row, column=0, columnspan=5, sticky="w", pady=(7, 0))
        ttk.Label(binding_box, textvariable=self.recording_status, wraplength=460).grid(
            row=status_row + 1, column=0, columnspan=5, sticky="w", pady=(6, 0))
        ttk.Button(binding_box, text="Refresh device list", command=self.refresh_devices).grid(
            row=status_row + 2, column=0, columnspan=5, sticky="w", pady=(6, 0))

        gaze_box = ttk.LabelFrame(form, text="Gaze", padding=12)
        gaze_box.grid(row=1, column=0, sticky="ew", pady=(14, 0))
        for row, (label, key, default, low, high) in enumerate(GAZE_FIELDS):
            value = self.gaze[key] = tk.StringVar(value=default)
            ttk.Label(gaze_box, text=label).grid(row=row, column=0, sticky="w", padx=(0, 12), pady=3)
            ttk.Entry(gaze_box, textvariable=value, width=11).grid(row=row, column=1, sticky="ew")
            ttk.Label(gaze_box, text=f"{low:g} to {high:g}").grid(row=row, column=2, sticky="w", padx=(9, 0))
        ttk.Checkbutton(gaze_box, text="Stereo depth correction (experimental)",
                        variable=self.cockpit_depth_correction).grid(
            row=len(GAZE_FIELDS), column=0, columnspan=3, sticky="w", pady=(6, 0))
        ttk.Checkbutton(gaze_box, text="Show depth in VR", variable=self.show_depth_in_vr).grid(
            row=len(GAZE_FIELDS) + 1, column=0, columnspan=3, sticky="w")
        snap_row = len(GAZE_FIELDS) + 2
        ttk.Checkbutton(gaze_box, text="Snap to cockpit controls", variable=self.cockpit_snap).grid(
            row=snap_row, column=0, sticky="w", pady=(6, 0))
        ttk.Entry(gaze_box, textvariable=self.cockpit_snap_degrees, width=11).grid(
            row=snap_row, column=1, sticky="ew", pady=(6, 0))
        ttk.Label(gaze_box, text="degrees (0 = off)").grid(row=snap_row, column=2, sticky="w", padx=(9, 0), pady=(6, 0))
        ttk.Checkbutton(gaze_box, text="Show snapping points in VR", variable=self.show_cockpit_snap).grid(
            row=snap_row + 1, column=0, columnspan=3, sticky="w")

        headset_box = ttk.LabelFrame(form, text="Headset calibration", padding=12)
        headset_box.grid(row=2, column=0, sticky="ew", pady=(14, 0))
        for row, (label, key, default, low, high, unit) in enumerate(CALIBRATION_FIELDS):
            value = self.headset_calibration[key] = tk.StringVar(value=default)
            ttk.Label(headset_box, text=label).grid(row=row, column=0, sticky="w", padx=(0, 12), pady=3)
            ttk.Entry(headset_box, textvariable=value, width=14).grid(row=row, column=1, sticky="ew")
            ttk.Label(headset_box, text=f"{low:g} to {high:g} {unit}").grid(row=row, column=2, sticky="w", padx=(9, 0))
            value.trace_add("write", self.update_calibration_status)
        ttk.Label(headset_box, textvariable=self.calibration_status, wraplength=435).grid(
            row=len(CALIBRATION_FIELDS), column=0, columnspan=3, sticky="w", pady=(6, 0))

        buttons = ttk.Frame(controls)
        buttons.grid(row=1, column=0, sticky="ew", pady=(14, 6))
        self.save_button = ttk.Button(buttons, text="Save settings", command=self.save_settings)
        self.save_button.pack(side="left", padx=(0, 8))
        ttk.Button(buttons, text="Reload", command=self.load_settings).pack(side="left")
        ttk.Button(buttons, text="Cockpit configurations…", command=self.open_cockpit_window).pack(
            side="left", padx=(8, 0))
        ttk.Label(controls, textvariable=self.settings_status, wraplength=435).grid(row=2, column=0, sticky="w")
        ttk.Label(controls, textvariable=self.config_path_label, wraplength=500).grid(
            row=3, column=0, sticky="w", pady=(5, 0))
        ttk.Label(controls, textvariable=self.live_install_status, wraplength=500).grid(row=4, column=0, sticky="w")

        live = ttk.LabelFrame(frame, text="Live telemetry", padding=12)
        live.grid(row=2, column=1, sticky="nsew")
        live.columnconfigure(0, weight=1)
        live.rowconfigure((5, 7), weight=1)
        ttk.Label(live, textvariable=self.activity_status, wraplength=295).grid(
            row=0, column=0, sticky="w", pady=(0, 6))
        ttk.Label(live, textvariable=self.view_status, wraplength=295).grid(row=1, column=0, sticky="w")
        ttk.Label(live, textvariable=self.depth_status, wraplength=295).grid(row=2, column=0, sticky="w")
        ttk.Label(live, textvariable=self.snap_status, wraplength=295, justify="left").grid(
            row=3, column=0, sticky="w")
        self.gaze_plot = self.place_plot(live, 4, "Gaze angles", self.gaze_value, gaze=True)
        self.cursor_plot = self.place_plot(live, 6, "Projected cursor", self.cursor_value)
        ttk.Label(live, text="○  Target     ●  Cursor position").grid(row=8, column=0, sticky="w", pady=(6, 0))
        self.root.update_idletasks()
        settings_width = max(545, form.winfo_reqwidth() + scrollbar.winfo_reqwidth() + 14)
        frame.columnconfigure(0, minsize=settings_width)
        self.root.minsize(max(920, settings_width + live.winfo_reqwidth() + 36), 680)

    @staticmethod
    def place_plot(parent, row, title, readout, gaze=False):
        heading = ttk.Frame(parent)
        heading.grid(row=row, column=0, sticky="ew", pady=(6, 4))
        ttk.Label(heading, text=title).pack(side="left")
        ttk.Label(heading, textvariable=readout).pack(side="right")
        plot = Plot(parent, gaze=gaze)
        plot.grid(row=row + 1, column=0, sticky="nsew")
        return plot

    def display_device(self, key):
        for device in self.devices:
            if key.casefold() in (device.guid.casefold(), device.index):
                return device.label
        return "None" if not key or key.casefold() == "none" else key

    def selected_device(self, controls):
        choice = controls.device.get().strip()
        if choice == controls.device_label:
            return controls.device_key
        return next((device.guid for device in self.devices if device.label == choice), choice)

    def select_device(self, controls, key, label=None):
        controls.device_key = key
        controls.device_label = label if label is not None else self.display_device(key)
        controls.device.set(controls.device_label)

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
            controls.menu.configure(values=["None", *(device.label for device in devices)])
            self.select_device(controls, previous[action])
            self.update_button(action)

    def refresh_devices(self):
        self.log_devices = read_devices(self.config.with_name("dcs-eyes.log"))
        self.update_devices(self.log_devices if self.source_devices is None else self.source_devices)

    def update_record_buttons(self):
        for name, controls in self.bindings.items():
            current = self.recording_request is not None and self.recording_request.action == name
            enabled = self.recording_available and (current or self.recording_request is None)
            controls.record.configure(text="Cancel" if current else "Record…",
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
        self.recording_status.set("Starting joystick recording…")
        self.update_record_buttons()

    def finish_recording(self, message):
        self.recording_request = None
        self.recording_status.set(message)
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
            self.recording_status.set("Choose Record and press a joystick button.")
        else:
            self.recording_status.set("Start DCS in OpenXR to record joystick buttons.")
        self.update_record_buttons()

    def handle_recording(self, result):
        request = self.recording_request
        if request is None or result is None or result.id != request.id:
            return
        label = next(label for label, action, _ in ACTIONS if action == request.action)
        if result.status == "listening":
            self.recording_status.set(f"Press a joystick button for {label.lower()}.")
        elif result.status == "captured":
            controls = self.bindings[request.action]
            self.select_device(controls, result.device.guid, result.device.label)
            controls.button.set(str(result.button))
            self.settings_status.set("Save settings to apply the recorded binding.")
            self.finish_recording(f"Recorded {result.device.name} button {result.button} for {label.lower()}.")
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
        message = "Unsaved changes. Use Save settings to apply." if self.calibration_edits() else self.saved_calibration_status
        self.calibration_status.set(message)

    def load_calibration_values(self, values, status):
        self.calibration_baseline = values
        self.saved_calibration_status = status
        for key, value in values.items():
            self.headset_calibration[key].set(value)
        self.update_calibration_status()

    def refresh_headset_calibration(self):
        if self.calibration_edits():
            return
        try:
            with settings_mutex():
                values, _, status = read_headset_calibration(SettingsFile.read(self.config), self.config)
            self.load_calibration_values(values, status)
        except (OSError, UnicodeError) as error:
            self.calibration_status.set(f"Could not refresh the saved calibration. {error} Use Reload to try again.")

    def open_cockpit_window(self):
        if self.cockpit_window and self.cockpit_window.root.winfo_exists():
            self.cockpit_window.root.lift()
        else:
            self.cockpit_window = CockpitWindow(self.root, self.config.parent)

    def refresh_deployment(self):
        if self.deployment is None or self.deployment_pending:
            return
        try:
            active = registered_layers()
            installed = Layer.read(self.deployment.manifest)
            bundled = self.deployment.bundled
            canonical_registered = any(layer.manifest == self.deployment.manifest for layer in active)
            if canonical_registered:
                status = f"Installed {installed.label} · {hook_status(self.deployment.directory)}"
            elif active:
                status = f"Registered outside the standard folder · {active[0].label}"
            elif installed:
                status = f"Files for {installed.label} present · OpenXR registration or DLL missing"
            else:
                status = "OpenXR layer is not installed"
            if len(active) > 1:
                status += f" · {len(active)} active manifests"
            if bundled:
                status += f" · Bundled {bundled.label}"
            if self.deployment_profile:
                status += f"\nAdditional profile {self.deployment_profile}"
            self.deployment_status.set(status)
            newer = bundled and installed and installed.implementation > bundled.implementation
            action = "Install" if not installed else (
                "Update" if bundled and bundled.implementation > installed.implementation else "Repair")
            self.install_button.configure(text=action, state="normal" if bundled and not newer else "disabled")
            self.remove_button.configure(state="normal" if bundled and installed else "disabled")
            self.profile_button.configure(state="normal" if bundled else "disabled")
            path = self.deployment.config_path(active)
            if path != self.config and self.reported_config_path is None:
                if self.baseline is None or (self.form_values() == self.baseline and not self.calibration_edits()):
                    self.set_config_path(path)
        except (OSError, UnicodeError, ValueError) as error:
            self.deployment_status.set(f"Could not inspect the installation. {error}")
            self.install_button.configure(state="disabled")
            self.remove_button.configure(state="disabled")

    def select_profile(self):
        selected = filedialog.askdirectory(parent=self.root, title="Select a DCS Saved Games profile")
        if selected:
            self.deployment_profile = Path(selected)
            self.refresh_deployment()

    def deploy(self, action):
        if self.deployment_pending:
            return
        if action == "uninstall" and not messagebox.askyesno(
                "Remove DCS Eyes", "Remove the OpenXR layer and Saved Games hook? Settings and logs will be kept.",
                parent=self.root):
            return
        self.deployment_pending = True
        self.install_button.configure(state="disabled")
        self.remove_button.configure(state="disabled")
        self.profile_button.configure(state="disabled")
        self.save_button.state(["disabled"])
        self.deployment_status.set("Installing DCS Eyes…" if action == "install" else "Removing DCS Eyes…")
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
        self.save_button.state(["!disabled"] if self.baseline is not None and not self.active_config_mismatch
                               else ["disabled"])
        if error:
            messagebox.showerror("DCS Eyes installation", error, parent=self.root)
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
            self.reported_config_path = reported
            self.active_config_mismatch = False
            if reported:
                try:
                    path = Path(os.path.normpath(reported))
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
            self.save_button.state(["!disabled"] if self.baseline is not None and not self.active_config_mismatch
                                   and not self.deployment_pending else ["disabled"])
        version = f"Running {sample.plugin_version}" if sample and sample.plugin_version else ""
        if self.active_config_mismatch:
            version += f" · DCS uses {reported}. Settings editing is disabled for this session."
        self.live_install_status.set(version)

    def load_settings(self):
        self.cancel_recording()
        try:
            with settings_mutex():
                document = SettingsFile.read(self.config)
                values = {pair: document.get(*pair, default) for pair, default in DEFAULTS.items()}
                calibration, _, calibration_status = read_headset_calibration(document, self.config)
        except (OSError, UnicodeError) as error:
            self.settings_status.set(f"Could not read settings. {error}")
            self.baseline = None
            self.save_button.state(["disabled"])
            if not self.preview_is_live:
                self.show_snap_status(None)
            return False
        for action, controls in self.bindings.items():
            controls.key.set(values["Bindings", f"{action}Key"])
            device, separator, button = values["Bindings", f"{action}Joystick"].rpartition(":")
            if not separator:
                device, button = button.strip() or "none", "1"
            self.select_device(controls, device)
            controls.button.set(button)
        for key, value in self.gaze.items():
            value.set(values["Gaze", key])
        self.cockpit_depth_correction.set(setting_enabled(values[COCKPIT_DEPTH_SETTING]))
        self.show_depth_in_vr.set(setting_enabled(values[SHOW_COCKPIT_DEPTH_SETTING]))
        self.cockpit_snap.set(setting_enabled(values[COCKPIT_SNAP_SETTING]))
        self.cockpit_snap_degrees.set(values[COCKPIT_SNAP_DEGREES_SETTING])
        self.show_cockpit_snap.set(setting_enabled(values[SHOW_COCKPIT_SNAP_SETTING]))
        self.load_calibration_values(calibration, calibration_status)
        self.baseline = self.form_values()
        self.save_button.state(["disabled"] if self.deployment_pending or self.active_config_mismatch else ["!disabled"])
        if not self.preview_is_live:
            self.show_snap_status(None)
        message = "Settings loaded." if document.exists else "Save settings to create this file."
        self.settings_status.set(message)
        return True

    def form_values(self):
        values = {}
        for action, controls in self.bindings.items():
            values["Bindings", f"{action}Key"] = controls.key.get()
            values["Bindings", f"{action}Joystick"] = (self.selected_device(controls), controls.button.get())
        values.update({("Gaze", key): value.get() for key, value in self.gaze.items()})
        values[COCKPIT_DEPTH_SETTING] = self.cockpit_depth_correction.get()
        values[SHOW_COCKPIT_DEPTH_SETTING] = self.show_depth_in_vr.get()
        values[COCKPIT_SNAP_SETTING] = self.cockpit_snap.get()
        values[COCKPIT_SNAP_DEGREES_SETTING] = self.cockpit_snap_degrees.get()
        values[SHOW_COCKPIT_SNAP_SETTING] = self.show_cockpit_snap.get()
        return values

    def save_settings(self):
        if self.deployment_pending or self.active_config_mismatch:
            return
        if self.recording_request is not None:
            self.settings_status.set("Finish or cancel joystick recording before saving.")
            return
        raw = self.form_values()
        calibration_edits = self.calibration_edits()
        values = {}
        try:
            for action_label, action, _ in ACTIONS:
                label = f"{action_label} keyboard"
                key = "Bindings", f"{action}Key"
                values[key] = validate_keyboard(raw[key])
                label = f"{action_label} joystick"
                key = "Bindings", f"{action}Joystick"
                values[key] = validate_joystick(*raw[key])
                if raw[key] != self.baseline[key] and values[key] != "none":
                    device_key, button = values[key].rsplit(":", 1)
                    device = next((item for item in self.devices
                                   if device_key.casefold() in (item.guid.casefold(), item.index)), None)
                    if device is not None and device.buttons and int(button) > device.buttons:
                        raise ValueError(f"{device.name} reports {device.buttons} buttons.")
            for label, field, _, low, high in GAZE_FIELDS:
                key = "Gaze", field
                values[key] = validate_gaze(raw[key], low, high)
            values[COCKPIT_DEPTH_SETTING] = "1" if raw[COCKPIT_DEPTH_SETTING] else "0"
            values[SHOW_COCKPIT_DEPTH_SETTING] = "1" if raw[SHOW_COCKPIT_DEPTH_SETTING] else "0"
            values[COCKPIT_SNAP_SETTING] = "1" if raw[COCKPIT_SNAP_SETTING] else "0"
            values[SHOW_COCKPIT_SNAP_SETTING] = "1" if raw[SHOW_COCKPIT_SNAP_SETTING] else "0"
            label = "Snap angle"
            values[COCKPIT_SNAP_DEGREES_SETTING] = validate_gaze(raw[COCKPIT_SNAP_DEGREES_SETTING], 0.0, 10.0)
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
                        calibration_updates[key] = validate_gaze(calibration[key], low, high)
                for pair, value in updates.items():
                    document.set(*pair, value)
                if calibration_updates:
                    document.replace_fields(CALIBRATION_SECTION, calibration_updates)
                if updates or calibration_updates:
                    document.save(self.config)
            if self.load_settings():
                self.settings_status.set("Settings saved." if updates or calibration_updates else "There are no changes to save.")
        except ValueError as error:
            self.settings_status.set(f"{label}. {error}")
        except (OSError, UnicodeError) as error:
            self.settings_status.set(f"Could not save settings. {error}")

    def update_live(self):
        if self.deployment_pending:
            self.finish_deployment()
        status, samples = self.telemetry.snapshot()
        self.connection_status.set(status)
        if status != "Connected":
            self.set_recording_available(False)
        if samples:
            self.last_sample = time.monotonic()
            self.preview_is_live = True
            latest = samples[-1]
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
        if self.recording_request is not None and time.monotonic() >= self.recording_request.deadline:
            self.cancel_recording("No joystick button was captured. Choose Record to try again.")
        self.live_job = self.root.after(33, self.update_live)

    def show_sample(self, sample):
        self.gaze_plot.redraw()
        self.cursor_plot.redraw()
        self.show_snap_status(sample)
        if sample is None:
            self.activity_status.set("Live data is unavailable")
            self.view_status.set("")
            self.depth_status.set("")
            self.gaze_value.set("Yaw —   Pitch —")
            self.cursor_value.set("X —   Y —")
            return
        labels = {"waiting": "Waiting for OpenXR", "unsupported": "Eye tracking is unavailable",
                  "inactive": "Waiting for active OpenXR frames", "no_gaze": "No valid gaze sample",
                  "tracking": "Tracking gaze"}
        message = labels.get(sample.status, "Waiting for gaze")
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
                message = "Headset calibration"
                if sample.calibration.point is not None:
                    message += f" · Point {sample.calibration.point} of 9"
                mode = "Gaze mouse paused."
            else:
                results = {"saved": "Headset calibration saved", "failed": "Headset calibration failed",
                           "cancelled": "Headset calibration cancelled", "unavailable": "Headset calibration unavailable"}
                message = results.get(sample.calibration.state, message)
        self.activity_status.set(f"{message}\n{mode}")
        view_labels = {"menu": "Menu mapping · Yaw and pitch in OpenXR tracking space",
                       "cockpit": "Cockpit mapping · Yaw and pitch in the headset view"}
        menu_labels = {"surface": "Menu surface mapping", "projection": "Menu projection mapping",
                       "legacy": "Menu angular fallback", "loadout": "Loadout · Menu angular mapping"}
        view_message = view_labels.get(sample.view, "Gaze reference unavailable")
        self.view_status.set(menu_labels.get(sample.menu_mapping, view_message))
        depth_labels = {"off": "Stereo depth is off.",
                        "menu": "Stereo depth is unavailable in this view.",
                        "waiting": "Waiting for stereo depth. Using standard gaze mapping.",
                        "unavailable": "Stereo depth unavailable. Using standard gaze mapping."}
        depth_message = depth_labels.get(sample.depth_state, "")
        surface = sample.menu_mapping == "surface"
        source = "Menu surface depth" if surface else "Stereo depth estimate"
        if sample.depth_metres is not None:
            depth_message = f"{source} · {sample.depth_metres:.2f} m"
        elif sample.depth_state == "active":
            depth_message = f"{source} available."
        elif surface and sample.depth_state == "waiting":
            depth_message = "Waiting for gaze on the menu surface."
        self.depth_status.set(depth_message)
        self.gaze_value.set("Yaw {:.1f}°   Pitch {:.1f}°".format(*sample.gaze) if sample.gaze else "Yaw —   Pitch —")
        self.cursor_value.set("X {:.1%}   Y {:.1%}".format(*sample.cursor) if sample.cursor else "X —   Y —")

    def show_snap_status(self, sample):
        prefix = "Cockpit snap · "
        if sample is None or sample.snap_state is None:
            settings = self.baseline or {}
            if not (settings.get(COCKPIT_SNAP_SETTING) or settings.get(SHOW_COCKPIT_SNAP_SETTING)):
                self.snap_status.set("")
            elif sample is None:
                self.snap_status.set(prefix + "Waiting for live data.")
            elif sample.view == "menu":
                self.snap_status.set(prefix + "Enter the cockpit to see status.")
            else:
                self.snap_status.set(prefix + "No status received from DCS Eyes.")
            return
        snap_labels = {"waiting": "Waiting for the DCS cockpit camera.",
                       "unsupported": "Cockpit positions are unavailable for this aircraft.",
                       "unavailable": "Cockpit camera or seat is unavailable.",
                       "registering": "Measuring the airborne cockpit pose.",
                       "ready": "No cockpit control within the snap angle.",
                       "debug": "Cockpit points shown. Cursor snapping is off.",
                       "active": "Snapped to a cockpit control."}
        snap_message = snap_labels.get(sample.snap_state, "")
        if sample.snap_issue:
            snap_message = sample.snap_issue
        elif sample.snap_control:
            snap_message = f"Snapped to {sample.snap_control}"
        if sample.snap_candidates is not None:
            if sample.snap_state == "debug":
                snap_message = "Cursor snapping is off."
            unit = "point" if sample.snap_candidates == 1 else "points"
            snap_message += f"\n{sample.snap_candidates} candidate {unit}"
        self.snap_status.set(prefix + snap_message)

    def close(self):
        if self.deployment_pending:
            return
        self.root.after_cancel(self.live_job)
        self.telemetry.close()
        self.root.destroy()


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--config", type=Path, help="edit a specific INI for development")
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
    root = tk.Tk()
    deployment = None if args.config else Deployment()
    config = args.config.expanduser().resolve() if args.config else deployment.config_path(registered_layers())
    SettingsWindow(root, config, Telemetry(), deployment)
    root.mainloop()


if __name__ == "__main__":
    sys.exit(main())
