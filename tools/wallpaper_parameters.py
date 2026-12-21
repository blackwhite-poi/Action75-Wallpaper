"""Check Action75 manifest/settings pairs offline, without loading wallpaper code."""

import argparse
import json
import math
from pathlib import Path
import re
import stat
import sys

ROOT = Path(__file__).resolve().parents[1]
VERSIONS = ".action75-versions"
ROLES = ("enabled", "style", "brightness", "opacity", "glow", "hue", "saturation", "color")
PRESETS = ("original", "candy", "ocean", "sunset", "forest", "neon", "vintage", "ink", "custom")


def require(ok, message):
    if not ok:
        raise ValueError(message)


def identifier(value):
    return isinstance(value, str) and re.fullmatch(r"[a-zA-Z0-9_-]{1,64}", value)


def name(value, maximum=512):
    return (isinstance(value, str) and value.strip() and len(value.encode()) <= maximum
            and all(ch >= " " and ch != "\x7f" for ch in value))


def number(value):
    return type(value) in (float, int) and abs(value) <= 1_000_000


def same(a, b):
    # JSON booleans and numbers differ. Options may be entire documents.
    if type(a) is dict and type(b) is dict:
        return a.keys() == b.keys() and all(same(a[k], b[k]) for k in a)
    if type(a) is list and type(b) is list:
        return len(a) == len(b) and all(same(x, y) for x, y in zip(a, b))
    return (type(a) is type(b) or (number(a) and number(b))) and a == b


def unique_object(pairs):
    obj = {}
    for key, value in pairs:
        require(key not in obj, f"duplicate JSON key {key!r}")
        obj[key] = value
    return obj


def read_object(path, limit):
    with path.open("rb") as stream:
        data = stream.read(limit + 1)
    require(len(data) <= limit, f"{path.name} exceeds {limit} bytes")
    obj = json.loads(data.decode("utf-8-sig"), object_pairs_hook=unique_object)
    require(isinstance(obj, dict), "expected a JSON object")

    def visit(value, depth):
        require(depth <= 24, "JSON nesting exceeds 24 levels")
        if isinstance(value, (list, dict)):
            for child in value.values() if isinstance(value, dict) else value:
                visit(child, depth + 1)
        elif isinstance(value, float):
            require(math.isfinite(value), "non-finite JSON number")
        elif isinstance(value, str):
            value.encode()

    visit(obj, 0)
    return obj


def is_link(path):
    meta = path.lstat()
    return stat.S_ISLNK(meta.st_mode) or getattr(meta, "st_file_attributes", 0) & stat.FILE_ATTRIBUTE_REPARSE_POINT


def settings_path(folder, manifest):
    raw = manifest.get("settings")
    require(isinstance(raw, str), "settings must be a relative JSON path")
    parts = re.split(r"[\\/]", raw)
    require(all(part and not part.endswith((".", " ")) and ":" not in part
                and all(ch >= " " for ch in part) for part in parts), "invalid relative path")
    revision = manifest.get("_action75Revision")
    if "_action75Revision" in manifest:
        require(isinstance(revision, str) and re.fullmatch(r"v-[a-fA-F0-9]{40}", revision),
                "invalid _action75Revision")
    if parts[0].lower() == VERSIONS:
        require(revision and len(parts) > 2 and parts[1].lower() == revision.lower(),
                "settings points outside the selected revision")
    elif revision and manifest.get("kind") == "native":
        parts = [VERSIONS, revision, *parts]
    path = folder
    for part in parts:
        path /= part
        require(not is_link(path), "settings path contains a link or junction")
    require(path.suffix.lower() == ".json" and path.is_file()
            and path.resolve(strict=True).is_relative_to(folder.resolve(strict=True)),
            "settings must point to a JSON file inside the package")
    return path


def rgb(value):
    return (isinstance(value, list) and len(value) == 3
            and all(type(n) is int and 0 <= n <= 255 for n in value))


def palette(control, value):
    maximum = control.get("maxColors", 9)
    require(type(maximum) is int and 1 <= maximum <= 9, "maxColors must be 1..9")

    def colors(items):
        return isinstance(items, list) and 1 <= len(items) <= maximum and all(map(rgb, items))

    if "palettes" in control:
        palettes = control["palettes"]
        require(isinstance(palettes, list) and 1 <= len(palettes) <= 32, "invalid palettes")
        allowed = {"custom"}
        for p in palettes:
            require(isinstance(p, dict) and identifier(p.get("id")) and p["id"] not in allowed
                    and name(p.get("name"), 256) and colors(p.get("colors"))
                    and type(p.get("source", False)) is bool, "invalid or duplicate palette")
            allowed.add(p["id"])
    else:
        allowed = control.get("presets", list(PRESETS))
        require(isinstance(allowed, list) and 1 <= len(allowed) <= 9
                and all(p in PRESETS for p in allowed), "invalid palette presets")
    require(isinstance(value, dict) and set(value) == {"colors", "preset"}
            and isinstance(value["preset"], str) and value["preset"] in allowed
            and colors(value["colors"]), "invalid palette value")


def checklist(spec, base, value):
    require(isinstance(spec, dict) and isinstance(spec.get("path"), str)
            and spec["path"].startswith("/") and len(spec["path"].encode()) <= 128,
            "invalid checklist path")
    groups = spec.get("groups")
    require(isinstance(groups, list) and 1 <= len(groups) <= 16, "invalid checklist groups")
    ids, labels = set(), set()
    for group in groups:
        require(isinstance(group, dict) and name(group.get("label"), 128)
                and group["label"] not in labels and isinstance(group.get("items"), list)
                and group["items"], "invalid checklist group")
        labels.add(group["label"])
        for item in group["items"]:
            require(isinstance(item, dict) and name(item.get("label"), 128)
                    and type(item.get("value")) is int and 0 <= item["value"] <= 65535
                    and item["value"] not in ids and len(ids) < 128, "invalid checklist item")
            ids.add(item["value"])
    for token in spec["path"][1:].split("/"):
        key = token.replace("~1", "/").replace("~0", "~")
        if isinstance(base, list) and isinstance(value, list):
            require(key.isdecimal() and len(base) == len(value) and int(key) < len(base),
                    "invalid checklist array path")
            key = int(key)
            keys = range(len(base))
        else:
            require(isinstance(base, dict) and isinstance(value, dict) and key in base
                    and base.keys() == value.keys(), "invalid checklist object path")
            keys = base.keys()
        require(all(same(base[k], value[k]) for k in keys if k != key),
                "checklist changed fields outside its selection")
        base, value = base[key], value[key]
    for selected in (base, value):
        require(isinstance(selected, list) and all(type(n) is int and n in ids for n in selected)
                and len(selected) == len(set(selected)), "invalid checklist selection")


def validate_value(c, value, warn):
    kind = c.get("type")
    if kind == "slider":
        lo, hi, step = (c.get(k) for k in ("min", "max", "step"))
        require(all(map(number, (lo, hi, step))) and 0 < step <= hi - lo,
                "invalid slider min, max or step")
        require(number(value) and lo <= value <= hi, "slider value outside bounds")
        for label, end in (("value", value), ("max", hi)):
            ticks = (end - lo) / step
            require(math.isfinite(ticks), "slider step too small")
            if abs(ticks - round(ticks)) > 1e-7:
                warn(f"{label} {end} off step grid starting at {lo} with step {step}")
    elif kind == "toggle":
        require(type(value) is bool, "toggle must be boolean")
    elif kind == "select":
        options = c.get("options")
        require(isinstance(options, list) and 1 <= len(options) <= 64, "expected 1..64 options")
        values = []
        for option in options:
            require(isinstance(option, dict) and name(option.get("label")) and "value" in option,
                    "each option needs a label and value")
            require(not any(same(option["value"], other) for other in values), "duplicate option value")
            values.append(option["value"])
        if "checklist" in c:
            require(len(values) == 1, "checklist needs exactly one option")
            checklist(c["checklist"], values[0], value)
        else:
            require(any(same(value, other) for other in values), "value not in select options")
    elif kind == "color":
        require(rgb(value), "expected three integer RGB channels in 0..255")
    elif kind == "palette":
        palette(c, value)
    else:
        raise ValueError(f"unsupported control type {kind!r}")


def playback(group):
    rule = group.get("playback")
    require(isinstance(rule, dict), "missing playback object")
    items = {c["id"]: c for c in group["controls"] if isinstance(c, dict) and identifier(c.get("id"))}
    used = set()

    def take(key, kind):
        require(identifier(key) and key not in used and items.get(key, {}).get("type") == kind,
                f"missing or reused playback {kind} {key!r}")
        used.add(key)
        return items[key]

    take(rule.get("randomize"), "toggle")
    interval = take(rule.get("interval"), "slider")
    require(all(number(interval.get(k)) and interval[k] >= 1 and int(interval[k]) == interval[k]
                for k in ("min", "step", "max", "default")), "playback interval needs positive integers")
    options = take(rule.get("selection"), "select").get("options")
    require(isinstance(options, list), "missing playback options")
    variants = []
    for option in options:
        require(isinstance(option, dict) and number(option.get("value"))
                and option["value"] >= 0 and int(option["value"]) == option["value"],
                "invalid playback variant")
        if option["value"] == 0:
            require(option.get("toggleId") is None, "combination must not reference a toggle")
        else:
            take(option.get("toggleId"), "toggle")
            variants.append(option["value"])
    order = rule.get("order")
    require(variants and len(variants) == len(options) - 1 and isinstance(order, list)
            and all(map(number, order)) and sorted(order) == sorted(variants),
            "playback needs a combination and each variant exactly once in order")


class Audit:
    def __init__(self, path, require_english=False):
        self.report = dict(manifest=str(path), groups=0, controls=0, errors=[], warnings=[])
        self.require_english = require_english
        self.controls = {}
        self.background = set()

    def issue(self, where, message, warning=False):
        self.report["warnings" if warning else "errors"].append(f"{where}: {message}")

    def english(self, obj, where, *fields):
        for field in fields:
            key = field + "En"
            value = obj.get(key)
            if value is None or (isinstance(value, str) and not value.strip()):
                source = obj.get(field)
                if self.require_english and isinstance(source, str) and source.strip():
                    self.issue(where, f"missing {key}")
                continue
            limit = {"name": 256, "description": 4096}.get(field, 512)
            if not isinstance(value, str) or len(value.encode()) > limit or "\0" in value:
                self.issue(where, f"invalid {key}, expected text within {limit} UTF-8 bytes",
                           warning=not self.require_english)

    def control_english(self, control, where):
        # Option values and defaults may themselves contain arbitrary user JSON.
        # Only inspect the fields that actually supply visible captions.
        self.english(control, where, "label", "unit")

        def captions(parent, path, key, field="label"):
            items = parent.get(key)
            if isinstance(items, list):
                for i, item in enumerate(items):
                    if isinstance(item, dict):
                        self.english(item, f"{path}.{key}[{i}]", field)

        captions(control, where, "options")
        captions(control, where, "palettes", "name")
        spec = control.get("checklist")
        if isinstance(spec, dict) and isinstance(spec.get("groups"), list):
            for i, group in enumerate(spec["groups"]):
                if isinstance(group, dict):
                    path = f"{where}.checklist.groups[{i}]"
                    self.english(group, path, "label")
                    captions(group, path, "items")

    def check(self, manifest, schema):
        require(type(schema.get("version")) is int and schema["version"] == 1, "invalid settings version")
        groups = schema.get("groups")
        require(isinstance(groups, list) and len(groups) <= 16, "expected at most 16 groups")
        self.report["groups"] = len(groups)
        layered = schema.get("presentation") == "layered"
        if not layered:
            self.issue("presentation", "legacy layout or unknown presentation, expected layered", True)
        seen = set()
        for i, group in enumerate(groups):
            where = f"groups[{i}]"
            if not isinstance(group, dict) or not isinstance(group.get("controls"), list):
                self.issue(where, "expected a group with controls")
                continue
            gid = group.get("id")
            if not identifier(gid) or gid in seen:
                self.issue(where, f"invalid or duplicate group ID {gid!r}")
            else:
                seen.add(gid)
            if not name(group.get("label")):
                self.issue(where, "invalid group label")
            self.english(group, where, "label", "entity", "advancedLabel")
            for key in ("entity", "advancedLabel"):
                if key in group and not name(group[key]):
                    self.issue(where, f"invalid {key}", True)
            if not group["controls"]:
                self.issue(where, "empty group", True)
            if group.get("presentation") == "variant-playback":
                try:
                    playback(group)
                except ValueError as exc:
                    self.issue(where, exc)
            for j, c in enumerate(group["controls"]):
                self.report["controls"] += 1
                loc = f"{where}.controls[{j}]"
                if not isinstance(c, dict) or not identifier(c.get("id")) or c["id"] in self.controls:
                    self.issue(loc, "invalid or duplicate control ID")
                    continue
                key = c["id"]
                self.controls[key] = c
                self.control_english(c, key)
                if not name(c.get("label")):
                    self.issue(key, "invalid control label")
                if "unit" in c and not isinstance(c["unit"], str):
                    self.issue(key, "unit must be a string")
                if "advanced" in c and type(c["advanced"]) is not bool:
                    self.issue(key, "advanced must be boolean")
                if "surface" in c and c["surface"] not in ("foreground", "background"):
                    self.issue(key, "unknown surface")
                if "appearance" in c and c["appearance"] not in ROLES:
                    self.issue(key, "unknown appearance role", True)
                if c.get("surface") == "background" or group.get("entity") == "背景":
                    self.background.add(key)
                try:
                    require("default" in c, "missing default")
                    require("checklist" not in c or
                            (manifest.get("kind") == "native" and c.get("type") == "select"),
                            "checklist requires a native select")
                    validate_value(c, c["default"], lambda msg: self.issue(key, msg, True))
                except ValueError as exc:
                    self.issue(key, exc)
        light = self.controls.get("backgroundBrightness", {})
        reserved = (manifest.get("kind") == "native" and light.get("type") == "slider"
                    and light.get("surface") == "background" and light.get("appearance") == "brightness")
        require(self.report["controls"] <= 64 + int(reserved), "more than 64 controls plus native background brightness")
        if not self.controls:
            self.issue("groups", "no parameters exposed", True)
        self.conditions()
        if "orderedRange" in schema:
            self.ordered(schema["orderedRange"])
        if "desktopOpacityControl" in manifest:
            self.opacity(manifest)

    def conditions(self):
        edges = {}
        for key, c in self.controls.items():
            if "visibleWhen" not in c:
                continue
            rule = c["visibleWhen"]
            where = key + ".visibleWhen"
            if not isinstance(rule, dict) or not identifier(rule.get("id")) or rule["id"] not in self.controls:
                self.issue(where, "unknown control reference")
                continue
            edges[key] = rule["id"]
            try:
                require("equals" in rule, "missing equals")
                validate_value(self.controls[rule["id"]], rule["equals"], lambda msg: self.issue(where, msg, True))
            except ValueError as exc:
                self.issue(where, exc)
        done = set()
        for key in edges:
            chain = []
            while key in edges and key not in done:
                if key in chain:
                    self.issue("visibleWhen", "cycle " + " -> ".join(chain[chain.index(key):] + [key]))
                    break
                chain.append(key)
                key = edges[key]
            done.update(chain)

    def ordered(self, pair):
        if not (isinstance(pair, list) and len(pair) == 2 and pair[0] != pair[1]
                and all(identifier(k) and self.controls.get(k, {}).get("type") == "slider" for k in pair)):
            self.issue("orderedRange", "expected two distinct slider IDs")
            return
        low, high = (self.controls[k] for k in pair)
        if any(low.get(k) != high.get(k) for k in ("min", "max")):
            self.issue("orderedRange", "bounds differ")
        if any(low.get(k) != high.get(k) for k in ("step", "unit")):
            self.issue("orderedRange", "step or unit differs", True)
        if number(low.get("default")) and number(high.get("default")) and low["default"] > high["default"]:
            self.issue("orderedRange", "reversed defaults will be normalized", True)

    def opacity(self, manifest):
        key = manifest["desktopOpacityControl"]
        if manifest.get("kind") != "native" or not identifier(key) or key not in self.controls:
            self.issue("desktopOpacityControl", "expected a native slider ID")
            return
        control = self.controls[key]
        limit = 100 if manifest["abi"] == 2 else 1
        if (control.get("type") != "slider" or control.get("min") != 0
                or control.get("max") != limit or control.get("default") != limit):
            self.issue(key, f"desktopOpacityControl needs slider 0..{limit}, default {limit}")
        if control.get("unit", "") != ("%" if limit == 100 else ""):
            self.issue(key, "opacity unit should be % for ABI 2 and omitted for ABI 1", True)
        if control.get("appearance") != "opacity" or key not in self.background:
            self.issue(key, "desktop opacity should use the background opacity role", True)


def inspect_pack(path, *, project=False, require_english=False):
    audit = Audit(path, require_english)
    field = "manifest"
    try:
        require(not is_link(path), "linked manifest")
        manifest = read_object(path, 1024 * 1024)
        require(type(manifest.get("version")) is int and manifest["version"] == 1, "invalid manifest version")
        require(identifier(manifest.get("id")) and name(manifest.get("name"), 256), "invalid pack ID or name")
        audit.english(manifest, field, "name", "description")
        native = manifest.get("kind") == "native"
        abi = manifest.get("abi")
        audit.report.update(id=manifest["id"], abi=abi)
        if native:
            require(type(abi) is int and ((abi == 1 and manifest.get("renderer", "d3d11") == "d3d11")
                    or (abi == 2 and manifest.get("renderer") == "d3d12")), "invalid ABI/renderer pair")
        if "settings" not in manifest:
            audit.issue(field, "no settings declared", not (native or "desktopOpacityControl" in manifest))
            return audit.report
        field = "settings"
        folder = path.parent
        # The particles project installs metadata/<folder> over assets/<folder>.
        if project and folder.is_relative_to(ROOT / "examples") and folder.parent.name == "metadata":
            assets = folder.parent.parent / "assets" / folder.name
            if assets.is_dir():
                folder = assets
        file = settings_path(folder, manifest)
        audit.report["settings"] = str(file)
        audit.check(manifest, read_object(file, 32 * 1024))
    except (ValueError, OSError, RecursionError, OverflowError) as exc:
        audit.issue(field, exc)
    return audit.report


def discover(folder):
    if folder.is_file():
        require(folder.name.lower() == "manifest.json", "expected a directory or manifest.json")
        yield folder
        return
    require(folder.is_dir(), f"missing folder {folder}")
    if (folder / "manifest.json").is_file():
        yield folder / "manifest.json"
        return
    for child in sorted(folder.iterdir()):
        if child.name.lower() in (VERSIONS, ".action75-import", ".git") or is_link(child):
            continue
        if child.is_dir():
            yield from discover(child)


def run(folders, project=False, *, require_english=False):
    packs, errors, visited = [], [], set()

    def add(path, expected=None):
        key = path.absolute()
        if key in visited:
            return
        visited.add(key)
        row = inspect_pack(path, project=project, require_english=require_english)
        if expected and row.get("id") != expected:
            row["errors"].append(f"manifest: expected release inventory ID {expected}")
        packs.append(row)

    if project:
        inventory = read_object(ROOT / "tools/release-assets.json", 1024 * 1024)
        for key in sorted(inventory["wallpapers"]):
            require(identifier(key), "invalid inventory ID")
            add(ROOT / "wallpapers-native" / key / "manifest.json", key)
        folders = [ROOT / "examples/native-wallpapers", ROOT / "examples/author-wallpapers",
                   ROOT / "docs/wallpaper-import-evidence", *folders]
    for folder in folders:
        try:
            found = list(discover(folder))
            require(found, f"no manifest.json in {folder}")
            for path in found:
                add(path)
        except (ValueError, OSError, RecursionError) as exc:
            errors.append(str(exc))
    summary = dict(packs=len(packs), controls=sum(p["controls"] for p in packs),
                   errors=len(errors) + sum(len(p["errors"]) for p in packs),
                   warnings=sum(len(p["warnings"]) for p in packs))
    return dict(summary=summary, errors=errors, packs=packs)


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("folders", nargs="*", type=Path, help="pack, library or manifest.json")
    parser.add_argument("--project", action="store_true", help="check release inventory and repository examples")
    parser.add_argument("--require-english", action="store_true",
                        help="require English captions alongside display text in new packs")
    parser.add_argument("--report", type=Path, help="output JSON file")
    args = parser.parse_args()
    if not args.project and not args.folders:
        parser.error("provide --project or at least one directory")
    try:
        result = run(args.folders, args.project, require_english=args.require_english)
        if args.report:
            args.report.parent.mkdir(parents=True, exist_ok=True)
            args.report.write_text(json.dumps(result, ensure_ascii=False, indent=2) + "\n", encoding="utf-8")
    except (OSError, ValueError, KeyError, TypeError) as exc:
        parser.error(str(exc))
    for message in result["errors"]:
        print("ERROR", message)
    for row in result["packs"]:
        for level in ("errors", "warnings"):
            for message in row[level]:
                print(level[:-1].upper(), row["manifest"], message)
    print("{packs} manifests, {controls} controls, {errors} errors, {warnings} warnings".format(**result["summary"]))
    return int(bool(result["summary"]["errors"]))


if __name__ == "__main__":
    sys.stdout.reconfigure(errors="backslashreplace")
    sys.exit(main())
