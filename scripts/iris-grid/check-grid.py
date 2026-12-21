"""Compare two grid-render runs offline. No macOS SDK or third-party modules required."""
import hashlib
import json
from pathlib import Path
import re
import sys


def require(cond, reason):
    if not cond:
        raise ValueError(reason)


def uint(b, start, length):
    require(len(b) >= start + length, "short ISO BMFF field")
    return int.from_bytes(b[start:start + length], "big")


def boxes(b):
    while b:
        n, kind, hdr = uint(b, 0, 4), bytes(b[4:8]), 8
        if n == 1:
            n, hdr = uint(b, 8, 8), 16
        elif n == 0:
            n = len(b)
        require(hdr <= n <= len(b), "invalid ISO BMFF size")
        yield kind, b[hdr:n]
        b = b[n:]


def getbox(b, kind):
    for k, child in boxes(b):
        if k == kind:
            return child
    raise ValueError("missing " + kind.decode())


def grid(b):
    # Require the primary item itself to be a grid referencing multiple tiles.
    meta = getbox(memoryview(b), b"meta")[4:]
    pitm = getbox(meta, b"pitm")
    require(pitm[0] in (0, 1), "unknown pitm")
    primary = uint(pitm, 4, 2 if pitm[0] == 0 else 4)
    info = getbox(meta, b"iinf")
    found = False
    for k, item in boxes(info[6 if info[0] == 0 else 8:]):
        if k != b"infe" or item[0] not in (2, 3):
            continue
        size = 2 if item[0] == 2 else 4
        if uint(item, 4, size) == primary and item[6+size:10+size] == b"grid":
            found = True
    require(found, "primary item is not a grid")
    refs = getbox(meta, b"iref")
    require(refs[0] in (0, 1), "unknown iref")
    size = 2 if refs[0] == 0 else 4
    for k, item in boxes(refs[4:]):
        if k == b"dimg" and uint(item, 0, size) == primary:
            count = uint(item, size, 2)
            require(count > 1 and len(item) == size+2+size*count, "invalid tile count")
            return count
    raise ValueError("no tile references")


def counters(lines):
    result = {}
    for section in ("avd", "vtpv", "video", "reject"):
        prefix = "iris33-" + section + ":"
        line = next((s.split(prefix, 1)[1] for s in lines.splitlines() if prefix in s), "")
        if section != "reject":
            require(line, "missing " + section)
        for key, value in re.findall(r"\b(\w+)=(-?(?:0x[\da-fA-F]+|\d+))\b", line):
            result[section + "." + key] = int(value, 0)
    return result


def check(before, after):
    fields = "avd.creates avd.in avd.delivered avd.invalid avd.err avd.unsupported vtpv.ioc_errors vtpv.in vtpv.out vtpv.err".split()
    if "reject.tiles" in before or "reject.tiles" in after:
        fields += "reject.tiles reject.target reject.output reject.reserve reject.gap reject.timeout".split()
    delta = {k: after[k]-before[k] for k in fields}
    for s in (before, after):
        require(s["video.phase"] == 2 and s["video.stage"] == 6 and
                not (s["video.fault"] or s["video.err"] or s["video.sys_err"]), "Iris fault or not ready")
    unsupported = delta["avd.unsupported"]
    require(unsupported >= 0 and unsupported == delta["avd.err"], ("unexpected errors", delta))
    for k in fields:
        if k not in ("avd.err", "avd.unsupported", "reject.tiles"):
            require(delta[k] == 0, (k, delta))
    require(0 <= delta.get("reject.tiles", 0) <= unsupported, ("invalid tile delta", delta))
    return delta


def main(image, reference, tablet):
    data = image.read_bytes()
    print("grid references", grid(data))
    sha = hashlib.sha256(data).hexdigest()
    confirmed = False
    for mode in ("full", "thumb"):
        ref, sample = [json.loads((p / (mode + ".json")).read_text()) for p in (reference, tablet)]
        require(ref["mode"] == sample["mode"] == mode and ref["input"] == sample["input"] == sha, "input mismatch")
        for key in ("index", "width", "height", "rgba"):
            require(ref[key] == sample[key], mode + " mismatch: " + key)
        require(re.fullmatch("[0-9a-f]{64}", sample["rgba"]), "invalid digest")
        d = check(*(counters((tablet / (mode + "." + stage)).read_text()) for stage in ("before", "after")))
        print(mode, "exact sRGB RGBA match", sample["render_ms"], "ms", json.dumps(d, sort_keys=True))
        if mode == "full":
            confirmed = d.get("reject.tiles", 0) > 0
    require(confirmed, "pixels match but explicit tile rejection not observed; inspect driver counts")


if __name__ == "__main__":
    if len(sys.argv) != 4:
        sys.exit("usage: python check-grid.py image.heic reference-dir tablet-dir")
    try:
        main(*map(Path, sys.argv[1:]))
    except (OSError, IndexError, KeyError, ValueError) as e:
        sys.exit(str(e))
