"""Portable PE cache/identity contract. Dumpbin invocation is instrumented, not faked hardware."""
import hashlib
import importlib.util
import json
import os
from pathlib import Path
import shutil
import sys
import tempfile
import unittest
from unittest.mock import patch

ROOT = Path(os.environ.get("ACTION75_TOOL_ROOT", Path(__file__).resolve().parents[1])).resolve()
sys.path.insert(0, str(ROOT / "tools"))
spec = importlib.util.spec_from_file_location("native_verifier", ROOT / "tools/verify-native-wallpapers.py")
check = importlib.util.module_from_spec(spec)
spec.loader.exec_module(check)
DLL = ROOT / "wallpapers-native/afterimage/wallpaper.dll"


class InspectionCache(unittest.TestCase):
    def setUp(self):
        self.temp = tempfile.TemporaryDirectory()
        self.root = Path(self.temp.name).resolve()
        system = self.root / "system/System32"
        system.mkdir(parents=True)
        (system / "kernel32.dll").touch()
        self.environ = patch.dict(os.environ, SystemRoot=str(system.parent))
        self.environ.start()
        self.cache = {}
        self.calls = []

    def tearDown(self):
        self.environ.stop()
        self.temp.cleanup()

    def pack(self, name, extra=b""):
        pack = self.root / name
        pack.mkdir()
        binary = pack / "wallpaper.dll"
        shutil.copyfile(DLL, binary)
        if extra:
            with binary.open("ab") as stream:
                stream.write(extra)
        (pack / "manifest.json").write_text(json.dumps({"version": 1, "id": name,
            "entry": "wallpaper.dll", "kind": "native", "abi": 2, "renderer": "d3d12"}))
        return pack, binary

    def metadata(self, dumpbin, path):
        self.calls.append((Path(path), hashlib.sha256(Path(path).read_bytes()).hexdigest()))
        return {"Action75GetWallpaper12": ""}, ["kernel32.dll"]

    def check_pack(self, pack):
        return check.check_pack(pack, 2, Path("fake-dumpbin"), inspection_cache=self.cache)

    def test_four_pack_dlls_inspected_once_without_sharing_tree_receipts(self):
        fixtures = [self.pack(f"atlas-{i}") for i in range(4)]
        with patch.object(check, "pe_metadata", side_effect=self.metadata):
            rows = [self.check_pack(pack) for pack, _ in fixtures]
            # Returned receipt must not mutate shared metadata for another pack.
            rows[0]["imports"].append("evil.dll")
            repeated = self.check_pack(fixtures[1][0])
        self.assertEqual(len(self.calls), 1)
        self.assertEqual(len({row["assetsSha256"]["manifest.json"] for row in rows}), 4)
        self.assertEqual(len({row["binarySha256"] for row in rows}), 1)
        self.assertTrue(all(row["binarySha256"] == row["assetsSha256"]["wallpaper.dll"] for row in rows))
        self.assertEqual(repeated["imports"], ["kernel32.dll"])
        if os.name == "nt":
            self.assertIn(self.calls[0][0], [dll for _, dll in fixtures])
        else:
            self.assertNotIn(self.calls[0][0], [dll for _, dll in fixtures])

    def test_changed_dll_misses_cache_and_legacy_loader_scan_is_not_skipped(self):
        a, _ = self.pack("original")
        b, _ = self.pack("changed", b"\0not-original")
        c, _ = self.pack("forbidden", b"\0D3D11.dll")
        with patch.object(check, "pe_metadata", side_effect=self.metadata):
            self.check_pack(a)
            self.check_pack(b)
            with self.assertRaisesRegex(ValueError, "legacy graphics loader reference"):
                self.check_pack(c)
        self.assertEqual(len(self.calls), 3)
        self.assertEqual(len({identity for _, identity in self.calls}), 3)

    def test_mutation_during_snapshot_inspection_is_rejected(self):
        pack, binary = self.pack("changed-during-inspection")
        expected = hashlib.sha256(binary.read_bytes()).hexdigest()
        def mutate(tool, snapshot):
            self.assertEqual(hashlib.sha256(Path(snapshot).read_bytes()).hexdigest(), expected)
            if os.name == "nt":
                with self.assertRaises(OSError):
                    with binary.open("ab") as changed:
                        changed.write(b"changed while verifying")
                replacement = binary.with_suffix(".candidate")
                shutil.copyfile(binary, replacement)
                try:
                    with self.assertRaises(OSError):
                        os.replace(replacement, binary)
                finally:
                    if replacement.exists():
                        replacement.unlink()
            else:
                with binary.open("ab") as changed:
                    changed.write(b"changed while verifying")
            return self.metadata(tool, snapshot)
        with patch.object(check, "pe_metadata", side_effect=mutate):
            if os.name == "nt":
                self.assertEqual(self.check_pack(pack)["binarySha256"], expected)
                self.assertEqual(hashlib.sha256(binary.read_bytes()).hexdigest(), expected)
            else:
                with self.assertRaisesRegex(ValueError, "entry DLL changed during verification"):
                    self.check_pack(pack)


if __name__ == "__main__":
    unittest.main()
