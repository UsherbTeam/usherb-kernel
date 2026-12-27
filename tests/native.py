# SPDX-License-Identifier: GPL-2.0-only
"""Boot pristine flat extents without a CD, network, Docker or a host broker."""
from contextlib import contextmanager
import os
from pathlib import Path
import sys
import tempfile
from boot import boot, ROOT, PROMPT

MACHINE = ROOT / "build/native"


@contextmanager
def session():
    args = ["-nic", "none"]
    for i, name in enumerate(("Usherb", "Packages", "Home", "Desktop")):
        path = MACHINE / (name + "-flat.vmdk")
        if name == "Home" and not path.exists():
            continue
        args += ["-drive", f"file={path},format=raw,if=ide,index={i},snapshot=on"]
    with boot(None, video="vmware", iso=None, network=args,
              memory=(MACHINE / "RAM").read_text() + "M") as vm:
        banner = vm.expect(timeout=70)
        if "Native desktop disk mounted." not in banner:
            raise AssertionError("Native application volume unavailable")
        yield vm


def versions():
    failed = []
    for name in ("kate", "dolphin", "konsole", "firefox"):
        print("Checking native", name, flush=True)
        try:
            with session() as vm:
                vm.process.stdin.write((name + " --version; echo rc=$?\n").encode())
                vm.process.stdin.flush()
                output = vm.expect(PROMPT, timeout=60)
                if "rc=0" not in output.splitlines() or name not in output.lower().split("\n",1)[1]:
                    failed.append(name)
        except (TimeoutError, RuntimeError) as error:
            print(repr(error), flush=True)
            failed.append(name)
    if failed:
        raise AssertionError("Guest executable tests failed: " + ", ".join(failed))


if __name__ == "__main__":
    with tempfile.TemporaryDirectory() as work:
        os.chdir(work)
        versions()
