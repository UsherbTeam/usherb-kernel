# SPDX-License-Identifier: GPL-2.0-only
"""Boot pristine flat extents without a CD, network, Docker or a host broker."""
from contextlib import contextmanager
import os
from pathlib import Path
import sys
import select
import time
from qt import save_frame
from yde import key, READY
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


def application(name):
    with session() as vm:
        vm.process.stdin.write(b"yde\n")
        vm.process.stdin.flush()
        vm.expect(READY, timeout=40)
        time.sleep(.8)
        key(vm, "f3")
        for _ in range(("dolphin", "kate", "konsole", "firefox").index(name)):
            key(vm, "down")
        key(vm, "ret")
        log = bytearray()
        end = time.monotonic() + 70
        while time.monotonic() < end:
            if select.select([vm.process.stdout], [], [], .25)[0]:
                data = os.read(vm.process.stdout.fileno(), 4096)
                if not data:
                    raise RuntimeError("VM exited")
                log.extend(data)
                print(data.decode(errors="replace").strip(), flush=True)
                if b"Usherb QPA: first frame" in log or b"User fault" in log or b"native exit" in log:
                    break
        time.sleep(2)
        w, h, frame = vm.screenshot()
        save_frame(vm, "native-" + name)
        colors = len(set(frame[i:i+3] for i in range(0, len(frame), 45)))
        print(name, "frame size", w, h, "sample colors", colors)
        if b"Usherb QPA: first frame" not in log or (w, h) != (800, 600) or colors < 8:
            raise AssertionError(name + " failed to present its own window")
        key(vm, "f4", "alt")


def versions():
    failed = []
    try:
        with session() as vm:
            vm.run("ptytest", "PTY guest ABI passed", timeout=30)
    except (TimeoutError, RuntimeError, AssertionError) as error:
        print(repr(error), flush=True)
        failed.append("ptytest")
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
        if len(sys.argv) > 1:
            application(sys.argv[1])
        else:
            versions()
