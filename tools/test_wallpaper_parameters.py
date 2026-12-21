"""Offline regression checks for the parameter gate. No DLL or player required."""
import json
from pathlib import Path
import subprocess
import sys
import tempfile
import unittest

if __package__:
    from . import wallpaper_parameters as audit
else:
    import wallpaper_parameters as audit


def slider(key, **patch):
    control = dict(id=key, label=key, type="slider", min=0, max=1, step=0.1, default=0.3)
    return {**control, **patch}


class ParameterTests(unittest.TestCase):
    def setUp(self):
        tmp = tempfile.TemporaryDirectory(prefix="a75-parameters-")
        self.addCleanup(tmp.cleanup)
        self.folder = Path(tmp.name)
        self.manifest = dict(version=1, kind="native", name="样本", id="sample", abi=2,
                             renderer="d3d12", settings="nested/options.json")

    def pack(self, *controls, **fields):
        schema = dict(version=1, presentation="layered",
                      groups=[dict(id="first", label="面板", controls=controls)])
        schema.update(fields)
        file = self.folder / "nested/options.json"
        file.parent.mkdir(exist_ok=True)
        file.write_text(json.dumps(schema), encoding="utf-8-sig")
        return self.read()

    def read(self):
        path = self.folder / "manifest.json"
        path.write_text(json.dumps(self.manifest), encoding="utf8")
        return audit.inspect_pack(path)

    def test_english_captions_are_optional_for_existing_packs(self):
        self.manifest.update(nameEn=" ", description="按键", descriptionEn=None)
        self.assertFalse(self.pack(slider("x", labelEn="", unit="秒"))["errors"])
        errors = audit.run([self.folder], require_english=True)["packs"][0]["errors"]
        for field in ("nameEn", "descriptionEn", "labelEn", "unitEn"):
            self.assertIn(field, str(errors))
        self.manifest.update(nameEn="A" * 257, descriptionEn=12)
        self.assertEqual(len(self.read()["warnings"]), 2)
        self.assertTrue(audit.run([self.folder], require_english=True)["summary"]["errors"])

    def test_english_check_only_visits_visible_metadata(self):
        self.manifest.update(nameEn="Sample", description="按键", descriptionEn="Press a key")
        value = {"label": "opaque payload", "name": 1}
        option = dict(value=value, label="轻触", labelEn="Tap")
        mode = dict(id="tap", label="动作", labelEn="Action", type="select",
                    options=[option], default=value)
        group = dict(id="first", label="面板", labelEn="Panel", entity="灯", entityEn="Lamp",
                     advancedLabel="闪烁", advancedLabelEn="Flicker",
                     controls=[mode, slider("x", labelEn="Duration", unit="秒", unitEn="s")])
        self.pack(groups=[group])
        self.assertFalse(audit.run([self.folder], require_english=True)["summary"]["errors"])
        del option["labelEn"]
        self.pack(groups=[group])
        errors = audit.run([self.folder], require_english=True)["packs"][0]["errors"]
        self.assertEqual(errors, ["tap.options[0]: missing labelEn"])

    def test_english_checklist_and_palette(self):
        checker = audit.Audit("manifest.json", require_english=True)
        checker.control_english(dict(palettes=[dict(name="春")]), "colors")
        checker.control_english(dict(checklist=dict(groups=[
            dict(label="动作", labelEn="Moves", items=[dict(label="跳")])
        ])), "action")
        self.assertEqual(checker.report["errors"], [
            "colors.palettes[0]: missing nameEn",
            "action.checklist.groups[0].items[0]: missing labelEn",
        ])

    def test_bilingual_sdk_examples(self):
        folders = [audit.ROOT / "examples/native-wallpapers" / sample / "pack"
                   for sample in ("key-game", "tidal-signal")]
        result = audit.run(folders, require_english=True)
        self.assertEqual(result["summary"]["errors"], 0, result)

    def test_bad_groups_and_controls(self):
        for change in (dict(id="bad.id"), dict(label=" "), dict(type="future"),
                       dict(min=1), dict(step=0), dict(step=2), dict(default=True),
                       dict(default=2), dict(max=float("inf")), dict(advanced=1),
                       dict(surface="sideways"), dict(type="toggle", default=1)):
            with self.subTest(change=change):
                self.assertTrue(self.pack(slider("x", **change))["errors"])
        group = dict(id="group", label="Valid", controls=[slider("x")])
        self.assertEqual(len(self.pack(groups=[group, group])["errors"]), 2)
        self.assertTrue(self.pack(groups=[dict(group, label="")])["errors"])
        self.assertTrue(self.pack(*[slider(str(i)) for i in range(65)])["errors"])

    def test_one_reserved_native_background_slider(self):
        controls = [slider(str(i)) for i in range(64)]
        light = slider("backgroundBrightness", surface="background", appearance="brightness")
        self.assertFalse(self.pack(*controls, light)["errors"])
        self.assertFalse(self.pack(light, *controls)["errors"])
        self.assertTrue(self.pack(*controls, light, slider("extra"))["errors"])
        self.assertTrue(self.pack(*controls, light, light)["errors"])
        self.assertTrue(self.pack(*controls, dict(light, surface="foreground"))["errors"])

    def test_grid_and_legacy_warnings(self):
        self.assertFalse(self.pack(slider("ok"))["warnings"])
        self.assertFalse(self.pack(slider("x", appearance="brightness", advanced=True))["warnings"])
        result = self.pack(slider("x", default=0.31), presentation="legacy")
        self.assertFalse(result["errors"])
        self.assertIn("off step grid", str(result["warnings"]))
        self.assertIn("legacy", str(result["warnings"]))

    def test_select_and_conditional_types(self):
        mode = dict(id="mode", type="select", label="模式", default=1,
                    options=[dict(label="One", value=1), dict(label="Two", value=2)])
        for value, invalid in ((1.0, False), (True, True), (3, True)):
            dependent = slider("x", visibleWhen=dict(id="mode", equals=value))
            self.assertEqual(bool(self.pack(mode, dependent)["errors"]), invalid)
        self.assertTrue(self.pack(dict(mode, default=3))["errors"])
        self.assertTrue(self.pack(dict(mode, options=mode["options"] * 2))["errors"])
        self.assertTrue(self.pack(dict(mode, options=[dict(value=1)]))["errors"])

    def test_visibility_edges(self):
        def item(key, target):
            return slider(key, visibleWhen=dict(id=target, equals=0.2))

        self.assertTrue(self.pack(item("x", "missing"))["errors"])
        self.assertIn("cycle", str(self.pack(item("x", "x"))["errors"]))
        self.assertIn("cycle", str(self.pack(item("a", "b"), item("b", "c"), item("c", "a"))["errors"]))
        self.assertFalse(self.pack(item("a", "b"), item("b", "c"), slider("c"))["errors"])

    def test_ordered_pair(self):
        for pair in (["a"], ["a", "a"], ["x", "b"], ["a", {}]):
            self.assertTrue(self.pack(slider("a"), slider("b"), orderedRange=pair)["errors"])
        pair = ["a", "b"]
        self.assertTrue(self.pack(slider("a"), slider("b", max=2), orderedRange=pair)["errors"])
        self.assertFalse(self.pack(slider("a"), slider("b"), orderedRange=pair)["errors"])
        self.assertTrue(self.pack(slider("a", default=1), slider("b"), orderedRange=pair)["warnings"])

    def test_opacity_by_abi(self):
        self.manifest["desktopOpacityControl"] = "alpha"
        for abi, limit, unit in ((1, 1, ""), (2, 100, "%")):
            self.manifest.update(abi=abi, renderer=f"d3d1{abi}")
            control = slider("alpha", max=limit, default=limit, unit=unit,
                             surface="background", appearance="opacity")
            self.assertFalse(self.pack(control)["errors"])
            self.assertFalse(self.pack(control)["warnings"])
            self.assertTrue(self.pack(dict(control, default=0))["errors"])
            self.assertTrue(self.pack(dict(control, max=101))["errors"])
            self.assertTrue(self.pack(dict(control, unit="px"))["warnings"])
            self.assertTrue(self.pack(slider("unrelated"))["errors"])
        self.manifest["renderer"] = "d3d11"
        self.assertTrue(self.pack(control)["errors"])

    def test_palette_and_checklist(self):
        color = dict(id="color", label="RGB", type="color", default=[0, True, 1])
        self.assertTrue(self.pack(color)["errors"])
        palette = dict(color, type="palette", default=dict(preset="custom", colors=[[1, 2, 3]]))
        self.assertFalse(self.pack(palette)["errors"])
        self.assertTrue(self.pack(dict(palette, maxColors=10))["errors"])
        c = dict(color, type="select", options=[dict(label="Pick", value={"ids": [1]})],
                 default={"ids": []}, checklist=dict(path="/ids", groups=[
                     dict(label="Options", items=[dict(label="one", value=1)])]))
        self.assertFalse(self.pack(c)["errors"])
        self.assertTrue(self.pack(dict(c, default={"ids": [2]}))["errors"])

    def test_revision_resolution_and_traversal(self):
        self.pack(slider("x"))
        revision = "v-" + "a" * 40
        base = self.folder / ".action75-versions" / revision
        base.mkdir(parents=True)
        (self.folder / "nested").rename(base / "nested")
        self.manifest["_action75Revision"] = revision
        self.assertFalse(self.read()["errors"])
        self.manifest["settings"] = f".action75-versions\\{revision}\\nested\\options.json"
        self.assertFalse(self.read()["errors"])
        self.manifest["_action75Revision"] = "v-" + "b" * 40
        self.assertIn("selected revision", str(self.read()["errors"]))
        for bad in ("../options.json", "/options.json", "C:\\test.json", "x:stream.json"):
            self.manifest["settings"] = bad
            self.assertIn("relative path", str(self.read()["errors"]))

    def test_invalid_files_and_batch_exit(self):
        self.pack(slider("x"))
        file = self.folder / "nested/options.json"
        for bad in (b"{", b'{"groups":[],"groups":[]}', b" " * 32769, b"\xff"):
            file.write_bytes(bad)
            self.assertTrue(self.read()["errors"])
        result = self.folder / "report.json"
        proc = subprocess.run([sys.executable, "-B", audit.__file__, self.folder,
                               audit.ROOT / "tools/fixtures", "--report", result], capture_output=True)
        self.assertEqual(proc.returncode, 1, proc.stderr)
        report = json.loads(result.read_bytes())
        self.assertEqual(report["summary"]["errors"], 1)
        self.assertGreater(report["summary"]["packs"], 1)

    def test_project_coverage(self):
        report = audit.run([], project=True)
        self.assertEqual(report["summary"]["errors"], 0, [p for p in report["packs"] if p["errors"]])
        inventory = json.loads((audit.ROOT / "tools/release-assets.json").read_bytes())
        paths = {Path(p["manifest"]) for p in report["packs"]}
        for key in inventory["wallpapers"]:
            self.assertIn(audit.ROOT / "wallpapers-native" / key / "manifest.json", paths)
        examples = list((audit.ROOT / "examples").rglob("manifest.json"))
        self.assertTrue(examples)
        self.assertTrue(set(examples).issubset(paths))
        self.assertTrue(all(p.get("settings") for p in report["packs"]))


if __name__ == "__main__":
    unittest.main()
