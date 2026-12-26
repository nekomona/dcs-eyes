"""Regression fixtures for split modules, shared EDMs and multi-variant exports."""
from pathlib import Path
import struct
import tempfile
import unittest
from unittest.mock import patch

import cockpit_config as gui


exporter = gui.export_cockpit
edm = exporter.edm_reader


class AircraftVariants(unittest.TestCase):
    def setUp(self):
        tmp = tempfile.TemporaryDirectory()
        self.addCleanup(tmp.cleanup)
        self.dcs = Path(tmp.name).resolve()
        self.mods = self.dcs / "Mods" / "aircraft"

    @staticmethod
    def write(path, text):
        path.parent.mkdir(parents=True, exist_ok=True)
        path.write_text(text, encoding="utf-8")

    def test_core_views_require_exact_unit_and_registered_path(self):
        module = self.mods / "Helicopter"
        core = self.dcs / "CoreMods" / "aircraft" / module.name
        self.write(module / "entry.lua", "make_flyable('Heli1')")
        self.write(core / "views.lua", "")
        registration = "dofile(current_mod_path..'/views.lua')\nmake_view_settings('Heli1', ViewSettings, SnapViews)"
        self.write(core / "entry.lua", registration)
        self.assertEqual(exporter._core_view(self.dcs, module), core / "views.lua")
        for source in (registration.replace("Heli1", "Heli2"), registration.replace("/views", "/../views"),
                       registration.replace("ViewSettings", "Other"), "--[[" + registration + "]]",
                       registration.replace("\n", "\nViewSettings = {}\n")):
            with self.subTest(source=source):
                self.write(core / "entry.lua", source)
                self.assertIsNone(exporter._core_view(self.dcs, module))
        self.write(core / "entry.lua", registration)
        self.write(module / "entry.lua", "-- make_flyable('Heli1')\nmake_flyable('Heli2')")
        self.assertIsNone(exporter._core_view(self.dcs, module))

    def test_shared_anchor_preserves_absolute_eye_and_head_limits(self):
        seats = exporter._parse_seats(b"#anchor\t6.111 0.078 0\n"
                                      b"#view\t1\t0.05 0.1 0\t6.121 0.078 0.55\t\t\t\n"
                                      b"#view\t2\t0.05 0.1 0\t6.121 0.078 -0.55\t-1 2\t\t\n")
        self.assertEqual(seats[0]["cockpit_local_point"], [6.111, 0.078, 0])
        self.assertEqual(seats[1]["cockpit_local_point"], seats[0]["cockpit_local_point"])
        self.assertAlmostEqual(seats[0]["eye_point"][0], 0.060)
        self.assertAlmostEqual(seats[0]["eye_point"][2] - seats[1]["eye_point"][2], 1.1)
        self.assertEqual(seats[1]["head_limits"]["x"], [-1, 2])
        with self.assertRaises(ValueError):
            exporter._parse_seats(b"#anchor\t1 2 nan\n")

    def register(self, folder, units):
        self.write(folder / "entry.lua", "\n".join(
            f"make_view_settings('{unit}', ViewSettings, SnapViews)\n"
            f"make_flyable('{unit}', current_mod_path..'/Cockpit/')" for unit in units))

    def test_tomcat_variant_requires_explicit_registration_and_own_model(self):
        module = self.mods / "F14"
        self.register(module, ["F-14A-95-GR", "F-14B", "F-14BU"])
        self.assertEqual(exporter.variant_units(module), ("F-14A-95-GR", "F-14B"))
        self.write(module / "Shapes" / "F14B_Cockpit.edm", "")
        with self.assertRaisesRegex(ValueError, "F14A_Early_Cockpit"):
            exporter.export_aircraft(str(self.dcs), str(module), "F14", "F-14A-95-GR")
        with self.assertRaisesRegex(ValueError, "Unsupported variant"):
            exporter.export_aircraft(str(self.dcs), str(module), "F14", "F-14BU")

    def test_scan_skips_only_installed_variant(self):
        self.write(self.dcs / "bin" / "luae.exe", "")
        module = self.mods / "L-39C"
        self.register(module, ["L-39C", "L-39ZA"])
        self.write(module / "Cockpit" / "clickabledata.lua", "")
        catalog = self.dcs / "test-catalog"
        data = {"format": "dcs-cockpit-controls/1", "frame": exporter.FRAME,
                "aircraft": "L-39C", "unit_type": "L-39C",
                "seats": exporter._parse_seats(b"#view\t1\t0 0 0\t3 1 0\t\t\t\n"),
                "controls": [{"name": "one", "commands": [1], "position": [1, 2, 3]}]}
        original = gui.custom_path(catalog, "L-39C")
        gui.save(data, original)
        later = dict(data, aircraft="L-39ZA", unit_type="L-39ZA")
        with patch.object(gui, "export", return_value=later) as export:
            for _ in range(2):
                self.assertEqual(gui.scan_cockpits(catalog, self.dcs, None), 0)
            export.assert_called_once_with(self.dcs, module, "L-39ZA")
        self.assertEqual(gui.load(original), data)
        self.assertEqual(gui.load(gui.custom_path(catalog, "L-39ZA")), later)

    def test_decal_is_one_byte_and_unknown_fields_still_fail(self):
        raw = struct.pack("<IIBIIBII", 1, 0, 3, 2, 1, 0, 2, 101)
        reader = edm._Reader(raw)
        reader.lookup = ["DECAL", "BLENDING", "FLAGS"]
        edm._material(reader)
        self.assertEqual(reader.pos, 9)
        edm._material(reader)
        self.assertEqual(reader.pos, len(raw))
        for field in ("DECAL", "NOT_KNOWN"):
            reader = edm._Reader(raw[:8])
            reader.lookup = [field]
            with self.assertRaises(edm.EdmError):
                edm._material(reader)

    def test_offline_lua_bootstrap_and_relative_paths(self):
        dcs = exporter.default_dcs_folder()
        if not dcs or not (Path(dcs) / "bin" / "luae.exe").is_file():
            self.skipTest("Set DCS_ROOT for the offline interpreter test")
        for family, unit in (("L-39C", "L-39ZA"), ("F14", "F-14B")):
            folder = self.mods / family
            self.write(folder / "Views.lua", "ViewSettings = {Cockpit={{EyePoint={0,0,0}, CockpitLocalPoint={1,2,3}}}}")
            cockpit = folder / "Cockpit"
            self.write(cockpit / "devices.lua", "devices = {test = 7}")
            self.write(cockpit / "config.lua", "assert(devices.test == 7); ready = get_aircraft_property('DismountGunSight') == 0")
            self.write(cockpit / "clickabledata.lua", f"""
                assert(get_aircraft_type() == '{unit}')
                assert(require('i_18n').get_locale() == 'en')
                assert(get_aircraft_property_or_nil('modification') == nil)
                if get_aircraft_type() == 'L-39ZA' then
                    assert(ready)
                else
                    assert(not get_sim_plugin_path('Other'))
                    local root = get_sim_plugin_path('F-14B by Heatblur Simulations')
                    dofile(root .. '/Cockpit/devices.lua')
                    assert(devices.test == 7)
                end
                elements = {{}}
            """)
            self.assertEqual(exporter.read_controls(dcs, str(folder), unit)["controls"], [])
