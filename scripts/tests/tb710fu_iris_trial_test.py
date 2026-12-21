# SPDX-License-Identifier: BSD-2-Clause-Patent
"""Offline trial verifier regression tests using synthetic Iris reports."""
import json
from pathlib import Path
import runpy
import tempfile
import unittest
from uuid import uuid4


check = runpy.run_path(str(Path(__file__).resolve().parents[1] / "iris-grid" / "check-trial.py"))["check"]
REF = dict(mode="full", input="a" * 64, index=0, width=6016, height=6016, rgba="b" * 64)


def report(n):
    # Use a nonzero baseline, including historical failures and a 64-bit total.
    count = 36 * n
    size = 5_000_000_000 + n * 56_623_104
    return f"""TB710FU iris33-video: phase=2 stage=6 fw_ok=1 err=0 fault=0 sys_err=0 res={n}
TB710FU iris33-avd: creates={n} in={count} delivered={count} err=8 map_fault=0 submit_fault=0 unsupported=8 invalid=0
TB710FU iris33-reject: tiles=4 target=0 output=0 reserve=0 gap=0 timeout=0
TB710FU iris33-grid: sessions={n} delivered={count} staged=0
TB710FU iris33-vtpv: in=0 out=0 err=0 media=(fail=0 pic={count} ioc_errors=0) log="err=9"
TB710FU iris33-copy: read_bytes={size} write_bytes={size} flush_bytes={size} offset_tiles=0 read_us={n} map_us={n*2} copy_us={n*7} flush_us={n}
"""


class TestTrial(unittest.TestCase):
    def setUp(self):
        tmp = tempfile.TemporaryDirectory()
        self.addCleanup(tmp.cleanup)
        self.folder = Path(tmp.name)
        self.uuid = str(uuid4())
        self.write("uuid", self.uuid.upper() + "\n")
        self.write("full.json", json.dumps(dict(REF, render_ms=120)))
        self.write("full.before", report(1))
        self.write("full.after", report(2))

    def write(self, name, text):
        (self.folder / name).write_text(text, encoding="utf-8")

    def test_full_tiles(self):
        result = check(self.folder, REF, self.uuid)
        self.assertEqual(result["layout"], "full_tiles_origin_zero")
        self.assertEqual(result["copy"]["write_bytes"], 56_623_104)
        self.assertEqual(result["copy_path_us"], 11)
        self.assertEqual(result["delta"]["avd.err"], 0)
        self.assertEqual(result["resumes"], 1)

    def test_faults_and_counter_mismatches(self):
        for old, new in (
            ("fault=0 ", "fault=0x10 "), ("sys_err=0", "sys_err=0x8"),
            ("offset_tiles=0", "offset_tiles=35"), ("sessions=2", "sessions=3"),
            ("write_bytes=5113246208", "write_bytes=5110911488"),  # cropped RGBA dimensions
            ("flush_bytes=5113246208", "flush_bytes=5113246209"),
            ("read_bytes=5113246208", "read_bytes=5113246207"),
            ("copy_us=14", "copy_us=6"), ("res=2", "res=0"), ("timeout=0", "timeout=1"),
            ("staged=0", "staged=37"), ("pic=72", "pic=71"), ("err=8", "err=9"),
            ("map_us=4", ""), ("map_us=4", "map_us=4 map_us=4"),
            ("map_us=4", "map_us=4.5"), ("delivered=72", "delivered=71"),
        ):
            with self.subTest(field=old, bad=new):
                self.assertIn(old, report(2))
                self.write("full.after", report(2).replace(old, new, 1))
                with self.assertRaises(ValueError):
                    check(self.folder, REF, self.uuid)

    def test_reject_ambiguous_snapshot_and_wrong_uuid(self):
        with self.assertRaises(ValueError):
            check(self.folder, REF, str(uuid4()))
        self.write("full.before", report(1) * 2)
        with self.assertRaises(ValueError):
            check(self.folder, REF, self.uuid)

    def test_reference_and_timing(self):
        for key, bad in (("rgba", "c" * 64), ("input", "c" * 64), ("width", 6144),
                         ("mode", "thumb"), ("index", False), ("render_ms", True),
                         ("render_ms", 0), ("render_ms", float("nan")), ("render_ms", float("inf"))):
            with self.subTest(field=key, bad=bad):
                sample = dict(REF, render_ms=120)
                sample[key] = bad
                self.write("full.json", json.dumps(sample))
                with self.assertRaises(ValueError):
                    check(self.folder, REF, self.uuid)


if __name__ == "__main__":
    unittest.main()
