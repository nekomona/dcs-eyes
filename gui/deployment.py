"""Discover and deploy the Windows OpenXR layer bundled with DCS Eyes."""

import ctypes
from ctypes import wintypes
from contextlib import contextmanager
from dataclasses import dataclass
import json
import os
from pathlib import Path
import shutil
import subprocess
import sys
import uuid
import winreg

from localization import Translator


LAYER_NAME = "XR_APILAYER_DCS_EYES_gaze_mouse"
REGISTRY_PATH = r"SOFTWARE\Khronos\OpenXR\1\ApiLayers\Implicit"
MANIFEST = "dcs-eyes.json"
SETTINGS = "dcs-eyes.ini"
HOOK = "dcs-eyes-view.lua"
HOOK_INVENTORY = "dcs-eyes-hook-profiles.txt"
HOOK_MARKER = "-- DCS Eyes Saved Games view hook"


def installation_directory():
    # The same Windows known folder used by the installer, including redirection.
    folder_id = (ctypes.c_byte * 16).from_buffer_copy(
        uuid.UUID("F1B32785-6FBA-4FCF-9D55-7B8E7F157091").bytes_le)
    address = ctypes.c_void_p()
    get_folder = ctypes.windll.shell32.SHGetKnownFolderPath
    get_folder.argtypes = (ctypes.c_void_p, wintypes.DWORD, wintypes.HANDLE, ctypes.POINTER(ctypes.c_void_p))
    get_folder.restype = ctypes.c_long
    release = ctypes.windll.ole32.CoTaskMemFree
    release.argtypes = (ctypes.c_void_p,)
    release.restype = None
    result = get_folder(ctypes.byref(folder_id), 0, None, ctypes.byref(address))
    if result:
        raise ctypes.WinError(result)
    try:
        return Path(ctypes.wstring_at(address)) / "DcsEyes"
    finally:
        release(address)


@dataclass(frozen=True)
class Layer:
    manifest: Path
    dll: Path
    implementation: int
    version: str

    @property
    def config(self):
        return self.dll.with_name(SETTINGS)

    @property
    def label(self):
        return self.version or f"OpenXR build {self.implementation}"

    @classmethod
    def read(cls, manifest):
        try:
            layer = json.loads(manifest.read_text(encoding="utf-8-sig"))["api_layer"]
            if layer["name"] == LAYER_NAME:
                dll = (manifest.parent / layer["library_path"]).resolve()
                return cls(manifest, dll, int(layer["implementation_version"]), layer.get("dcs_eyes_version", ""))
        except (OSError, TypeError, ValueError, KeyError):
            pass
        return None


def registered_layers():
    active = {}
    for hive in (winreg.HKEY_CURRENT_USER, winreg.HKEY_LOCAL_MACHINE):
        try:
            key = winreg.OpenKey(hive, REGISTRY_PATH, access=winreg.KEY_READ | winreg.KEY_WOW64_64KEY)
        except (FileNotFoundError, PermissionError):
            continue
        with key:
            for index in range(winreg.QueryInfoKey(key)[1]):
                name, value, kind = winreg.EnumValue(key, index)
                manifest = Path(name)
                if kind == winreg.REG_DWORD and value == 0 and manifest.is_absolute():
                    layer = Layer.read(manifest.resolve())
                    if layer and layer.dll.is_file():
                        active[layer.manifest] = layer
    return tuple(active.values())


def hook_status(directory, translate=Translator("en-US")):
    try:
        inventory = (directory / HOOK_INVENTORY).read_text(encoding="utf-8-sig")
    except FileNotFoundError:
        return translate("Saved Games hook missing")
    profiles = [Path(line) for line in inventory.splitlines() if line]
    available = [profile for profile in profiles if profile.is_dir()]
    installed = 0
    for profile in available:
        try:
            with (profile / "Scripts" / "Hooks" / HOOK).open(encoding="utf-8-sig") as hook:
                installed += hook.readline().rstrip() == HOOK_MARKER
        except FileNotFoundError:
            pass
    if not installed:
        return translate("Saved Games hook missing")
    return translate("Saved Games hook installed in {installed} of {available} profiles",
                     installed=installed, available=len(available))


def run_powershell(arguments, directory):
    windows = ctypes.create_unicode_buffer(32768)
    kernel = ctypes.windll.kernel32
    if not kernel.GetWindowsDirectoryW(windows, len(windows)):
        raise ctypes.WinError()
    powershell = Path(windows.value) / "System32" / "WindowsPowerShell" / "v1.0" / "powershell.exe"
    command = [str(powershell), "-NoLogo", "-NoProfile", "-NonInteractive", "-ExecutionPolicy", "Bypass", *arguments]
    # Start the system shell with its normal DLL search path after PyInstaller's bootloader.
    dll_directory = ctypes.create_unicode_buffer(32768)
    kernel.GetDllDirectoryW(len(dll_directory), dll_directory)
    try:
        kernel.SetDllDirectoryW(None)
        process = subprocess.Popen(command, cwd=directory, stdin=subprocess.DEVNULL,
                                   stdout=subprocess.PIPE, stderr=subprocess.STDOUT,
                                   creationflags=subprocess.CREATE_NO_WINDOW)
    finally:
        kernel.SetDllDirectoryW(dll_directory.value or None)
    with process:
        output, _ = process.communicate()
    try:
        message = output.decode("utf-8")
    except UnicodeDecodeError:
        message = output.decode("oem", errors="replace")
    if process.returncode:
        raise OSError(message.strip() or f"Deployment exited with code {process.returncode}.")
    return message.strip()


@contextmanager
def bundled_tk_libraries():
    if not getattr(sys, "frozen", False):
        yield
        return
    bundle = Path(sys._MEIPASS)
    if str(bundle).isascii() and str(bundle.resolve()).isascii():
        yield
        return
    # Tcl 8.6 can normalize paths back to the Unicode extraction directory, so stage its data at an ASCII path.
    script = """
        $ErrorActionPreference = 'Stop'
        . (Join-Path $PWD.ProviderPath 'payload\\dcs-eyes-install-common.ps1')
        $common = [Environment]::GetFolderPath('CommonApplicationData')
        (New-DcsEyesPrivateDirectory $common).Path
    """
    libraries = {name: os.environ[name] for name in ("TCL_LIBRARY", "TK_LIBRARY")}
    directory = Path(run_powershell(["-Command", script], bundle))
    if not directory.is_absolute() or not directory.name.startswith("DcsEyes-") or not directory.is_dir():
        raise OSError("Could not create a private directory for the bundled Tcl/Tk libraries.")
    try:
        for name, original in libraries.items():
            destination = directory / Path(original).name
            shutil.copytree(original, destination)
            os.environ[name] = str(destination)
        if (bundle / "tcl8").is_dir():
            shutil.copytree(bundle / "tcl8", directory / "tcl8")
        shutil.copyfile(bundle / "dcs-eyes.ico", directory / "dcs-eyes.ico")
        yield
    finally:
        os.environ.update(libraries)
        shutil.rmtree(directory)


class Deployment:
    def __init__(self):
        self.directory = installation_directory().resolve()
        self.manifest = self.directory / MANIFEST
        source = Path(__file__).resolve().parent
        self.payload = next((path for path in (source / "payload", source, source.parent / "build" / "package")
                             if (path / "install.ps1").is_file() and (path / MANIFEST).is_file()), None)
        self.bundled = Layer.read(self.payload / MANIFEST) if self.payload else None

    def config_path(self, active):
        if len(active) == 1:
            return active[0].config
        return self.directory / SETTINGS

    def run(self, action, profile=None):
        if not self.payload or action not in ("install", "uninstall"):
            raise ValueError("The installation payload is unavailable.")
        arguments = ["-File", str(self.payload / f"{action}.ps1")]
        if action == "install":
            arguments.extend(("-PackageDirectory", str(self.payload), "-LayerOnly"))
            if getattr(sys, "frozen", False):
                arguments.extend(("-ExporterExecutable", sys.executable))
        if profile is not None:
            arguments.extend(("-DcsProfilePath", str(profile)))
        run_powershell(arguments, self.payload)
