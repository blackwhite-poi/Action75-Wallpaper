"""Regression tests for the installer payload and source archive inventory."""

import hashlib
import os
import io
import json
from pathlib import Path
import re
import runpy
import shutil
import subprocess
import tempfile
import unittest
from unittest.mock import patch
from urllib.parse import quote
from zipfile import ZipFile

from release_build import OUTPUTS, build_inputs, build_release, validate_receipt
from release_payload import (
    DATA_WORKER, GAME_INPUT, ROOT, WORKER, digest, external_wallpaper_assets, inventory, release_files, stage_assets,
    installer_name, wallpaper_abi, write_pack_entries,
)
from release_qa_binaries import snapshot, verify_binaries, verify_input_status


SOURCE = runpy.run_path(str(ROOT / "tools/package-source.py"))
RESTORE = runpy.run_path(str(ROOT / "tools/restore-wallpaper-assets.py"))
LIBRARY = runpy.run_path(str(ROOT / "tools/package-wallpaper-library.py"))


class InstallerLabelTests(unittest.TestCase):
    def test_beta_preserves_version_and_qa_identity(self):
        for qa, beta, expected in (
            (False, False, "Action75-Wallpaper-Setup-0.5.3-x64.exe"),
            (False, True, "Action75-Wallpaper-Setup-0.5.3-beta-x64.exe"),
            (True, False, "Action75-Wallpaper-QA-Setup-0.5.3-x64.exe"),
            (True, True, "Action75-Wallpaper-QA-Setup-0.5.3-beta-x64.exe"),
        ):
            with self.subTest(qa=qa, beta=beta):
                self.assertEqual(installer_name("0.5.3", qa=qa, beta=beta), expected)


class InstalledUpdate(unittest.TestCase):
    def setUp(self):
        scratch = tempfile.TemporaryDirectory(prefix="Action75UpdateTest-")
        self.addCleanup(scratch.cleanup)
        self.app = Path(scratch.name)
        self.receipt = {}
        for path in OUTPUTS:
            installed = self.app / path
            installed.parent.mkdir(parents=True, exist_ok=True)
            installed.write_bytes(path.name.encode())
            self.receipt[path.as_posix()] = digest(installed)

    def test_upgrade_matches_complete_receipt_and_rejects_changed_helper(self):
        self.assertIn(GAME_INPUT.as_posix(), self.receipt)
        self.assertEqual(verify_binaries(self.app, self.receipt), self.receipt)
        (self.app / GAME_INPUT).write_bytes(b"changed")
        with self.assertRaisesRegex(RuntimeError, "Action75GameInput"):
            verify_binaries(self.app, self.receipt)

    def test_legacy_rollback_detects_leftover_data_worker(self):
        data = self.app / DATA_WORKER
        data.unlink()
        with self.assertRaises(FileNotFoundError):
            snapshot(self.app, legacy=True)
        original = snapshot(self.app, allow_missing_data_worker=True)
        self.assertNotIn(DATA_WORKER.as_posix(), original)
        verify_binaries(self.app, original, allow_missing_data_worker=True)
        with self.assertRaises(FileNotFoundError):
            verify_binaries(self.app, self.receipt)
        data.write_bytes(b"candidate")
        with self.assertRaisesRegex(RuntimeError, "Action75DataWorker"):
            verify_binaries(self.app, original, allow_missing_data_worker=True)

    def test_legacy_rollback_detects_leftover_helper(self):
        helper = self.app / GAME_INPUT
        helper.unlink()
        original = snapshot(self.app, legacy=True)
        self.assertNotIn(GAME_INPUT.as_posix(), original)
        verify_binaries(self.app, original, legacy=True)
        with self.assertRaises(FileNotFoundError):
            verify_binaries(self.app, self.receipt)
        helper.write_bytes(b"candidate")
        with self.assertRaisesRegex(RuntimeError, "Action75GameInput"):
            verify_binaries(self.app, original, legacy=True)
        (self.app / WORKER).unlink()
        with self.assertRaises(FileNotFoundError):
            snapshot(self.app, legacy=True)

    def test_rollback_requires_preexisting_helper_even_in_legacy_mode(self):
        original = snapshot(self.app, legacy=True)
        (self.app / GAME_INPUT).unlink()
        with self.assertRaisesRegex(RuntimeError, "Action75GameInput"):
            verify_binaries(self.app, original, legacy=True)

    def test_legacy_missing_input_field_does_not_relax_current_checks(self):
        verify_input_status({}, expected=False)
        verify_input_status({"gameInputAvailable": True})
        for status in ({}, {"gameInputAvailable": False}, {"gameInputAvailable": 1}):
            with self.assertRaises(RuntimeError):
                verify_input_status(status)
        with self.assertRaises(RuntimeError):
            verify_input_status({"gameInputAvailable": True}, expected=False)


class ReleasePackaging(unittest.TestCase):
    def setUp(self):
        scratch = tempfile.TemporaryDirectory(prefix="Action75PackagingTest-")
        self.addCleanup(scratch.cleanup)
        self.root = Path(scratch.name).resolve()
        for entry in SOURCE["SOURCE_ENTRIES"]:
            path = self.root / entry
            if (ROOT / entry).is_dir():
                self.write(path / "example.txt", "source")
            else:
                self.write(entry, "source")
        self.write("apps/manager/Cargo.toml", '[package]\nversion = "0.3.1"\n')
        self.write("apps/manager/Cargo.lock", "test lock")
        header = SOURCE["JSON_HEADER"]
        shutil.copyfile(ROOT / header, self.root / header)
        manifest = inventory()
        self.write("tools/release-assets.json", json.dumps(manifest))
        for file in manifest["files"]:
            self.write(file, "release asset")
        self.write("EULA.txt", "\ufeffAction75 软件许可协议")
        for pack_id, files in manifest["wallpapers"].items():
            for file in files:
                contents = json.dumps({"id": pack_id}) if file == "manifest.json" else "wallpaper asset"
                self.write(f"wallpapers-native/{pack_id}/{file}", contents)

    def write(self, relative, content):
        path = self.root / relative
        path.parent.mkdir(parents=True, exist_ok=True)
        path.write_text(content, encoding="utf-8")

    def staged_collection(self, *, extended=True):
        library = self.root / "candidate"
        shutil.copytree(self.root / "wallpapers-native", library)
        assets = inventory(self.root)
        packs = dict.fromkeys(assets["christmasPacks"], assets["christmasFiles"])
        if extended:
            packs.update(assets["bundlePacks"])
        for name, files in packs.items():
            for file in files:
                content = "licensed " + name
                if file == "manifest.json":
                    content = json.dumps({"id": name})
                elif file == "LICENSE.txt":
                    content = "release asset"
                self.write(library / name / file, content)
        return library

    def test_editions_use_one_water_slot_and_match_installer_entries(self):
        public = inventory(self.root)
        self.assertEqual(len(public["wallpapers"]), 17)
        self.assertEqual(wallpaper_abi(public, "stillwater"), 2)
        self.assertEqual(public["bundlePacks"].keys() & public["wallpapers"].keys(), {"stillwater"})
        library = self.staged_collection()
        assets = inventory(self.root, wallpapers=library)
        self.assertEqual(len(assets["wallpapers"]), 52)
        self.assertEqual(len(assets["bundlePacks"]), 32)
        self.assertEqual(wallpaper_abi(assets, "stillwater"), 1)
        self.assertEqual(sum(wallpaper_abi(assets, p) == 1 for p in assets["wallpapers"]), 5)
        payload = self.root / "payload"
        stage_assets(self.root, payload, wallpapers=library)
        entries = self.root / "files.iss"
        write_pack_entries(self.root, entries, wallpapers=payload / "wallpapers-native")
        text = entries.read_text("ascii")
        self.assertEqual(len(text.splitlines()), 52)
        self.assertEqual(text.count("CanInstallPack('stillwater')"), 1)
        fingerprints = Path(str(entries) + ".stock.iss").read_text("ascii")
        self.assertIn(digest(payload / "wallpapers-native/cw-snow/wallpaper.dll"), fingerprints)
        self.assertIn(digest(ROOT / "wallpapers-native/stillwater/wallpaper.dll"), fingerprints)
        self.assertIn(digest(ROOT / "wallpapers-native/afterimage/wallpaper.dll"), fingerprints)
        self.assertIn(digest(payload / "wallpapers-native/afterimage/wallpaper.dll"), fingerprints)
        guards = Path(str(entries) + ".protect.iss").read_text("ascii").splitlines()
        self.assertEqual(guards, [
            "  ProtectImportedPack(" + line.split("CanInstallPack(", 1)[1] + ";"
            for line in text.splitlines()
        ])
        self.assertEqual((payload / "wallpapers-native/stillwater/wallpaper.dll").read_bytes(), b"licensed stillwater")

    def test_christmas_only_staging_remains_compatible(self):
        library = self.staged_collection(extended=False)
        assets = inventory(self.root, wallpapers=library)
        self.assertEqual(len(assets["wallpapers"]), 21)
        self.assertEqual(wallpaper_abi(assets, "stillwater"), 2)

    def test_uninstall_retains_guards_when_a_smaller_edition_reuses_the_install(self):
        for count, library in [(17, None), (21, self.staged_collection(extended=False))]:
            entries = self.root / f"{count}.iss"
            write_pack_entries(self.root, entries, wallpapers=library)
            self.assertEqual(len(entries.read_text("ascii").splitlines()), count)
            guards = Path(str(entries) + ".protect.iss").read_text("ascii").splitlines()
            self.assertEqual(len(guards), 52)
            for name in ("gd-reeds", "cw-snow", "fir-bells"):
                self.assertIn(f"  ProtectImportedPack('{name}');", guards)
            records = Path(str(entries) + ".stock.iss").read_text("ascii")
            old = inventory()["bundleFingerprints"]["gd-reeds"][0]
            self.assertIn(old["wallpaper.dll"][0], records)

    def test_paintball_material_revisions_are_indivisible(self):
        assets = inventory()
        records = assets["bundleFingerprints"]["paintball-native"]
        baked = set(assets["generatedWallpaperFiles"]["paintball-native"])
        self.assertTrue(baked)
        previous = [r for r in records if baked.isdisjoint(r)]
        self.assertEqual(len(previous), 2)
        optimized, = [r for r in records if not baked.isdisjoint(r)]
        self.assertEqual(set(optimized), set(previous[0]) | baked)
        materials = [name for name in previous[0] if name.endswith(".efkmatd")]
        self.assertTrue(materials)
        for name in materials:
            self.assertTrue(all(len(r[name]) == 1 for r in records))
            self.assertNotEqual(previous[0][name], previous[1][name])
            self.assertEqual(optimized[name], previous[0][name])
        for name in ("scene.json", "wallpaper.dll"):
            self.assertTrue(all(optimized[name][0] not in r[name] for r in previous))

    def test_optimized_upgrade_guards_preserve_whole_release_trees(self):
        assets = inventory()
        registry = json.loads((ROOT / "tools/official-wallpaper-trust.json").read_bytes())
        for pack_id in ["paintball-native", *assets["christmasPacks"]]:
            with self.subTest(pack=pack_id):
                records = assets["bundleFingerprints"][pack_id]
                releases = [r for r in registry["records"] if r["id"] == pack_id]
                self.assertGreaterEqual(len(releases), 2)
                for release in releases:
                    # Each official tree must match exactly one complete upgrade
                    # record. Legacy JSON line endings can have alternatives.
                    files = release["files"]
                    matches = [r for r in records if r.keys() == files.keys()
                               and all(value in r[name] for name, value in files.items())]
                    self.assertEqual(len(matches), 1)
                    self.assertEqual(matches[0]["wallpaper.dll"], [files["wallpaper.dll"]])
                    if release["provenance"] != "published-v0.5.3-exact":
                        # New guards must not authorize hybrids of old and new files.
                        self.assertEqual(matches[0], {name: [h] for name, h in files.items()})

    def test_public_zip_never_takes_licensed_water_from_full_staging(self):
        library = self.staged_collection()
        archive = SOURCE["write_archive"](self.root, self.root / "release", wallpapers=library)
        prefix = "ACTION75-0.3.1/wallpapers-native/"
        with ZipFile(archive) as source:
            packs = {p[len(prefix):].split("/")[0] for p in source.namelist() if p.startswith(prefix)}
            self.assertEqual(packs, set(inventory(self.root)["wallpapers"]))
            self.assertEqual(source.read(prefix + "stillwater/wallpaper.dll"), b"wallpaper asset")
            self.assertEqual(source.read(prefix + "stillwater/settings.json"), b"wallpaper asset")
            self.assertNotIn(prefix + "stillwater/LICENSE.txt", source.namelist())
        self.write("wallpapers-native/stillwater/LICENSE.txt", "release asset")
        with self.assertRaisesRegex(ValueError, "licensed replacement"):
            SOURCE["write_archive"](self.root, self.root / "unsafe", wallpapers=library)

    def test_licensed_pack_rejects_unknown_files_modified_license_wrappers_and_missing_assets(self):
        library = self.staged_collection()
        snow = library / "cw-snow"
        for name, value in [("private.txt", "unexpected"), ("LICENSE.txt", "wrong"),
                            ("manifest.json", '{"id":"cw-snow","_action75Revision":"local"}'),
                            ("wallpaper.dll", None)]:
            file = snow / name
            saved = file.read_bytes() if file.exists() else None
            if value is None:
                file.unlink()
            else:
                self.write(file, value)
            with self.subTest(name=name), self.assertRaises(ValueError):
                inventory(self.root, wallpapers=library)
            if saved is None:
                file.unlink()
            else:
                file.write_bytes(saved)
        snow.rename(self.root / "missing")
        with self.assertRaises(FileNotFoundError):
            inventory(self.root, wallpapers=library)

    def test_upgrade_recognizes_public_water_files_in_both_line_endings(self):
        records = inventory()["bundleFingerprints"]["stillwater"]
        guard, = [record for record in records if "LICENSE.txt" not in record]
        for name in inventory()["wallpapers"]["stillwater"]:
            data = (ROOT / "wallpapers-native/stillwater" / name).read_bytes()
            variants = [data]
            if name.endswith(".json"):
                lf = data.replace(b"\r\n", b"\n")
                variants = [lf, lf.replace(b"\n", b"\r\n")]
            for value in variants:
                fingerprint = hashlib.sha256(value).hexdigest()
                self.assertIn(fingerprint, guard[name])

    def test_library_catalog_urls_match_manager_and_legacy_staging(self):
        manager = (ROOT / "apps/manager/src/online_wallpapers.rs").read_text("utf-8")
        github = re.search(r'const GITHUB: &str =\s*"([^"]+)"', manager)[1]
        gitee = re.search(r'const GITEE: &str =\s*"([^"]+)"', manager)[1]
        extension = LIBRARY["EXTENSION"]
        self.write("extension/manifest.json", json.dumps({"id": extension}))
        names = {}
        entries = []
        for i, key in enumerate([*inventory()["wallpapers"], extension]):
            name = f"样本 {i}%.zip"
            names[key] = name
            prefix = ("", github + "/", gitee + "/")[i % 3]
            preview = f"previews/{key}.jpg"
            self.write(preview, "preview")
            entries.append(dict(id=key, name=key, preview=preview, download=prefix + "packs/" + quote(name)))
        self.write("catalog.json", json.dumps(dict(version=1, wallpapers=entries)))

        def check_pack(pack, *args, **kwargs):
            return {"assetsSha256": {"manifest.json": digest(pack / "manifest.json")}, "binarySha256": "stub"}

        template = self.root
        with patch.dict(LIBRARY["CHECK"], check_pack=check_pack):
            for mode in ("published", "legacy", "republished"):
                options = {"relative_downloads": True} if mode == "legacy" else {}
                result = LIBRARY["prepare"](template, self.root / mode, self.root / "wallpapers-native",
                                            self.root / "extension", None, **options)
                catalog = json.loads((result / "catalog.json").read_bytes())["wallpapers"]
                assets = json.loads((result / "verification.json").read_bytes())["packs"]
                self.assertEqual([entry["id"] for entry in catalog], list(names))
                for entry, asset in zip(catalog, assets, strict=True):
                    name = names[entry["id"]]
                    expected = "packs/" + quote(name)
                    self.assertEqual(entry["download"], expected if options else github + "/" + expected)
                    self.assertEqual(asset["file"], "packs/" + name)
                    path = result / asset["file"]
                    self.assertEqual((entry["size"], entry["sha256"]), (path.stat().st_size, digest(path)))
                    self.assertEqual((asset["bytes"], asset["sha256"]), (entry["size"], entry["sha256"]))
                template = result

    def test_library_rejects_encoded_separators_and_oversized_url_segments(self):
        for name in ("folder%2Fsample.zip", "folder%5Csample.zip", "样" * 43 + ".zip"):
            with self.subTest(name=name), self.assertRaises(ValueError):
                LIBRARY["archive_name"]("packs/" + name)

    def test_explicit_inventory_cannot_ship_or_replace_user_state(self):
        for name in ("data/app-settings.json", "Data/execution-policy.v1.dat"):
            with self.subTest(name=name):
                assets = inventory()
                assets["files"].append(name)
                self.write("tools/release-assets.json", json.dumps(assets))
                self.write(name, "private state")
                destination = self.root / ("payload-" + Path(name).stem)
                with self.assertRaisesRegex(ValueError, "user state"):
                    stage_assets(self.root, destination)
                self.assertFalse(destination.exists())
                with self.assertRaisesRegex(ValueError, "user state"):
                    SOURCE["write_archive"](self.root, self.root / "release")

    def test_installer_and_source_ship_the_same_license_documents(self):
        documents = ("EULA.txt", "LICENSE", "LICENSING.md", "Licenses/Apache-2.0.txt",
                     "BUNDLE-LICENSE.txt", "CHRISTMAS-LICENSE.txt")
        for name in documents:
            shutil.copyfile(ROOT / name, self.root / name)
        # Preserve v0.5.3's Apache text across LF and CRLF checkouts.
        original = (self.root / "Licenses/Apache-2.0.txt").read_bytes().replace(b"\r\n", b"\n")
        self.assertEqual(hashlib.sha256(original).hexdigest(),
                         "cfc7749b96f63bd31c3c42b5c471bf756814053e847c10f3eb003417bc523d30")
        self.assertNotEqual((self.root / "LICENSE").read_bytes().replace(b"\r\n", b"\n"), original)
        payload = self.root / "payload"
        stage_assets(self.root, payload)
        with ZipFile(SOURCE["write_archive"](self.root, self.root / "release")) as archive:
            for name in documents:
                expected = (ROOT / name).read_bytes()
                self.assertEqual((payload / name).read_bytes(), expected)
                self.assertEqual(archive.read("ACTION75-0.3.1/" + name), expected)

    def test_license_omissions_or_unreadable_eula_fail_before_packaging(self):
        for omitted in ("EULA.txt", "LICENSE", "LICENSING.md", "Licenses/Apache-2.0.txt"):
            assets = inventory()
            assets["files"].remove(omitted)
            self.write("tools/release-assets.json", json.dumps(assets))
            for external in (False, True):
                with self.subTest(omitted=omitted, external=external), self.assertRaisesRegex(ValueError, "license"):
                    release_files(self.root, include_external=external)
        self.write("tools/release-assets.json", json.dumps(inventory()))
        for content in (b"missing BOM", b"\xef\xbb\xbf  ", b"\xef\xbb\xbf\xff", b"\xef\xbb\xbfa\x00b"):
            (self.root / "EULA.txt").write_bytes(content)
            with self.subTest(content=content), self.assertRaises(ValueError):
                stage_assets(self.root, self.root / "payload")
            self.assertFalse((self.root / "payload").exists())

    def test_shared_inventory_excludes_personal_files_and_old_payload(self):
        self.write("wallpapers-native/personal-import/manifest.json", '{"id": "personal-import"}')
        self.write("wallpapers-native/paintball-native/personal-photo.png", "personal")
        self.write("release/payload/assets/retired.png", "stale prior release")
        self.write("apps/manager/vendor/egui-wgpu/src/lib.rs", "patched renderer")
        self.write("apps/manager/vendor/epaint/src/lib.rs", "localized renderer")
        self.write("tools/vendor/compiler.exe", "local tool")
        self.write("tools/build-player.ps1", "build entry point")
        self.write("tools/build-temp/temp.obj", "build output")
        expected = {path.as_posix() for path in release_files(self.root)}

        staged = self.root / "fresh-payload"
        stage_assets(self.root, staged)
        self.assertEqual(
            {path.relative_to(staged).as_posix() for path in staged.rglob("*") if path.is_file()},
            expected,
        )
        output = SOURCE["write_archive"](self.root, self.root / "release")
        with ZipFile(output) as archive:
            asset_roots = ("assets/", "existing-resources/", "Licenses/", "wallpapers-native/")
            files = {name.split("/", 1)[1] for name in archive.namelist()}
            self.assertEqual(files & expected, expected - {p.as_posix() for p in external_wallpaper_assets(self.root)})
            self.assertFalse({name for name in files if name.startswith(asset_roots)} - expected)
            self.assertIn("apps/manager/vendor/egui-wgpu/src/lib.rs", files)
            self.assertIn("apps/manager/vendor/epaint/src/lib.rs", files)
            self.assertNotIn("tools/vendor/compiler.exe", files)
            self.assertIn("tools/build-player.ps1", files)
            self.assertNotIn("tools/build-temp/temp.obj", files)
            self.assertFalse(any(name.startswith("release/") for name in files))
        self.assertTrue((self.root / "release/payload/assets/retired.png").is_file())

    def test_every_shipped_wallpaper_is_a_self_contained_native_pack(self):
        for pack_id, files in inventory()["wallpapers"].items():
            pack = ROOT / "wallpapers-native" / pack_id
            manifest = json.loads((pack / "manifest.json").read_bytes())
            self.assertEqual((manifest["id"], manifest["kind"]), (pack_id, "native"))
            self.assertIn((manifest["abi"], manifest.get("renderer")), {(1, None), (1, "d3d11"), (2, "d3d12")})
            for field in ("entry", "settings", "preview"):
                self.assertIn(manifest[field], files)
                self.assertTrue((pack / manifest[field]).is_file())
        black_hole = Path("black-hole/pack/wallpaper.dll")
        self.assertEqual((ROOT / "examples/native-wallpapers" / black_hole).read_bytes(),
                         (ROOT / "wallpapers-native/black-hole/wallpaper.dll").read_bytes())

    def test_missing_fireworks_manifest_fails_both_outputs(self):
        (self.root / "wallpapers-native/night-fireworks/manifest.json").unlink()
        staged = self.root / "fresh-payload"
        with self.assertRaises(FileNotFoundError):
            stage_assets(self.root, staged)
        with self.assertRaises(FileNotFoundError):
            SOURCE["write_archive"](self.root, self.root / "release")
        self.assertFalse(staged.exists())

    def test_offline_source_rearchive_with_sdk(self):
        author_dependencies = (
            "examples/author-wallpapers/sources/dx12/night-orbit-trio/vendor/nlohmann-LICENSE.txt",
            "examples/author-wallpapers/sources/dx12/night-orbit-trio/vendor/nlohmann/json.hpp",
            "examples/author-wallpapers/sources/dx12/soundings-echo/vendor/nlohmann/json.hpp",
        )
        for dependency in author_dependencies:
            self.write(dependency, "bundled author dependency")
        first = SOURCE["write_archive"](self.root, self.root / "release")
        unpacked = self.root / "unpacked"
        with ZipFile(first) as archive:
            archive.extractall(unpacked)
            files = {name: archive.read(name) for name in archive.namelist()}
        source = unpacked / "ACTION75-0.3.1"
        self.assertTrue((source / SOURCE["JSON_HEADER"]).is_file())
        self.assertTrue((source / "Licenses/nlohmann-json-LICENSE.txt").is_file())
        for dependency in author_dependencies:
            self.assertTrue((source / dependency).is_file(), dependency)
        self.assertFalse(any((source / path).exists() for path in external_wallpaper_assets(source)))
        with self.assertRaises(FileNotFoundError):
            release_files(source)
        second = SOURCE["write_archive"](source, self.root / "again")
        with ZipFile(second) as archive:
            self.assertEqual({name: archive.read(name) for name in archive.namelist()}, files)

    def test_new_source_shaders_are_not_treated_as_historical_external_assets(self):
        items = inventory(self.root)
        relative = Path("wallpapers-native/paintball-native/shaders/NewPixel.cso")
        items["wallpapers"]["paintball-native"].append("shaders/NewPixel.cso")
        self.write("tools/release-assets.json", json.dumps(items))
        self.write(relative, "test shader")
        self.assertIn(relative, release_files(self.root, include_external=False))

    def test_generated_textures_follow_the_complete_staged_pack(self):
        items = inventory(self.root)
        names = ["textures/baked/canvas.dds", "textures/baked/splash.dds"]
        items["generatedWallpaperFiles"] = {"paintball-native": names}
        self.write("tools/release-assets.json", json.dumps(items))
        pack = Path("wallpapers-native/paintball-native")
        generated = {pack / name for name in names}
        self.assertTrue(generated.isdisjoint(release_files(self.root)))
        self.write(pack / names[0], "canvas mip chain")
        with self.assertRaisesRegex(ValueError, "Incomplete generated assets"):
            release_files(self.root)
        self.write(pack / names[1], "splash mip chain")
        stage = self.root / "payload"
        stage_assets(self.root, stage)
        self.assertTrue(all((stage / file).is_file() for file in generated))
        self.assertTrue(generated.isdisjoint(release_files(self.root, include_external=False)))
        self.assertTrue(generated.isdisjoint(external_wallpaper_assets(self.root)))

    def test_staged_library_overrides_only_wallpaper_assets(self):
        library = self.root / "candidate-library"
        shutil.copytree(self.root / "wallpapers-native", library)
        binary = Path("afterimage/wallpaper.dll")
        (library / binary).write_bytes(b"verified DX12 wallpaper")
        staged = self.root / "payload"
        stage_assets(self.root, staged, wallpapers=library)
        relative = Path("wallpapers-native") / binary
        self.assertEqual((staged / relative).read_bytes(), b"verified DX12 wallpaper")
        self.assertEqual((self.root / relative).read_bytes(), b"wallpaper asset")
        archive = SOURCE["write_archive"](self.root, self.root / "release", wallpapers=library)
        with ZipFile(archive) as zip_file:
            self.assertEqual(zip_file.read(f"ACTION75-0.3.1/{relative.as_posix()}"),
                             b"verified DX12 wallpaper")

    def test_build_receipt_rejects_wrong_worker_and_version(self):
        receipt = self.root / "compiled/build.json"
        for relative, path in OUTPUTS.items():
            self.write(receipt.parent / path, str(relative))
        contents = build_inputs(self.root, None)
        contents["sha256"] = {
            relative.as_posix(): digest(receipt.parent / path) for relative, path in OUTPUTS.items()
        }
        self.write(receipt, json.dumps(contents))
        with patch("release_build.file_version", return_value="0.3.1"):
            validate_receipt(self.root, receipt)
            worker = receipt.parent / OUTPUTS[WORKER]
            original = worker.read_bytes()
            worker.unlink()
            with self.assertRaisesRegex(ValueError, "Action75WallpaperWorker"):
                validate_receipt(self.root, receipt)
            worker.write_bytes(b"worker copied from a different build")
            with self.assertRaisesRegex(ValueError, "Action75WallpaperWorker"):
                validate_receipt(self.root, receipt)
            worker.write_bytes(original)
            data_worker = receipt.parent / OUTPUTS[DATA_WORKER]
            original_data = data_worker.read_bytes()
            data_worker.unlink()
            with self.assertRaisesRegex(ValueError, "Action75DataWorker"):
                validate_receipt(self.root, receipt)
            data_worker.write_bytes(b"data worker copied from another build")
            with self.assertRaisesRegex(ValueError, "Action75DataWorker"):
                validate_receipt(self.root, receipt)
            data_worker.write_bytes(original_data)
        with patch("release_build.file_version", return_value="0.3.0"):
            with self.assertRaisesRegex(ValueError, "Wrong executable version"):
                validate_receipt(self.root, receipt)

    def test_same_version_source_or_compiler_change_requires_rebuild(self):
        receipt = self.root / "out/build.json"
        for relative, path in OUTPUTS.items():
            self.write(receipt.parent / path, str(relative))
        baseline = build_inputs(self.root, None)
        baseline["sha256"] = {
            relative.as_posix(): digest(receipt.parent / path) for relative, path in OUTPUTS.items()
        }
        self.write(receipt, json.dumps(baseline))
        with patch("release_build.file_version", return_value="0.3.1"):
            self.write("apps/manager/target/debug/tmp.txt", "generated")
            validate_receipt(self.root, receipt)
            for file in ("apps/manager/src/main.rs", "native/windows-player/src/main.cpp",
                         "native/windows-player/include/NewHeader.h", "native/windows-player/materials/light.hlsl",
                         "examples/native-wallpapers/field-keycap/shaders/Field.hlsl",
                         "examples/native-wallpapers/surface-scenes/materials/LayerColor.hlsli", "tools/official-wallpaper-trust.json"):
                self.write(file, "changed")
                with self.assertRaisesRegex(ValueError, "source"):
                    validate_receipt(self.root, receipt)
                (self.root / file).unlink()
            with patch.dict(os.environ, ACTION75_UPDATE_REPO="qa/changed"):
                with self.assertRaisesRegex(ValueError, "compiler options"):
                    validate_receipt(self.root, receipt)

    def test_build_cache_cannot_cross_source_trees_or_qa_modes(self):
        from release_build import claim_build_directory
        out = self.root / "out"
        out.mkdir()
        claim_build_directory(out, self.root, None)
        claim_build_directory(out, self.root, None)
        for root, token in [(self.root / "other", None), (self.root, "qa")]:
            with self.assertRaisesRegex(ValueError, "separate build directory"):
                claim_build_directory(out, root, token)

    def test_failed_rebuild_invalidates_the_previous_receipt(self):
        receipt = self.root / "compiled/build.json"
        for relative, path in OUTPUTS.items():
            self.write(receipt.parent / path, str(relative))
        previous = build_inputs(self.root, None)
        previous["sha256"] = {
            relative.as_posix(): digest(receipt.parent / path) for relative, path in OUTPUTS.items()
        }
        self.write(receipt, json.dumps(previous))
        with patch("release_build.file_version", return_value="0.3.1"):
            validate_receipt(self.root, receipt)
        failed = subprocess.CalledProcessError(1, ["cargo", "build"])
        with patch("release_build.subprocess.run", side_effect=failed):
            with self.assertRaises(subprocess.CalledProcessError):
                build_release(receipt.parent, root=self.root, cargo="cargo")
        self.assertFalse(receipt.exists())

    def test_source_archive_rejects_redirected_inputs(self):
        path = self.root / "docs/redirected.md"
        self.write(path, "private file")
        real_resolve = Path.resolve

        def resolve(file, *, strict=False):
            if file == path:
                return self.root.parent / "unrelated.md"
            return real_resolve(file, strict=strict)

        output = self.root / "release/ACTION75-source-0.3.1.zip"
        self.write(output, "previous archive")
        with patch.object(Path, "resolve", resolve):
            with self.assertRaisesRegex(ValueError, "Source archive input redirects"):
                SOURCE["write_archive"](self.root, output.parent)
        self.assertEqual(output.read_text(), "previous archive")

    def run_asset_restore(self, files, archive_members, before_download=lambda: None):
        def restore_data(*args, **kwargs):
            before_download()
            return io.BytesIO(frozen)

        archive_data = io.BytesIO()
        with ZipFile(archive_data, "w") as archive:
            for name, value in archive_members.items():
                archive.writestr(name, value)
        frozen = archive_data.getvalue()
        run = RESTORE["main"]
        with patch.dict(run.__globals__, {
            "ROOT": self.root,
            "external_wallpaper_assets": lambda root: files,
            "urlopen": restore_data,
            "SHA256": hashlib.sha256(frozen).hexdigest(),
        }):
            run()

    def test_asset_restore_leaves_existing_file_created_during_download(self):
        relative = Path("wallpapers-native/fixture/a.txt")
        missing = Path("wallpapers-native/fixture/b.txt")
        self.run_asset_restore([relative, missing], {"fixture/a.txt": "archive", "fixture/b.txt": "restored"},
                               before_download=lambda: self.write(relative, "new local asset"))
        self.assertEqual((self.root / relative).read_text(), "new local asset")
        self.assertEqual((self.root / missing).read_text(), "restored")

    def test_asset_restore_rejects_missing_member_before_writing(self):
        first, second = (Path("wallpapers-native/fixture") / f"{name}.txt" for name in ("a", "b"))
        with self.assertRaisesRegex(ValueError, "Wallpaper archive is missing fixture/b.txt"):
            self.run_asset_restore([first, second], {"fixture/a.txt": "archive"})
        self.assertFalse((self.root / first).exists())


if __name__ == "__main__":
    unittest.main()
