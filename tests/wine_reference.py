# SPDX-License-Identifier: GPL-2.0-only
"""Disposable Linux reference for Usherb's two minimal GDI launch layouts."""
import os
from pathlib import Path
import re
import signal
import subprocess
import sys
import tempfile

ROOT = Path(__file__).resolve().parents[1]
sys.path.insert(0, str(ROOT / "host"))
import valve_wine
sys.path.pop(0)

RESULT = b"Wine GDI DIB PatBlt BitBlt GetPixel OK\r\nBeacon Lights Win32 three clicks OK\r\n"


class Volume:
    """Let the guest packager verify the exact build and generate DLL aliases."""

    def __init__(self):
        self.files = {}

    def add(self, source, target):
        if source.is_symlink() or not source.is_file():
            raise ValueError("Unexpected Wine build output")
        self.files[target] = source.read_bytes()
        return self.files[target]

    def dependencies(self, binary):
        pass  # The host provides its own ELF dependencies.


def prepare(root):
    volume = Volume()
    valve_wine.add_runtime(volume, ROOT / "build/valve-wine")
    for path, data in volume.files.items():
        name = Path(path)
        # Exclude the entire experimental prefix, Steam helper and all
        # executable programs other than our own board and its runtime.
        if (path != "/usr/bin/wineserver" and
                not (name.parent == Path("/usr/lib/wine/x86_64-unix")
                     and (name.name == "wine" or name.suffix == ".so")) and
                not (name.parent == Path("/usr/lib/wine/x86_64-windows")
                     and (name.name == "gdi.exe" or name.suffix.lower() in (".dll", ".drv"))) and
                not (name.parent == Path("/usr/share/wine/nls") and name.suffix == ".nls")):
            continue
        target = root / name.relative_to("/")
        target.parent.mkdir(parents=True, exist_ok=True)
        with target.open("xb") as stream:
            stream.write(data)
        target.chmod(0o500 if name.name in ("wine", "wineserver") else 0o400)
    if not (root / "usr/lib/wine/x86_64-windows/gdi.exe").is_file():
        raise ValueError("Build the GDI components first")
    subprocess.run(["/usr/bin/gcc", "-std=gnu11", "-O2", "-Wall", "-Wextra", "-Werror",
                    ROOT / "tests/wine_reference.c", "-o", root / "observe", "-lX11", "-lXtst"],
                   cwd=root, env={"PATH": "/usr/bin:/bin", "TMPDIR": str(root), "LC_ALL": "C"},
                   check=True, timeout=30)


def probe(root, mode):
    home = root / mode
    prefix = home / "pfx"
    (prefix / "drive_c/windows/system32").mkdir(parents=True)
    devices = prefix / "dosdevices"
    devices.mkdir()
    (devices / "c:").symlink_to("../drive_c")
    lib = root / "usr/lib/wine"
    windows = lib / "x86_64-windows"
    if mode == "drive":
        game = home / "game"
        game.mkdir()
        (game / "game.exe").write_bytes((windows / "gdi.exe").read_bytes())
        (devices / "g:").symlink_to(game)
    authority = home / ".Xauthority"
    authority.touch(mode=0o600, exist_ok=False)
    tmp = home / "tmp"
    tmp.mkdir()
    server = root / "usr/bin/wineserver"
    env = dict(PATH="/usr/bin:/bin", HOME=str(home), TMPDIR=str(tmp), XDG_RUNTIME_DIR=str(tmp),
               LC_ALL="C.UTF-8", WINEPREFIX=str(prefix), WINEBOOTSTRAPMODE="1",
               WINESERVER=str(server), WINEDLLPATH=str(lib),
               WINEPATH=r"\\?\unix" + str(windows).replace("/", "\\"),
               LD_LIBRARY_PATH=str(lib / "x86_64-unix"), WINEDEBUG="-all,err+module",
               XMODIFIERS="@im=local", LIBGL_ALWAYS_SOFTWARE="1", GALLIUM_DRIVER="llvmpipe",
               LP_NUM_THREADS="1", MESA_SHADER_CACHE_DISABLE="true")
    # No inherited DISPLAY, Xauthority, D-Bus address, Steam or CI environment.
    # xvfb-run defaults to -nolisten tcp. Give each case a fresh cookie.
    args = ["/usr/bin/xvfb-run", "-a", "-f", authority, "-s",
            "-screen 0 800x600x24 -noreset -extension GLX", root / "observe", mode]
    with tempfile.TemporaryFile(dir=tmp) as log:
        proc = subprocess.Popen(args, cwd=home, env=env, stdin=subprocess.DEVNULL,
                                stderr=log, start_new_session=True)
        try:
            rc = proc.wait(timeout=65)
        except subprocess.TimeoutExpired:
            os.killpg(proc.pid, signal.SIGKILL)
            rc = proc.wait()
        try:
            stopped = subprocess.run([server, "-w"], env=env, cwd=home, stdin=subprocess.DEVNULL,
                                     stdout=subprocess.DEVNULL, stderr=log, timeout=15).returncode == 0
        except subprocess.TimeoutExpired:
            stopped = False
            subprocess.run([server, "-k"], env=env, cwd=home, stdin=subprocess.DEVNULL,
                           stdout=subprocess.DEVNULL, stderr=log, timeout=10)
        log.seek(0)
        lines = log.read(1 << 20).splitlines()
    # Report only fixed stages, numeric diagnostics and DLL basenames.
    for line in lines:
        if re.fullmatch(rb"Wine (?:class ready|window ready|painted first board|waiting for first paint|"
                        rb"window last error 0x[0-9a-f]{8}|X11 (?:root child count |sample |surface |board colors )"
                        rb"[A-Za-z0-9 =-]{1,80})", line):
            print(line.decode("ascii"))
        missing = re.search(rb":err:module:import_dll Library ([A-Za-z0-9_.-]{1,80}) ", line)
        if missing:
            print("Wine import failed", missing[1].decode("ascii"))
    output = home / "gdi.out"
    exact = output.is_file() and output.stat().st_size == len(RESULT) and output.read_bytes() == RESULT
    print(f"Linux GDI {mode} observer={rc} output_match={exact} server_stopped={stopped}", flush=True)
    return rc == 0 and exact and stopped


def main():
    if (os.geteuid() == 0 or os.getuid() != os.geteuid() or
            os.environ.get("GITHUB_ACTIONS") != "true" or os.environ.get("GITHUB_JOB") != "valve-wine"):
        raise SystemExit("This reference is only for the disposable valve-wine runner")
    os.umask(0o077)
    with tempfile.TemporaryDirectory(prefix="usherb-wine-reference-", dir="/tmp") as work:
        root = Path(work)
        prepare(root)
        # Collect both results even if the packaged or G: layout fails.
        results = [probe(root, mode) for mode in ("direct", "drive")]
    if not all(results):
        raise SystemExit("Linux Wine GDI reference incomplete")
    print("Linux Wine GDI direct and drive G: three clicks and exit 89 OK")


if __name__ == "__main__":
    main()
