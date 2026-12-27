import json, shutil, tempfile, unittest
from pathlib import Path
from release_payload import ROOT, digest, inventory, verify_reviewed_wallpaper_release


class OfficialEditions(unittest.TestCase):
    def test_distribution_defaults_use_exact_content_and_cover_separate_downloads(self):
        def unique_fields(pairs):
            self.assertEqual(len(pairs), len(dict(pairs)), "duplicate trust registry key")
            return dict(pairs)

        registry = json.loads((ROOT / "tools/official-wallpaper-trust.json").read_bytes(),
                              object_pairs_hook=unique_fields)
        defaults = registry["ordinaryDefaults"]
        self.assertIsInstance(defaults, dict)
        for digest_key, pack_id in defaults.items():
            self.assertRegex(digest_key, r"^[0-9a-f]{64}\Z")
            self.assertRegex(pack_id, r"^[a-zA-Z0-9_-]{1,128}\Z")
        # The online and low-latency editions must both remain recognized.
        self.assertGreaterEqual(list(defaults.values()).count("game-of-life"), 2)
        shipped = {record["id"] for record in registry["records"]}
        self.assertGreaterEqual(len(shipped | set(defaults.values())), 137)

    def test_reviewed_optimizations_preserve_the_published_edition_and_execution_scope(self):
        records = json.loads((ROOT / "tools/official-wallpaper-trust.json").read_bytes())["records"]
        optimized = [r for r in records if r["provenance"] == "owner-approved-optimized-20261227"]
        self.assertCountEqual(
            [r["id"] for r in optimized],
            ["paintball-native", "fir-bells", "noel-bakery", "noel-carillon", "starwish"],
        )
        self.assertCountEqual(
            [r["id"] for r in records if r["route"] == "builtinReusable"],
            ["afterimage", "carrier", "folio", "tidal-glass"],
        )
        for new in optimized:
            pack_id = new["id"]
            with self.subTest(pack_id=pack_id):
                published = [
                    r for r in records
                    if r["id"] == pack_id and r["provenance"] == "published-v0.5.3-exact"
                ]
                self.assertEqual(len(published), 1)
                old = published[0]
                self.assertEqual(new["route"], "officialOrdinary")
                for field in ("route", "entry", "abi", "renderer"):
                    self.assertEqual(new[field], old[field], field)
                self.assertCountEqual(new["imports"], old["imports"])
                changed = {name for name, sha in old["files"].items() if sha != new["files"].get(name)}
                expected_files = set(old["files"])
                expected_directories = set(old["directories"])
                expected_changes = {new["entry"]}
                if pack_id == "paintball-native":
                    expected_files.update(inventory()["generatedWallpaperFiles"][pack_id])
                    expected_directories.add("textures/baked")
                    expected_changes.add("scene.json")
                self.assertEqual(changed, expected_changes)
                self.assertEqual(set(new["files"]), expected_files)
                self.assertCountEqual(new["directories"], expected_directories)


class OfficialReleaseAuthority(unittest.TestCase):
    def setUp(self):
        scratch=tempfile.TemporaryDirectory(prefix="Action75OfficialRelease-")
        self.addCleanup(scratch.cleanup)
        self.root=Path(scratch.name).resolve()
        self.library=self.root/"library"
        self.library.mkdir()
        registry=json.loads((ROOT/"tools/official-wallpaper-trust.json").read_text())
        expected_ids={"afterimage","carrier","folio","tidal-glass","keycap-glow","stillwater"}
        self.authority=self.root/"authority"
        (self.authority/"tools").mkdir(parents=True)
        # Unit fixture contains six actual public records, including the
        # nonreusable official worker and public Stillwater edition. Full
        # 17/21/52 release checks run separately with required external assets.
        declared=inventory()
        declared["wallpapers"]={pid:declared["wallpapers"][pid] for pid in expected_ids}
        declared["bundlePacks"]={}
        declared["bundleAbi1"]=[]
        declared["christmasPacks"]=[]
        (self.authority/"tools/release-assets.json").write_text(json.dumps(declared))
        registry["records"]=[r for r in registry["records"] if r["id"] in expected_ids]
        (self.authority/"tools/official-wallpaper-trust.json").write_text(json.dumps(registry))
        self.receipt={"errors":[],"verified":[]}
        for pack_id in expected_ids:
            folder=ROOT/"wallpapers-native"/pack_id
            actual={p.relative_to(folder).as_posix():digest(p) for p in folder.rglob("*") if p.is_file()}
            matches=[r for r in registry["records"] if r["id"]==pack_id and r["files"]==actual]
            self.assertEqual(len(matches),1)
            record=matches[0]
            shutil.copytree(folder,self.library/pack_id)
            self.receipt["verified"].append({"id":pack_id,"entry":record["entry"],"abi":record["abi"],"renderer":record["renderer"],
                "assetsSha256":actual,"binarySha256":actual[record["entry"]],
                "imports":record["imports"]})
    def test_exact_current_reviewed_payload(self):
        verify_reviewed_wallpaper_release(self.authority,self.library,self.receipt)

    def test_same_id_accepts_each_whole_edition_but_not_a_mix_or_stale_receipt(self):
        # Use a public fixture to exercise the release gate without private assets.
        pack_id = "keycap-glow"
        folder = self.library / pack_id
        path = self.authority / "tools/official-wallpaper-trust.json"
        registry = json.loads(path.read_bytes())
        row = next(row for row in self.receipt["verified"] if row["id"] == pack_id)
        old = next(
            r for r in registry["records"]
            if r["id"] == pack_id and r["files"] == row["assetsSha256"]
        )
        binary, layout = folder / old["entry"], folder / "layout.json"
        new_files = dict(old["files"])
        binary.write_bytes(b"alternate test fixture")
        new_files[binary.name] = digest(binary)
        layout.write_bytes(layout.read_bytes() + b"\n")
        new_files[layout.name] = digest(layout)
        registry["records"].append(dict(old, files=new_files, provenance="test-alternate"))
        path.write_text(json.dumps(registry))

        def verify():
            verify_reviewed_wallpaper_release(self.authority, self.library, self.receipt)

        old_row = row.copy()
        row.update(assetsSha256=new_files, binarySha256=new_files[binary.name])
        verify()
        for field in ("assetsSha256", "binarySha256"):
            with self.subTest(field=field):
                current = row[field]
                row[field] = old_row[field]
                with self.assertRaisesRegex(ValueError, "PE provenance"):
                    verify()
                row[field] = current

        # Even a receipt that correctly hashes the hybrid cannot authorize it.
        shutil.copyfile(ROOT / "wallpapers-native" / pack_id / layout.name, layout)
        row["assetsSha256"] = new_files | {layout.name: digest(layout)}
        with self.assertRaisesRegex(ValueError, "tree or bytes not reviewed"):
            verify()
        shutil.copyfile(ROOT / "wallpapers-native" / pack_id / binary.name, binary)
        row.update(old_row)
        verify()

    def test_modified_asset_cannot_be_authorized_by_receipt(self):
        file=self.library/"afterimage/settings.json"
        file.write_bytes(file.read_bytes()+b"\n")
        with self.assertRaisesRegex(ValueError,"not reviewed"):
            verify_reviewed_wallpaper_release(self.authority,self.library,self.receipt)
    def test_added_dependency_and_mismatched_pe_receipt(self):
        file=self.library/"carrier/extra.dll"
        file.write_bytes(b"extra")
        with self.assertRaisesRegex(ValueError,"tree or bytes not reviewed"):
            verify_reviewed_wallpaper_release(self.authority,self.library,self.receipt)
        file.unlink()
        self.receipt["verified"][0]["imports"].append("extra.dll")
        with self.assertRaisesRegex(ValueError,"PE provenance"):
            verify_reviewed_wallpaper_release(self.authority,self.library,self.receipt)

if __name__=="__main__":
    unittest.main()
