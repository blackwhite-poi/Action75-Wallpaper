"""Stage the same distribution assets for installer builds and source archives."""

import argparse
import codecs
import hashlib
import json
import os
from pathlib import Path
import re
import shutil
import subprocess
import sys
import tempfile
import tomllib


ROOT = Path(__file__).resolve().parents[1]
MANAGER = Path("dist/Action75Manager/Action75Manager.exe")
PLAYER = Path("dist/Action75Native/Action75Native.exe")
WORKER = PLAYER.with_name("Action75WallpaperWorker.exe")
DATA_WORKER = PLAYER.with_name("Action75DataWorker.exe")
GAME_INPUT = PLAYER.with_name("Action75GameInput.exe")
LICENSE_DOCUMENTS = ("EULA.txt", "LICENSE", "LICENSING.md", "Licenses/Apache-2.0.txt",
                     "BUNDLE-LICENSE.txt", "CHRISTMAS-LICENSE.txt")
# Prefer the project compiler; CI and developer machines can use an installed copy.
_bundled_compiler = ROOT / "tools/vendor/InnoSetup/ISCC.exe"
_compiler_locations = [_bundled_compiler, shutil.which("ISCC.exe")]
for variable in ("ProgramFiles(x86)", "ProgramFiles"):
    if directory := os.getenv(variable):
        _compiler_locations.extend(Path(directory) / f"Inno Setup {major}/ISCC.exe" for major in (7, 6))
DEFAULT_COMPILER = next((Path(path) for path in _compiler_locations if path and Path(path).is_file()), _bundled_compiler)


def version(root=ROOT):
    cargo = (root / "apps/manager/Cargo.toml").read_text(encoding="utf-8")
    return tomllib.loads(cargo)["package"]["version"]


def _licensed_pack(root, library, name, files, license_name):
    folder = library / name
    if not re.fullmatch(r"[a-z0-9-]+", name) or "LICENSE.txt" not in files:
        raise ValueError(f"Invalid licensed pack declaration: {name}")
    expected = (root / license_name).read_bytes()
    if not expected or (folder / "LICENSE.txt").read_bytes() != expected:
        raise ValueError(f"Missing or incorrect wallpaper license: {name}")
    # Never package a private revision wrapper, stale development files or a
    # pack with a missing shader. All runtime filenames must be reviewed.
    actual = {p.relative_to(folder).as_posix() for p in folder.rglob("*") if p.is_file()}
    if actual != set(files) or len(files) != len({path.casefold() for path in files}):
        raise ValueError(f"Unexpected contents in {name}: {sorted(actual.symmetric_difference(files))}")
    manifest = json.loads((folder / "manifest.json").read_bytes())
    if manifest.get("id") != name or "_action75Revision" in manifest:
        raise ValueError(f"Expected a flat release manifest for {name}")


def inventory(root=ROOT, *, wallpapers=None):
    assets = json.loads((root / "tools/release-assets.json").read_text(encoding="utf-8"))
    if wallpapers is None:
        return assets
    # Public builds have no dependency on the separately licensed assets.
    # Any new pack activates the entire edition, including the four Christmas
    # packs. Older Christmas-only staging libraries remain supported.
    stock = assets["wallpapers"]
    bundles = assets.get("bundlePacks", {})
    christmas = assets.get("christmasPacks", [])
    if bundles and (set(bundles) & set(stock) != {"stillwater"}
                    or not set(assets["bundleAbi1"]).issubset(bundles)):
        raise ValueError("Only stillwater may override a public wallpaper")
    if (set(christmas) & (set(stock) | set(bundles)) or len(christmas) != len(set(christmas))):
        raise ValueError("Duplicate Christmas wallpaper ID")
    extended = any((wallpapers / name).exists() for name in bundles if name not in stock)
    if bundles and (wallpapers / "stillwater/LICENSE.txt").is_file():
        extended = True
    if extended or any((wallpapers / name).exists() for name in christmas):
        for name in christmas:
            files = assets["christmasFiles"]
            _licensed_pack(root, wallpapers, name, files, "CHRISTMAS-LICENSE.txt")
            stock[name] = files
    if extended:
        for name, files in bundles.items():
            _licensed_pack(root, wallpapers, name, files, "BUNDLE-LICENSE.txt")
            stock[name] = files
        assets["prebuiltNativeWallpapers"].extend(assets["bundleAbi1"])
    return assets


def wallpaper_abi(assets, pack_id):
    return 1 if pack_id in assets.get("prebuiltNativeWallpapers", ()) else 2


def wallpaper_files(assets, pack_id, directory, *, include_generated=True):
    names = assets["wallpapers"][pack_id]
    if not include_generated:
        return names
    generated = assets.get("generatedWallpaperFiles", {}).get(pack_id, [])
    present = [name for name in generated if (directory / name).is_file()]
    if present and len(present) != len(generated):
        raise ValueError(f"Incomplete generated assets in {directory}: {sorted(set(generated) - set(present))}")
    return [*names, *present]


def external_wallpaper_assets(root=ROOT):
    included = inventory(root)
    files = set()
    for pack_id, names in included.get("externalWallpaperFiles", {}).items():
        if not set(names).issubset(included["wallpapers"].get(pack_id, [])):
            raise ValueError(f"External assets for {pack_id} must appear in the release inventory")
        files.update(Path("wallpapers-native", pack_id, name) for name in names)
    return files


def release_asset(root, relative, wallpapers=None, *, public_only=False):
    if relative.parts[0] == "wallpapers-native":
        # The public archive must never pick up the private stillwater DLL
        # or settings from a full installer staging tree with the same ID.
        if public_only and relative.parts[1] == "stillwater":
            if (root / "wallpapers-native/stillwater/LICENSE.txt").exists():
                raise ValueError("The public stillwater directory contains a licensed replacement")
            return root / relative
        if wallpapers is not None:
            return wallpapers.joinpath(*relative.parts[1:])
    return root / relative


def release_files(root=ROOT, *, include_external=True, wallpapers=None):
    root = root.resolve()
    wallpapers = wallpapers.resolve(strict=True) if wallpapers is not None else None
    included = inventory(root, wallpapers=wallpapers if include_external else None)
    files = [Path(name) for name in included["files"]]
    for pack_id in included["wallpapers"]:
        directory = Path("wallpapers-native") / pack_id
        names = wallpaper_files(included, pack_id, release_asset(root, directory, wallpapers, public_only=not include_external),
                                include_generated=include_external)
        if "manifest.json" not in names:
            raise ValueError(f"{pack_id} is missing its manifest in release-assets.json")
        files.extend(directory / name for name in names)
    if len(set(files)) != len(files):
        raise ValueError("Duplicate paths in release-assets.json")
    if not include_external:
        files = set(files) - external_wallpaper_assets(root)
    for relative in files:
        # Setup overwrites staged files on reinstall. Never ship per-user
        # preferences or execution choices, even if the inventory lists them.
        if relative.parts and relative.parts[0].casefold() == "data":
            raise ValueError(f"Release assets cannot include user state: {relative}")
        source = release_asset(root, relative, wallpapers, public_only=not include_external)
        if relative.is_absolute() or ".." in relative.parts or source.resolve() != source:
            raise ValueError(f"Release assets must be local files without redirects: {relative}")
        if not source.is_file():
            raise FileNotFoundError(source)
    # Setup displays the same file that ships in the installer and source ZIP.
    # A UTF-8 BOM prevents Inno Setup from rendering Chinese as legacy ANSI.
    for name in LICENSE_DOCUMENTS:
        if name not in included["files"]:
            raise ValueError(f"Missing license document in release-assets.json: {name}")
        raw = (root / name).read_bytes()
        if name == "EULA.txt" and not raw.startswith(codecs.BOM_UTF8):
            raise ValueError("EULA.txt must be UTF-8 with BOM")
        if b"\0" in raw or not raw.decode("utf-8-sig").strip():
            raise ValueError(f"Empty or invalid license document: {name}")
    for pack_id in included["wallpapers"]:
        manifest = release_asset(root, Path("wallpapers-native", pack_id, "manifest.json"),
                                 wallpapers, public_only=not include_external)
        if json.loads(manifest.read_text(encoding="utf-8-sig"))["id"] != pack_id:
            raise ValueError(f"Wallpaper ID does not match the release inventory: {manifest}")
    return sorted(files)


def stage_assets(root, destination, *, wallpapers=None):
    files = release_files(root, wallpapers=wallpapers)
    destination.mkdir()
    for relative in files:
        target = destination / relative
        target.parent.mkdir(parents=True, exist_ok=True)
        shutil.copy2(release_asset(root, relative, wallpapers), target)


def digest(path):
    with path.open("rb") as stream:
        return hashlib.file_digest(stream, "sha256").hexdigest()



def verify_reviewed_wallpaper_release(root, library, native_receipt):
    """Verify whole source-compiled release records after copy and PE checks.

    The registry is owner-approved exact shipped content, independent of
    permissive historical installer migration fingerprints. Four audited
    Atlas records may reuse a device; other official records may run only
    in a fresh ordinary worker. Closed-source code is not source-audited.
    """
    registry = json.loads((root / "tools/official-wallpaper-trust.json").read_text(encoding="utf-8"))
    if registry.get("version") != 2 or native_receipt.get("errors") != []:
        raise ValueError("Official wallpaper registry or PE verification is invalid")
    editions = inventory(root)
    all_ids = set(editions["wallpapers"]) | set(editions["christmasPacks"]) | set(editions["bundlePacks"])
    records = registry.get("records", [])
    reusable = {record["id"] for record in records if record.get("route") == "builtinReusable"}
    if {record["id"] for record in records} != all_ids or reusable != {
        "afterimage", "carrier", "folio", "tidal-glass"
    } or not all(record.get("route") in {"builtinReusable", "officialOrdinary"} for record in records):
        raise ValueError("Official registry scope changed; review release authorization explicitly")
    included = inventory(root, wallpapers=library)
    included_ids = set(included["wallpapers"])
    actual_dirs = {folder.name for folder in library.iterdir() if folder.is_dir()}
    if actual_dirs != included_ids:
        raise ValueError("Official installer library edition differs")
    verified_rows = {row["id"]: row for row in native_receipt["verified"]}
    if set(verified_rows) != included_ids or len(verified_rows) != len(native_receipt["verified"]):
        raise ValueError("Official release PE verification does not match edition")
    for pack_id in sorted(included_ids):
        folder = library / pack_id
        if folder.resolve(strict=True) != folder:
            raise ValueError(f"Official release pack tree differs: {pack_id}")
        actual_files, actual_subdirs = {}, []
        for file in folder.rglob("*"):
            metadata = file.lstat()
            if (file.is_symlink() or getattr(metadata, "st_file_attributes", 0) & 0x400
                    or (not file.is_dir() and (not file.is_file() or metadata.st_nlink != 1))):
                raise ValueError(f"Official release asset is not reviewed: {pack_id}/{file.name}")
            name = file.relative_to(folder).as_posix()
            if file.is_dir():
                actual_subdirs.append(name)
            else:
                actual_files[name] = digest(file)
        exact = [
            record for record in records
            if record["id"] == pack_id and record["files"] == actual_files
            and sorted(record["directories"]) == sorted(actual_subdirs)
        ]
        if len(exact) != 1:
            raise ValueError(f"Official release tree or bytes not reviewed: {pack_id}")
        record = exact[0]
        row = verified_rows[pack_id]
        imports = set(record["imports"])
        if (row.get("abi") != record["abi"] or row.get("abi") != wallpaper_abi(included, pack_id)
                or row.get("renderer") != record["renderer"] or row.get("entry") != record["entry"]
                or row.get("assetsSha256") != record["files"]
                or row.get("binarySha256") != record["files"][record["entry"]]
                or set(row.get("imports", [])) != imports
                or {name for name in actual_files if name.casefold().endswith(".dll")} != {record["entry"]}
                or not imports or any(module not in {"d3d12.dll", "kernel32.dll", "ole32.dll", "d3dcompiler_47.dll"}
                     and not re.fullmatch(r"api-ms-win-crt-[a-z0-9-]+\.dll", module) for module in imports)):
            raise ValueError(f"Official release PE provenance differs: {pack_id}")
    print(f"{len(included_ids)} exact official wallpaper release records verified")


def installer_name(version, *, qa=False, beta=False):
    edition = "-QA" if qa else ""
    label = "-beta" if beta else ""
    return f"Action75-Wallpaper{edition}-Setup-{version}{label}-x64.exe"


def build_installer(compiler, receipt, output_dir, *, root=ROOT, qa_id=None, wallpapers=None, beta=False):
    from release_build import validate_receipt

    compiler = compiler.resolve(strict=True)
    output_dir = output_dir.resolve()
    if qa_id is not None and not re.fullmatch(r"[a-f0-9]{32}", qa_id):
        raise ValueError("The QA installer ID must be a UUID in lowercase hex")
    build, binaries = validate_receipt(root, receipt, qa_id)
    app_version = build["version"]
    filename = installer_name(app_version, qa=qa_id is not None, beta=beta)
    output_dir.mkdir(parents=True, exist_ok=True)
    with tempfile.TemporaryDirectory(prefix=".action75-build-", dir=output_dir) as scratch:
        workspace = Path(scratch)
        payload = workspace / "payload"
        stage_assets(root, payload, wallpapers=wallpapers)
        subprocess.run([
            sys.executable, "-B", root / "tools/verify-native-wallpapers.py", "--builtins",
            "--library-dir", payload / "wallpapers-native", "--report", workspace / "native-pack-assets.json",
        ], check=True)
        verify_reviewed_wallpaper_release(root, payload / "wallpapers-native",
                                          json.loads((workspace / "native-pack-assets.json").read_bytes()))
        for relative, source in binaries.items():
            target = payload / relative
            target.parent.mkdir(parents=True, exist_ok=True)
            shutil.copy2(source, target)
            if digest(target) != build["sha256"][relative.as_posix()]:
                raise ValueError(f"Build output changed during staging: {source}")
        subprocess.run(
            [sys.executable, str(root / "tools/license-notices.py"), str(payload / "Licenses/Rust")],
            check=True,
        )
        pack_entries = workspace / "wallpaper-files.iss"
        write_pack_entries(root, pack_entries, wallpapers=payload / "wallpapers-native")
        definitions = [f"/DAppVersion={app_version}", f"/DPayloadDir={payload}",
                       f"/DPackEntries={pack_entries}"]
        if qa_id is not None:
            definitions.append(f"/DQaId={qa_id}")
        if beta:
            definitions.append("/DBetaBuild=1")
        subprocess.run(
            [str(compiler), "/Q", f"/O{workspace}", *definitions, str(root / "tools/setup.iss")],
            check=True,
        )
        output = output_dir / filename
        (workspace / filename).replace(output)
    return output


def stock_check(record):
    """Compile a complete release record. Never accept a partial file match."""
    parents = set()
    checks = []
    for name, hashes in record.items():
        if not re.fullmatch(r"[A-Za-z0-9_][-A-Za-z0-9_.]*(/[A-Za-z0-9_][-A-Za-z0-9_.]*)*", name):
            raise ValueError(f"Invalid release file name: {name}")
        if not hashes or not all(re.fullmatch("[0-9a-f]{64}", h) for h in hashes):
            raise ValueError(f"Invalid release fingerprint: {name}")
        parents.update(Path(name).parents[:-1])
        file = name.replace("/", "\\")
        choices = [f"MatchesFile(Dir + '{file}', '{h}')" for h in hashes]
        checks.append("(" + " or ".join(choices) + ")")
    return "(" + " and\n      ".join([f"(Entries = {len(record) + len(parents)})", *checks]) + ")"


def write_pack_entries(root, path, *, wallpapers=None):
    lines = []
    guards = []
    stock = []
    assets = inventory(root, wallpapers=wallpapers)
    history = assets["bundleFingerprints"]
    known = set(assets["wallpapers"]) | set(assets["bundlePacks"]) | set(assets["christmasPacks"])
    if set(history) != known or not all(history.values()):
        raise ValueError("Every wallpaper needs a release fingerprint")
    # Inno appends same-AppId installations to the existing uninstall log.
    # A smaller edition must still shelter edits to every previously owned ID.
    for pack_id in sorted(known):
        if not re.fullmatch(r"[A-Za-z0-9_-]+", pack_id):
            raise ValueError(f"Invalid wallpaper ID: {pack_id}")
        records = list(history.get(pack_id, []))
        if pack_id in assets["wallpapers"]:
            directory = rf"wallpapers-native\{pack_id}"
            folder = (wallpapers or root / "wallpapers-native") / pack_id
            current = {name: [digest(folder / name)]
                       for name in wallpaper_files(assets, pack_id, folder)}
            # Public installers must not overwrite a licensed water pack.
            if "LICENSE.txt" not in current:
                records = [r for r in records if "LICENSE.txt" not in r]
            if not any(r.keys() == current.keys() and all(h[0] in r[n] for n, h in current.items())
                       for r in records):
                records.append(current)
            lines.append(
                rf'''Source: "{{#PayloadDir}}\{directory}\*"; DestDir: "{{app}}\{directory}"; '''
                rf'''Flags: ignoreversion recursesubdirs createallsubdirs; Check: CanInstallPack('{pack_id}')'''
            )
        match = " or\n    ".join(stock_check(record) for record in records)
        stock.append(f"  if Id = '{pack_id}' then begin\n    Result := {match};\n    exit;\n  end;")
        guards.append(f"  ProtectImportedPack('{pack_id}');")
    path.write_text("\n".join(lines) + "\n", encoding="ascii")
    Path(str(path) + ".stock.iss").write_text("\n".join(stock) + "\n", encoding="ascii")
    # Only compile trusted inventory IDs into the uninstall pass. The notice
    # in data/ can be dismissed or edited, and imports can occur after setup.
    Path(str(path) + ".protect.iss").write_text("\n".join(guards) + "\n", encoding="ascii")


def main():
    from release_build import build_release

    parser = argparse.ArgumentParser(description="Build an installer from one verified distribution build.")
    parser.add_argument("--compiler", type=Path, default=DEFAULT_COMPILER)
    parser.add_argument("--receipt", type=Path)
    parser.add_argument("--wallpapers", type=Path, help="Verified staging directory for all built-in packs.")
    parser.add_argument("--output-dir", type=Path, default=ROOT / "release")
    parser.add_argument("--qa-id")
    parser.add_argument("--beta", action="store_true", help="Label the installer without changing upgrade identity.")
    args = parser.parse_args()
    if args.receipt:
        path = build_installer(args.compiler, args.receipt, args.output_dir, qa_id=args.qa_id,
                               wallpapers=args.wallpapers, beta=args.beta)
    else:
        with tempfile.TemporaryDirectory(prefix="action75-release-") as scratch:
            receipt = build_release(Path(scratch) / "build")
            path = build_installer(args.compiler, receipt, args.output_dir, qa_id=args.qa_id,
                                   wallpapers=args.wallpapers, beta=args.beta)
    print(path)


if __name__ == "__main__":
    main()
