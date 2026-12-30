#!/usr/bin/env python3
"""Unified host-side unit test runner for TB710FU (C/C++ + Python + L1 series check).

Compiles and runs portable host-side C/C++ unit tests (excluding live-log/ramoops
probe tests and macOS-only IOKit/ObjC benchmarks), executes Python unittest suites
under tests/ and tools/, runs static L1 series and boot-args checks, and emits an
optional JUnit XML report for CI.
"""
from __future__ import annotations

import argparse
import os
import shutil
import subprocess
import sys
import tempfile
import time
import xml.etree.ElementTree as ET
from dataclasses import dataclass
from pathlib import Path

ROOT = Path(__file__).resolve().parents[1]

# Portable host C/C++ tests: (name, lang, sources, include_dirs, extra_flags)
HOST_C_CPP_TESTS: list[tuple[str, str, list[str], list[str], list[str]]] = [
    (
        "tb710fu_camera_uvc",
        "c++",
        ["tests/tb710fu_camera_uvc.cpp"],
        [],
        ["-std=c++17", "-Wall", "-Wextra", "-Werror"],
    ),
    (
        "tb710fu_iris_picture",
        "c++",
        ["scripts/tests/tb710fu_iris_picture_test.cpp"],
        ["package/Tb710fuIris/qcom-iris/kernel"],
        ["-std=c++17", "-Wall", "-Wextra", "-Werror"],
    ),
    (
        "tb710fu_vt_rtvc",
        "c++",
        ["tests/tb710fu_vt_rtvc.cpp"],
        ["package/Tb710fuIris/qcom-iris/kernel"],
        ["-std=c++17", "-Wall", "-Wextra", "-Werror"],
    ),
    (
        "tb710fu_vt_annexb",
        "c++",
        ["tests/tb710fu_vt_annexb.cpp"],
        ["package/Tb710fuIris/qcom-iris/kernel"],
        ["-std=c++17", "-Wall", "-Wextra", "-Werror"],
    ),
    (
        "tb710fu_power_policy",
        "c++",
        ["tests/tb710fu-power-policy.cpp"],
        [],
        ["-std=c++17"],
    ),
    (
        "tb710fu_submit_window",
        "c++",
        ["tests/tb710fu-submit-window.cpp"],
        [],
        ["-std=c++17"],
    ),
    (
        "tb710fu_touch_pacing",
        "c++",
        ["tests/tb710fu-touch-pacing.cpp"],
        [],
        ["-std=c++17"],
    ),
    (
        "tb710fu_pen_sleep",
        "c++",
        ["tests/tb710fu_pen_sleep.cpp"],
        [],
        ["-std=c++17", "-Wall", "-Wextra", "-Werror"],
    ),
    (
        "tb710fu_standby",
        "c++",
        ["tests/tb710fu_standby_test.cpp"],
        [],
        ["-std=c++17"],
    ),
    (
        "tb710fu_ucsi",
        "c++",
        ["tests/tb710fu_ucsi_test.cpp"],
        [],
        ["-std=c++17", "-Wall", "-Wextra", "-Werror"],
    ),
    (
        "tb710fu_bt_shim",
        "c++",
        ["tests/tb710fu_bt_shim.cpp"],
        ["package/Tb710fuBluetooth"],
        ["-std=c++17", "-idirafter", "tests/stubs"],
    ),
    (
        "tb710fu_input_keyboard",
        "c++",
        ["tests/tb710fu_input_keyboard.cpp"],
        ["package/Tb710fuInput"],
        ["-std=c++17", "-Wall", "-Wextra", "-Werror"],
    ),
    (
        "tb710fu_torch",
        "c++",
        ["package/Tb710fuInput/host/Tb710fuTorchTests.cpp"],
        ["package/Tb710fuInput"],
        ["-std=c++17", "-Wall", "-Wextra", "-Werror"],
    ),
    (
        "tb710fu_pen_dock",
        "c++",
        ["tests/tb710fu_pen_dock.cpp"],
        ["package/Tb710fuInput"],
        ["-std=c++17", "-Wall", "-Wextra", "-Werror"],
    ),
    (
        "tb710fu_touch_routing",
        "c++",
        ["package/Tb710fuInput/host/Tb710fuTouchRoutingTests.cpp"],
        ["package/Tb710fuInput"],
        ["-std=c++17", "-Wall", "-Wextra", "-Werror"],
    ),
    (
        "tb710fu_gesture",
        "c++",
        ["package/Tb710fuInput/host/Tb710fuGestureTests.cpp"],
        ["package/Tb710fuInput"],
        ["-std=c++17", "-Wall", "-Wextra", "-Werror"],
    ),
    (
        "tb710fu_virtual_keyboard",
        "c++",
        ["package/Tb710fuInput/host/Tb710fuVirtualKeyboardTests.cpp"],
        ["package/Tb710fuInput"],
        ["-std=c++17", "-Wall", "-Wextra", "-Werror"],
    ),
    (
        "tb710fu_opd_touch",
        "c++",
        ["tests/tb710fu_opd_touch.cpp"],
        ["tools/tb710fu-touch-suite/OPDTouchControl", "package/Tb710fuInput"],
        ["-std=c++17"],
    ),
    (
        "tb710fu_opd_login_rpc",
        "c++",
        ["tests/tb710fu_opd_login_rpc.cpp"],
        ["tools/tb710fu-touch-suite/OPDUnlock/Plugin", "tools/tb710fu-touch-suite/OPDUnlock"],
        ["-std=c++17", "-pthread"],
    ),
    (
        "usb_cdc_protocol",
        "c",
        [
            "tests/usb_cdc_protocol_test.c",
            "package/Tb710fuUsbCdc/CdcAcmProtocol.c",
            "package/Tb710fuUsbCdc/CdcLogRing.c",
            "package/Tb710fuUsbCdc/CdcTransportGuard.c",
        ],
        ["package/Tb710fuUsbCdc"],
        ["-std=c11", "-Wall", "-Wextra", "-Werror"],
    ),
    (
        "tb710fu_addon",
        "c",
        [
            "tests/tb710fu_addon_test.c",
            "package/Tb710fuA750/Tb710fuAddon.c",
        ],
        ["package/Tb710fuA750"],
        ["-std=c11", "-Wall", "-Wextra", "-Werror", "-DTB710FU_ADDON_HOST_TEST"],
    ),
    (
        "tb710fu_pen_prompts",
        "c",
        ["tests/tb710fu_pen_prompts.c", "package/Tb710fuInput/Tb710fuHid.c"],
        ["tools/tb710fu-field", "package/Tb710fuInput"],
        ["-std=c11", "-Wall", "-Wextra", "-Werror"],
    ),
    (
        "tb710fu_battmgr",
        "c",
        [
            "tests/tb710fu_battmgr_test.c",
            "package/Tb710fuPower/Tb710fuBattmgr.c",
        ],
        ["package/Tb710fuPower"],
        ["-std=c11", "-Wall", "-Wextra", "-Werror"],
    ),
    (
        "tb710fu_audio",
        "c",
        [
            "tests/tb710fu_audio_test.c",
            "package/Tb710fuAudio/Tb710fuAcf.c",
            "package/Tb710fuAudio/Tb710fuGeniI2c.c",
            "package/Tb710fuAudio/Tb710fuAw88461.c",
            "package/Tb710fuAudio/Tb710fuGpr.c",
            "package/Tb710fuAudio/Tb710fuAudioReach.c",
            "package/Tb710fuAudio/Tb710fuAudioGain.c",
            "package/Tb710fuAudio/Tb710fuAudioEngine.c",
        ],
        ["package/Tb710fuAudio"],
        ["-std=c11", "-Wall", "-Wextra", "-Werror"],
    ),
    (
        "tb710fu_bluetooth",
        "c",
        [
            "tests/tb710fu_bluetooth_test.c",
            "package/Tb710fuBluetooth/Tb710fuBluetoothGeni.c",
            "package/Tb710fuBluetooth/Tb710fuBluetoothClock.c",
            "package/Tb710fuBluetooth/Tb710fuBluetoothHci.c",
            "package/Tb710fuBluetooth/Tb710fuBluetoothQca.c",
            "package/Tb710fuBluetooth/Tb710fuBluetoothPower.c",
        ],
        ["package/Tb710fuBluetooth"],
        ["-std=c11", "-Wall", "-Wextra", "-Werror"],
    ),
]


@dataclass
class CaseResult:
    suite: str
    name: str
    passed: bool
    duration_s: float
    output: str


def find_compiler(lang: str) -> str | None:
    candidates = ("clang++", "g++", "c++") if lang == "c++" else ("clang", "gcc", "cc")
    for cand in candidates:
        path = shutil.which(cand)
        if path:
            return path
    return None


def run_cmd(cmd: list[str], cwd: Path = ROOT) -> tuple[int, str, float]:
    t0 = time.monotonic()
    proc = subprocess.run(
        cmd,
        cwd=str(cwd),
        text=True,
        stdout=subprocess.PIPE,
        stderr=subprocess.STDOUT,
        encoding="utf-8",
        errors="replace",
    )
    return proc.returncode, proc.stdout, time.monotonic() - t0


def run_c_cpp_suite(build_dir: Path) -> list[CaseResult]:
    results: list[CaseResult] = []
    for name, lang, sources, inc_dirs, extra_flags in HOST_C_CPP_TESTS:
        cc = find_compiler(lang)
        if not cc:
            results.append(CaseResult("host-c-cpp", name, False, 0.0, f"no {lang} compiler found in PATH"))
            continue
        binary = build_dir / name
        cmd = [cc, *extra_flags]
        for inc in inc_dirs:
            cmd.extend(["-I", str(ROOT / inc)])
        cmd.extend(str(ROOT / src) for src in sources)
        cmd.extend(["-o", str(binary)])

        rc, out, dt = run_cmd(cmd)
        if rc != 0:
            results.append(CaseResult("host-c-cpp", name, False, dt, f"COMPILE FAILED:\n{out}"))
            continue
        rc_run, out_run, dt_run = run_cmd([str(binary)])
        results.append(
            CaseResult(
                "host-c-cpp",
                name,
                rc_run == 0,
                dt + dt_run,
                out_run if rc_run == 0 else f"RUN FAILED (exit {rc_run}):\n{out_run}",
            )
        )
    return results


def run_python_and_static_suite() -> list[CaseResult]:
    results: list[CaseResult] = []
    py = sys.executable
    checks: list[tuple[str, str, list[str]]] = [
        ("python-unittest", "tests", [py, "-m", "unittest", "discover", "-s", "tests", "-p", "test_*.py", "-v"]),
        ("python-unittest", "tools", [py, "-m", "unittest", "discover", "-s", "tools", "-p", "test_*.py", "-v"]),
        ("host-c", "tb710fu_launchd_policy", [py, "scripts/check-tb710fu-launchd-host.py"]),
        ("host-c", "tb710fu_input", [py, "scripts/check-tb710fu-input-host.py"]),
        ("static-verify", "verify_kernel_l1_series", [py, "tools/verify/verify_kernel_l1.py", "--check-series"]),
        ("static-verify", "check_refs", [py, "tools/verify/check_refs.py"]),
        ("static-verify", "tb710fu_bootargs_check", [py, "tools/tb710fu_bootargs.py", "--check"]),
        ("static-verify", "tb710fu_bootargs_registry", [py, "tools/tb710fu_bootargs.py", "--check-registry"]),
    ]
    for suite, name, cmd in checks:
        rc, out, dt = run_cmd(cmd)
        results.append(CaseResult(suite, name, rc == 0, dt, out))
    return results


def write_junit(results: list[CaseResult], out_path: Path) -> None:
    out_path.parent.mkdir(parents=True, exist_ok=True)
    failures = sum(1 for r in results if not r.passed)
    total_time = sum(r.duration_s for r in results)
    ts = ET.Element(
        "testsuite",
        name="tb710fu-host-tests",
        tests=str(len(results)),
        failures=str(failures),
        time=f"{total_time:.3f}",
    )
    for r in results:
        tc = ET.SubElement(ts, "testcase", classname=r.suite, name=r.name, time=f"{r.duration_s:.3f}")
        if not r.passed:
            fail = ET.SubElement(tc, "failure", message=f"{r.name} failed")
            fail.text = r.output[-8000:]
    tree = ET.ElementTree(ts)
    ET.indent(tree, space="  ")
    tree.write(out_path, encoding="utf-8", xml_declaration=True)


def main(argv: list[str] | None = None) -> int:
    ap = argparse.ArgumentParser(description=__doc__)
    ap.add_argument("--python-only", action="store_true", help="Run Python unittest and static checks only (skip C/C++).")
    ap.add_argument("--junit-out", type=Path, default=None, help="Optional JUnit XML output path.")
    args = ap.parse_args(argv)

    results: list[CaseResult] = []
    if not args.python_only:
        with tempfile.TemporaryDirectory(prefix="tb710fu-host-tests-") as td:
            results.extend(run_c_cpp_suite(Path(td)))
    results.extend(run_python_and_static_suite())

    if args.junit_out is not None:
        write_junit(results, args.junit_out)

    passed = sum(1 for r in results if r.passed)
    failed = len(results) - passed
    for r in results:
        tag = "PASS" if r.passed else "FAIL"
        print(f"[{tag}] {r.suite}/{r.name} ({r.duration_s:.2f}s)")
        if not r.passed:
            print(r.output[-4000:], file=sys.stderr)

    print(f"\nSummary: {passed}/{len(results)} passed, {failed} failed")
    return 0 if failed == 0 else 1


if __name__ == "__main__":
    raise SystemExit(main())
