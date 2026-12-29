# SPDX-License-Identifier: GPL-2.0-only
"""Disposable Linux reference for the bundled Win32 boards on private Xvfb."""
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

GDI = b"Wine GDI DIB PatBlt BitBlt GetPixel OK\r\nBeacon Lights Win32 three clicks OK\r\n"
CASES = {
    "direct": ("GDI direct", GDI),
    "drive": ("GDI drive", GDI),
    "model": ("GDI mock SVGA3D", None),
    "wgl": ("WGL", b"Wine WGL three frames OK\r\n"),
    "d3d9": ("D3D9", b"Wine D3D9 three frames OK\r\n"),
}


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


def model_submissions(log, triangles, count):
    calls = re.findall(rb"^Usherb Mesa model submit triangles=(\d+) fence=(\d+)$", log, re.M)
    expected = [(str(triangles).encode(), str(i + 1).encode()) for i in range(count)]
    return (len(log) <= 1 << 20 and calls == expected and
            log.count(b"Usherb Mesa model submit") == count and
            not any(bad in log.lower() for bad in (b"llvmpipe", b"softpipe", b"swrast",
                                                    b"mesa device submit", b"rejected")))


def private_model(root, build):
    """Accept only the disposable host model, never a guest GPU library."""
    if (build != build.resolve(strict=True) or build.name != "out" or
            build.parent.parent != ROOT / "build" or
            not re.fullmatch(r"\.mesa-svga\.[a-zA-Z0-9]{8}", build.parent.name) or
            build.parent.stat().st_uid != os.getuid() or build.parent.stat().st_mode & 0o077):
        raise ValueError("Expected the private Mesa host build")
    provider = root / "provider"
    provider.mkdir()
    gallium = "libgallium-usherb-26.0.0.so"
    glx = "libGLX_usherb_svga.so.0"
    for path, target in ((build / "src/glx" / (glx + ".0.0"), glx),
                         (build / "src/gallium/targets/dri" / gallium, gallium),
                         (build.parent / "mesa-svga-glx", "check")):
        if path != path.resolve(strict=True) or not path.is_file() or path.stat().st_size > 256 << 20:
            raise ValueError("Unexpected Mesa model object")
        data = path.read_bytes()
        if not data.startswith(b"\x7fELF\x02\x01") or data[18:20] != b">\x00":
            raise ValueError("Expected an x86-64 ELF object")
        if target == gallium and (b"Usherb Gallium SVGA (host ioctl model)" not in data or
                                  b"USHERB_MESA_TEST" not in data or b"/dev/usherb3d" in data):
            raise ValueError("Refusing to use a device driver on the host")
        with (provider / target).open("xb") as out:
            out.write(data)
        (provider / target).chmod(0o500)

    # Recheck the staged provider in its own server before launching any
    # PE. Only the GLX client receives the vendor variables.
    check = root / "check"
    check.mkdir()
    auth = check / ".Xauthority"
    auth.touch(mode=0o600, exist_ok=False)
    args = ["/usr/bin/xvfb-run", "-a", "-f", auth, "-s",
            "-screen 0 800x600x24 -noreset +extension GLX +extension RANDR +extension RENDER",
            "/usr/bin/env", "__GLX_VENDOR_LIBRARY_NAME=usherb_svga", "LD_LIBRARY_PATH=" + str(provider),
            "MESA_SHADER_CACHE_DISABLE=true", "mesa_glthread=false", "USHERB_MESA_TEST=valid",
            provider / "check", "--verify"]
    result = subprocess.run(args, cwd=check, stdin=subprocess.DEVNULL, stdout=subprocess.PIPE,
                            stderr=subprocess.STDOUT, timeout=40,
                            env=dict(HOME=str(check), LC_ALL="C", PATH="/usr/bin:/bin"))
    if (result.returncode or b"Private GLX host model two X11 swaps OK" not in result.stdout or
            not model_submissions(result.stdout, 1, 2)):
        raise ValueError("Private GLX preflight failed")
    print("Linux Wine private GLX preflight passed with two model fences", flush=True)


def prepare(root, graphics, *, only_wgl=False):
    boards = ("gdi.exe", "render.exe") if graphics else ("gdi.exe",)
    volume = Volume()
    valve_wine.add_runtime(volume, ROOT / "build/valve-wine")
    for path, data in volume.files.items():
        name = Path(path)
        # Exclude the entire experimental prefix, Steam helper and all
        # executable programs other than our own boards and their runtime.
        if (path not in ("/usr/bin/wineserver", "/usr/lib/wine/i386-unix/wine64") and
                not (name.parent == Path("/usr/lib/wine/x86_64-unix")
                     and (name.name == "wine" or name.suffix == ".so")) and
                not (name.parent == Path("/usr/lib/wine/x86_64-windows")
                     and (name.name in (*boards, "explorer.exe") or name.suffix.lower() in (".dll", ".drv"))) and
                not (name.parent == Path("/usr/share/wine/nls") and name.suffix == ".nls")):
            continue
        target = root / name.relative_to("/")
        target.parent.mkdir(parents=True, exist_ok=True)
        with target.open("xb") as stream:
            stream.write(data)
        target.chmod(0o500 if name.name in ("wine", "wine64", "wineserver") else 0o400)
    windows = root / "usr/lib/wine/x86_64-windows"
    required = [windows / name for name in (*boards, "winex11.drv", "explorer.exe")]
    required.append(windows.parent / "i386-unix/wine64")
    if graphics:
        required.append(windows / "opengl32.dll")
        if not only_wgl:
            required.extend(windows / name for name in ("d3d9.dll", "wined3d.dll"))
        required.append(windows.parent / "x86_64-unix/opengl32.so")
    if not all(path.is_file() for path in required):
        raise ValueError("Build the requested Wine graphics components first")
    subprocess.run(["/usr/bin/gcc", "-std=gnu11", "-O2", "-Wall", "-Wextra", "-Werror",
                    ROOT / "tests/wine_reference.c", "-o", root / "observe", "-lX11", "-lXtst", "-lGL"],
                   cwd=root, env={"PATH": "/usr/bin:/bin", "TMPDIR": str(root), "LC_ALL": "C"},
                   check=True, timeout=30)


def probe(root, mode):
    if mode == "svga":
        label, expected = "WGL private GLX", b"Wine WGL model GLSL three frames OK\r\n"
    else:
        label, expected = CASES[mode]
    graphics = mode in ("wgl", "d3d9", "svga")
    home = root / mode
    prefix = home / "pfx"
    (prefix / "drive_c/windows/system32").mkdir(parents=True)
    devices = prefix / "dosdevices"
    devices.mkdir()
    (devices / "c:").symlink_to("../drive_c")
    lib = root / "usr/lib/wine"
    windows = lib / "x86_64-windows"
    # win32u starts the Wine desktop process at this exact NT path.
    explorer = prefix / "drive_c/windows/system32/explorer.exe"
    with explorer.open("xb") as target:
        target.write((windows / explorer.name).read_bytes())
    if mode in ("drive", "model"):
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
    extensions = "-extension GLX"
    if graphics:
        env.update(PROTON_USE_WINED3D="1", WINE_D3D_CONFIG="renderer=gl,csmt=0x0")
        extensions = "+extension GLX +extension RENDER +extension RANDR +extension XFIXES"
    # No inherited DISPLAY, Xauthority, D-Bus address, Steam or CI environment.
    # xvfb-run defaults to -nolisten tcp. Give each case a fresh cookie.
    args = ["/usr/bin/xvfb-run", "-a", "-f", authority, "-s",
            f"-screen 0 800x600x24 -noreset +extension XTEST {extensions}", root / "observe", mode]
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
        raw = log.read((1 << 20) + 1)
        lines = raw.splitlines()
    # Report only fixed stages, numeric diagnostics and DLL basenames.
    for line in lines:
        if re.fullmatch(rb"Wine (?:class ready|window ready|painted first board|waiting for first paint|"
                        rb"window last error 0x[0-9a-f]{8}|X11 (?:root child count |sample |surface |board colors )"
                        rb"[A-Za-z0-9 =-]{1,80})", line):
            print(line.decode("ascii"))
        missing = re.search(rb":err:module:import_dll Library ([A-Za-z0-9_.-]{1,80}) ", line)
        if missing:
            print("Wine import failed", missing[1].decode("ascii"))
    if mode == "model":
        # The renderer consumes and validates the exact transcript after
        # the binary board protocol. No additional output file exists.
        print(f"Linux {label} observer={rc} server_stopped={stopped}", flush=True)
        return rc == 0 and stopped
    if mode == "svga":
        confirmed = model_submissions(raw, 3, 3)
        print(f"Linux Wine private GLX three model fences={confirmed}", flush=True)
        if not confirmed:
            for line in lines:
                if re.fullmatch(rb"Usherb Mesa [A-Za-z0-9 =-]{1,90}", line):
                    print(line.decode("ascii"))
            return False
    output = home / "probe.out"
    exact = (output.is_file() and not output.is_symlink() and
             output.stat().st_size == len(expected) and output.read_bytes() == expected)
    print(f"Linux {label} observer={rc} output_match={exact} server_stopped={stopped}", flush=True)
    return rc == 0 and exact and stopped


def main():
    svga = len(sys.argv) == 3 and sys.argv[1] == "--mesa-glx"
    jobs = ("valve-wine", "native") if svga else ("valve-wine",)
    if (os.geteuid() == 0 or os.getuid() != os.geteuid() or
            os.environ.get("GITHUB_ACTIONS") != "true" or os.environ.get("GITHUB_JOB") not in jobs):
        raise SystemExit("This reference is only for a disposable Wine CI runner")
    if not svga and sys.argv[1:] and sys.argv[1:] != ["--graphics"]:
        raise SystemExit("usage: wine_reference.py [--graphics | --mesa-glx OUT]")
    graphics = len(sys.argv) > 1
    os.umask(0o077)
    with tempfile.TemporaryDirectory(prefix="usherb-wine-reference-", dir="/tmp") as work:
        root = Path(work)
        prepare(root, graphics, only_wgl=svga)
        if svga:
            private_model(root, Path(sys.argv[2]))
            if not probe(root, "svga"):
                raise SystemExit("Linux Wine WGL private GLX model failed")
            print("Linux Wine WGL Mesa model GLSL, three swaps, clicks and exit 92 OK")
            return
        # No shared display, prefix or save files, even between test cases.
        modes = tuple(CASES) if graphics else ("direct", "drive", "model")
        results = {mode: probe(root, mode) for mode in modes}
    if results["direct"] and results["drive"]:
        print("Linux Wine GDI direct and drive G: three clicks and exit 89 OK")
    if results["model"]:
        print("Linux Wine G: mock SVGA3D, three DIBs, X11 clicks, renderer and exit 89 OK")
    if graphics and results["wgl"] and results["d3d9"]:
        print("Linux Wine WGL and D3D9 three frames, clicks and exits 90 and 91 OK")
    failed = [mode for mode, ok in results.items() if not ok]
    if failed:
        raise SystemExit("Linux Wine reference failed for " + ", ".join(failed))


if __name__ == "__main__":
    main()
