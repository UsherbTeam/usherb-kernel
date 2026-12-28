# SPDX-License-Identifier: GPL-2.0-only
"""Run independent Native probes, keeping each guest's logs and cwd separate."""
from concurrent.futures import ThreadPoolExecutor, as_completed
from pathlib import Path
import os
import shutil
import subprocess
import sys
import time

ROOT = Path(__file__).resolve().parents[1]
BUILD = ROOT / "build"


def run(name):
    env = None
    if name == "install":
        # Nested VM exits on each IDE transfer make a full CD install
        # and sector-by-sector readback much slower on these runners.
        env = dict(os.environ, USHERB_TEST_ACCEL="tcg")
        probe = ["tests/native_install.py"]
    elif name.startswith("steam64-"):
        probe = ["tests/steam64.py", name.removeprefix("steam64-")]
    else:
        probe = ["tests/native.py"] + ([] if name == "versions" else [name])
    path = BUILD / (name + ".log")
    start = time.monotonic()
    print(f"Starting {name}", flush=True)
    with path.open("wb") as out:
        status = subprocess.call([sys.executable, "-u", *probe], cwd=ROOT, env=env,
                                 stdout=out, stderr=subprocess.STDOUT)
    return status, time.monotonic() - start, path


def main(probes):
    if probes == ["steam64"]:
        from steam64 import VERSIONS
        probes = ["steam64-" + version for version in VERSIONS]
    if not probes or len(set(probes)) != len(probes) or any(
            not name.replace("-", "").isalnum() for name in probes):
        raise SystemExit("Pass unique Native probe names")
    # Independent processes are required: each probe uses chdir, trace.bin,
    # monitor.sock and sometimes multiple boots on its own writable disk.
    failed = []
    with ThreadPoolExecutor(max_workers=2) as pool:
        jobs = {pool.submit(run, name): name for name in probes}
        for job in as_completed(jobs):
            name = jobs[job]
            status, elapsed, path = job.result()
            print(f"::group::{name} ({elapsed:.1f}s, exit {status})", flush=True)
            with path.open("rb") as stream:
                shutil.copyfileobj(stream, sys.stdout.buffer)
            print("\n::endgroup::", flush=True)
            if status:
                failed.append(name)
                print(f"::error::Native probe {name} failed with status {status}", flush=True)
    if failed:
        raise SystemExit("Failed Native probes: " + ", ".join(sorted(failed)))


if __name__ == "__main__":
    main(sys.argv[1:])
