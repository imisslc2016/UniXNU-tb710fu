# SPDX-License-Identifier: BSD-2-Clause-Patent
"""Verify an isolated 6016x6016 full render against software pixels, offline."""
import argparse
import json
import math
from pathlib import Path
import re
from uuid import UUID


TILES = 6 * 6
# The driver reports the NV12 tiles before ImageIO crops the final RGBA image.
# Zero origins and exact byte counts describe the observed packed layout.
# These counters alone cannot establish how many distinct surfaces were used.
NV12 = TILES * 1024 * 1024 * 3 // 2
EXPECTED = {
    "grid.sessions": 1, "grid.delivered": TILES, "avd.creates": 1,
    "avd.in": TILES, "avd.delivered": TILES, "vtpv.pic": TILES,
    "copy.offset_tiles": 0, "copy.read_bytes": NV12,
    "copy.write_bytes": NV12, "copy.flush_bytes": NV12,
}
for section, fields in {
    "avd": "err map_fault submit_fault unsupported invalid",
    "reject": "tiles target output reserve gap timeout",
    "vtpv": "in out fail ioc_errors err",
}.items():
    EXPECTED.update({section + "." + field: 0 for field in fields.split()})

READY = {"video.phase": 2, "video.stage": 6, "video.fw_ok": 1,
         "video.err": 0, "video.sys_err": 0, "video.fault": 0}
TIMES = ("read_us", "map_us", "copy_us", "flush_us")
COUNTERS = set(EXPECTED) | {"grid.staged", "video.res"} | {"copy." + k for k in TIMES}


def snapshot(path):
    lines = path.read_text(encoding="utf-8").splitlines()
    counts = {}
    for section in ("video", "avd", "reject", "grid", "vtpv", "copy"):
        prefix = "iris33-" + section + ":"
        rows = [s.split(prefix, 1)[1] for s in lines if prefix in s]
        if len(rows) != 1:
            raise ValueError(f"{path.name}: expected one {prefix} line")
        # Ignore free-form firmware strings at the end of the vtpv record.
        for field, value in re.findall(r"\b(\w+)=([^\s()]+)", rows[0].split(' log="', 1)[0]):
            name = section + "." + field
            if name not in COUNTERS and name not in READY:
                continue
            if name in counts or not re.fullmatch(r"0[xX][0-9a-fA-F]+|[0-9]+", value):
                raise ValueError(f"{path.name}: invalid or duplicate {name}")
            counts[name] = int(value, 16 if value.lower().startswith("0x") else 10)
    for name, value in READY.items():
        if counts.get(name) != value:
            raise ValueError(f"{path.name}: expected {name}={value}")
    missing = COUNTERS.difference(counts)
    if missing:
        raise ValueError(f"{path.name}: missing {sorted(missing)}")
    return counts


def check(trial_dir: Path, ref: dict, uuid: str) -> dict:
    actual = (trial_dir / "uuid").read_text(encoding="utf-8").strip()
    if UUID(actual) != UUID(uuid):
        raise ValueError("kernel UUID mismatch")
    sample = json.loads((trial_dir / "full.json").read_text(encoding="utf-8"))
    if not isinstance(ref, dict) or not isinstance(sample, dict):
        raise ValueError("expected reference and sample objects")
    for item in (ref, sample):
        if item.get("mode") != "full" or any(type(item.get(k)) is not int
                                             for k in ("width", "height", "index")):
            raise ValueError("invalid full render metadata")
        if (item["width"], item["height"]) != (6016, 6016) or item["index"] < 0:
            raise ValueError("expected a 6016x6016 render and valid image index")
    for key in ("input", "rgba"):
        if not isinstance(ref.get(key), str) or not re.fullmatch("[a-f0-9]{64}", ref[key]):
            raise ValueError("invalid reference " + key)
    for key in ("input", "rgba", "index"):
        if sample.get(key) != ref[key]:
            raise ValueError("reference mismatch: " + key)
    ms = sample.get("render_ms")
    if type(ms) not in (float, int) or not 0 < ms < math.inf:
        raise ValueError("invalid render_ms")

    before, after = (snapshot(trial_dir / ("full." + s)) for s in ("before", "after"))
    delta = {k: after[k] - before[k] for k in sorted(COUNTERS)}
    for name, value in delta.items():
        if value < 0 or (name in EXPECTED and value != EXPECTED[name]):
            raise ValueError(f"unexpected {name} delta {value}")
    if delta["grid.staged"] > TILES:
        raise ValueError("invalid staging count")
    copy = {k[5:]: v for k, v in delta.items() if k.startswith("copy.")}
    return dict(layout="full_tiles_origin_zero", matches_reference=True,
                render_ms=ms, grid_delivered=delta["grid.delivered"],
                staged=delta["grid.staged"], resumes=delta["video.res"],
                copy=copy, copy_path_us=sum(copy[k] for k in TIMES), delta=delta)


if __name__ == "__main__":
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("trial", type=Path, help="directory with uuid, full.before, full.after and full.json")
    parser.add_argument("--reference", type=Path, required=True, help="software full render JSON")
    parser.add_argument("--uuid", required=True, help="expected kernel UUID")
    args = parser.parse_args()
    try:
        reference = json.loads(args.reference.read_text(encoding="utf-8"))
        if isinstance(reference, dict):
            reference = reference.get("software_reference", reference)
        print(json.dumps(check(args.trial, reference, args.uuid), sort_keys=True))
    except (OSError, ValueError) as exc:
        parser.error(str(exc))
