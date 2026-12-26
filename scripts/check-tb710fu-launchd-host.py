#!/usr/bin/env python3
"""Compile the production launchd policy against an in-memory syscall model."""
import os
from pathlib import Path
import subprocess
import tempfile

root = Path(__file__).resolve().parents[1]
source = (root / "package/BootWatchdogPolicy.c").read_text(encoding="utf-8")
head = source.index("static const char policy_head[]")
tail = source.index("static void\nclean_stale_network_interfaces", head)
start = source.index("static int\nappend_job(")
stop = source.index("extern task_t proc_task(", start)

with tempfile.TemporaryDirectory(prefix="tb710fu-policy-") as scratch:
    output = Path(scratch) / "test"
    (Path(scratch) / "launchd-under-test.inc").write_text(
        source[head:tail] + source[start:stop], encoding="utf-8")
    subprocess.run([os.getenv("CC", "clang"), "-Wall", "-Wextra", "-Werror", "-std=c11",
                    "-fsanitize=address,undefined", "-fno-sanitize-recover=all", "-I", scratch,
                    str(root / "tests/tb710fu_launchd_policy.c"), "-o", str(output)], check=True)
    subprocess.run([str(output)], check=True)
