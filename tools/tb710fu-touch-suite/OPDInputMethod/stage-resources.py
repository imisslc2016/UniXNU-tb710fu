#!/usr/bin/env python3
"""Keep the input method independent of the builder's Homebrew installation."""
import argparse
import json
from pathlib import Path
import plistlib
import re
import shutil
import subprocess


def min_os(image):
    info = subprocess.check_output(["otool", "-l", str(image)], text=True)
    versions = re.findall(r"^\s*minos\s+(\d+(?:\.\d+){1,2})\s*$", info, re.MULTILINE)
    return max([(26, 0), *[tuple(map(int, v.split("."))) for v in versions]])


def bundled_minos(contents):
    binary = contents / "MacOS/OPDInputMethod"
    images = [binary, *sorted((contents / "Frameworks").rglob("*.dylib"))]
    for image in images:
        deps = subprocess.check_output(["otool", "-L", str(image)], text=True).splitlines()[1:]
        for line in deps:
            name = line.strip().split(" (compatibility version", 1)[0]
            if name.startswith(("/usr/lib/", "/System/Library/")):
                continue
            local = "@executable_path/../Frameworks/"
            if not name.startswith(local) or not (contents / "Frameworks" / name[len(local):]).is_file():
                raise SystemExit(f"Unresolved dependency in {image.name}: {name}")
    return max(map(min_os, images))


def dictionaries(node):
    if isinstance(node, list):
        for entry in node:
            yield from dictionaries(entry)
    elif isinstance(node, dict):
        if "file" in node:
            yield node["file"]
        for value in node.values():
            yield from dictionaries(value)


def stage(contents, opencc):
    shared = contents / "SharedSupport"
    directory = shared / "opencc"
    directory.mkdir(exist_ok=True)
    # OpenCC 1.4 validates a policy on grouped dictionaries. Only change
    # the staged copy and keep the original first-match search order.
    emoji = directory / "emoji.json"
    if emoji.is_file():
        config = json.loads(emoji.read_text(encoding="utf-8"))
        for item in config.get("conversion_chain", []):
            group = item.get("dict", {})
            if group.get("type") == "group":
                group.setdefault("match_policy", "short_circuit")
        emoji.write_text(json.dumps(config, ensure_ascii=False, indent=2) + "\n", encoding="utf-8")
    # librime's compiled-in /opt/homebrew/share/opencc is absent on a tablet.
    schema = (shared / "rime_ice.schema.yaml").read_text(encoding="utf-8")
    for name in sorted(set(re.findall(r"^\s*opencc_config:\s*([\w.-]+\.json)", schema, re.MULTILINE))):
        cfg = directory / name
        if not cfg.is_file():
            shutil.copy2(opencc / name, cfg)
        for table in set(dictionaries(json.loads(cfg.read_text(encoding="utf-8")))):
            if Path(table).name != table:
                raise SystemExit(f"Expected a local OpenCC table name in {cfg.name}")
            if not (directory / table).is_file():
                shutil.copy2(opencc / table, directory / table)
    plist = contents / "Info.plist"
    data = plistlib.loads(plist.read_bytes())
    version = ".".join(map(str, bundled_minos(contents)))
    data["LSMinimumSystemVersion"] = version
    plist.write_bytes(plistlib.dumps(data, sort_keys=False))
    print(f"Verified bundled input method dependencies, minimum macOS {version}")


if __name__ == "__main__":
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--minimum", type=Path)
    parser.add_argument("--contents", type=Path)
    parser.add_argument("--opencc", type=Path)
    args = parser.parse_args()
    if args.minimum:
        print(".".join(map(str, min_os(args.minimum))))
    elif args.contents and args.opencc:
        stage(args.contents, args.opencc)
    else:
        parser.error("provide --minimum or both --contents and --opencc")
