from pathlib import Path
import tempfile
from types import SimpleNamespace
import unittest
from unittest.mock import patch

import cockpit_config


exporter = cockpit_config.export_cockpit
TF_MODEL = "Cockpit/Shape/Cockpit_TF-51D.edm"
UH_MODEL = "Shapes/uh-60l_cockpit.edm"


class PanelOriginTests(unittest.TestCase):
    def export(self, source, unit="TF-51D", model=TF_MODEL, old_origins=((-1.5, 0.618, 0),),
               controls="Cockpit/Scripts/clickabledata.lua", duplicate_model=False, readable_model=True):
        with tempfile.TemporaryDirectory() as directory:
            module = Path(directory) / unit
            scripts = module / "Cockpit"
            if unit != "MiG-21Bis":
                scripts = scripts / "Scripts"
            scripts.mkdir(parents=True)
            (module / "entry.lua").write_text(f"make_flyable('{unit}')", encoding="utf-8")
            if source is not None:
                (scripts / "mainpanel_init.lua").write_text(source, encoding="utf-8-sig")
            model_path = module / model
            model_path.parent.mkdir(parents=True)
            model_path.touch()
            if duplicate_model:
                model_path.with_name("Other").mkdir()
                (model_path.parent / "Other" / model_path.name).touch()
            controls_path = module / controls
            controls_path.parent.mkdir(parents=True, exist_ok=True)
            controls_path.touch()
            seats = [{"seat": index, "cockpit_local_point": list(origin), "eye_point": [0.025, 0.1, 0],
                      "head_limits": {"x": [-0.05, 0.45]}}
                     for index, origin in enumerate(old_origins, 1)]
            table = {"script": str(controls_path), "controls": [], "seats": seats,
                     "views": str(module / "Views.lua"), "view_error": None}
            model_data = SimpleNamespace(connectors=[]) if readable_model else None
            with patch.object(exporter, "read_controls", return_value=table), \
                    patch.object(exporter.edm_reader, "read_model", return_value=model_data):
                return exporter.export_aircraft(directory, str(module), unit)

    def test_uh60_uses_explicit_origin_for_front_seats(self):
        result = self.export(
            "shape_name = 'uh-60l_cockpit'\ncockpit_local_point = {2.9715, -0.55, 0}",
            unit="UH-60L", model=UH_MODEL, old_origins=((2.971, -0.519, 0),) * 2 + ((0, 0, 0),) * 2,
        )
        self.assertEqual([seat["cockpit_local_point"] for seat in result["seats"]],
                         [[2.9715, -0.55, 0], [2.9715, -0.55, 0], [0, 0, 0], [0, 0, 0]])
        self.assertEqual(result["seats"][0]["eye_point"], [0.025, 0.1, 0])
        self.assertEqual(result["seats"][0]["head_limits"], {"x": [-0.05, 0.45]})

    def test_mig21_requires_matching_panel_and_model(self):
        source = 'shape_name = "Cockpit_MiG-21bis"\ncockpit_local_point = {3.198, 0.914, 0.0}'
        options = dict(unit="MiG-21Bis", model="Shapes/Cockpit_MiG-21bis.edm",
                       controls="Cockpit/clickabledata.lua", old_origins=((3, 0.94, 0),))
        result = self.export(source, **options)
        self.assertEqual(result["seats"][0]["cockpit_local_point"], [3.198, 0.914, 0])
        for change in ({"controls": "Cockpit/Scripts/clickabledata.lua"}, {"duplicate_model": True},
                       {"model": "Shapes/Other.edm"}, {"readable_model": False}):
            with self.subTest(change=change):
                result = self.export(source, **{**options, **change})
                self.assertEqual(result["seats"][0]["cockpit_local_point"], [3, 0.94, 0])

    def test_tf51_uses_verified_model_when_panel_uses_an_alias(self):
        result = self.export("dofile(LockOn_Options.common_script_path .. 'shape.lua')\n"
                             "shape_name = shape\ncockpit_local_point = {-1.599, 0.675, 0}")
        self.assertEqual(result["seats"][0]["cockpit_local_point"], [-1.599, 0.675, 0])

    def test_zero_origin_ignores_comments_strings_and_lexical_locals(self):
        result = self.export(
            "shape_name = shape\n--[[ cockpit_local_point = {3, 4, 5} ]]\n"
            "local note = [=[cockpit_local_point = {3, 4, 5}]=]\n"
            "do local cockpit_local_point = {} cockpit_local_point = {3, 4, 5} end\n"
            "local function f(cockpit_local_point) cockpit_local_point = {} end\n"
            "cockpit_local_point = {\n0;\n-0,\n0e0,\n}\n"
            "local cockpit_local_point = {3, 4, 5}\ncockpit_local_point = {6, 7, 8}"
        )
        self.assertEqual(result["seats"][0]["cockpit_local_point"], [0, 0, 0])

    def test_absent_or_uncertain_origin_preserves_views_value(self):
        for declaration in (
            None, "", "local cockpit_local_point = {1, 2, 3}",
            "if enabled then cockpit_local_point = {1, 2, 3} end",
            "if disabled then return end\ncockpit_local_point = {1, 2, 3}",
            "cockpit_local_point = {1, 2, 3}\nif enabled then cockpit_local_point = {4, 5, 6} end",
            "cockpit_local_point = {1, 2, 3}\n_G.cockpit_local_point = {4, 5, 6}",
            "cockpit_local_point = {1, 2, 3}\ncockpit_local_point[1] = 4",
            "cockpit_local_point = {1, 2, 3}\nfunction f() cockpit_local_point = {} end",
            "cockpit_local_point = {3 - 2, 2, 3}",
            "cockpit_local_point = {1.0e999, 2, 3}",
            "cockpit_local_point = {[1] = 1, 2, 3}",
            "cockpit_local_point = {1, 2, 3, 4}",
            "cockpit_local_point = {1, 2,",
        ):
            with self.subTest(declaration=declaration):
                source = None if declaration is None else "shape_name = shape\n" + declaration
                result = self.export(source)
                self.assertEqual(result["seats"][0]["cockpit_local_point"], [-1.5, 0.618, 0])

    def test_unverified_model_or_seat_mapping_preserves_views_value(self):
        source = "shape_name = shape\ncockpit_local_point = {0, 0, 0}"
        for overrides in (
            {"unit": "Other"},
            {"model": "Cockpit/Shape/other.edm"},
            {"controls": "Cockpit/Other/clickabledata.lua"},
            {"duplicate_model": True},
            {"readable_model": False},
        ):
            with self.subTest(overrides=overrides):
                result = self.export(source, **overrides)
                self.assertEqual(result["seats"][0]["cockpit_local_point"], [-1.5, 0.618, 0])
        result = self.export("shape = 'other'\n" + source)
        self.assertEqual(result["seats"][0]["cockpit_local_point"], [-1.5, 0.618, 0])
