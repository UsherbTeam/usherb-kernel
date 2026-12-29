# SPDX-License-Identifier: GPL-2.0-only
"""Collect the X server, clients and multiarch runtime from signed Ubuntu packages."""
import json
from pathlib import Path
import subprocess as sp

LIBS = """
libstdc++.so.6 libgcc_s.so.1 libatomic.so.1 libz.so.1 libX11.so.6 libXext.so.6
libXfixes.so.3 libXrandr.so.2 libXi.so.6 libXrender.so.1 libXss.so.1 libXcursor.so.1
libXtst.so.6 libXinerama.so.1 libXxf86vm.so.1 libxcb.so.1 libdbus-1.so.3
libGL.so.1 libEGL.so.1 libasound.so.2 libpulse.so.0 libfontconfig.so.1
libfreetype.so.6 libudev.so.1 libcurl.so.4 libvulkan.so.1 libSDL2-2.0.so.0
libICE.so.6 libSM.so.6 libX11-xcb.so.1 libxcb-res.so.0 libopenal.so.1
libgtk-x11-2.0.so.0 libGLX_mesa.so.0 libEGL_mesa.so.0
""".split()
WEB = """
libXft.so.2 libcap.so.2 libseccomp.so.2 libelf.so.1
libibus-1.0.so.5 libnss3.so libsmime3.so libnspr4.so libgtk-3.so.0 libgbm.so.1 libdrm.so.2 libcups.so.2
libXcomposite.so.1 libXdamage.so.1 libxkbcommon.so.0 libatspi.so.0 libatk-bridge-2.0.so.0
""".split()


def libraries(volume, arch, roots, ident):
    # Read DT_NEEDED directly. Never run foreign programs through the host's ldd.
    base = Path("/usr/lib") / arch
    paths = [base, base / "pulseaudio", base / "blas", base / "lapack"]
    dest = "/lib32/" if ident == 1 else "/lib/x86_64-linux-gnu/"
    pending, seen = list(roots), set()
    while pending:
        lib = pending.pop()
        if lib in seen:
            continue
        if not lib or "/" in lib:
            raise ValueError(f"Bad SONAME {lib!r}")
        seen.add(lib)
        target = next((p / lib for p in paths if (p / lib).is_file()), None)
        if target is None:
            raise FileNotFoundError(f"{arch} dependency {lib}")
        blob = volume.add(target, dest + lib)
        if blob[:4] != b"\x7fELF" or blob[4] != ident:
            raise ValueError(f"Wrong ELF class {lib}")
        if ident == 1:
            volume.add(target, "/lib/i386-linux-gnu/" + lib)
        deps = sp.check_output(["readelf", "-Wd", str(target)], text=True,
                               env={"LC_ALL": "C", "PATH": "/usr/bin:/bin"})
        pending.extend(line.split("[", 1)[1].split("]", 1)[0]
                       for line in deps.splitlines() if "(NEEDED)" in line)
    print("Native Linux shared libraries", arch, len(seen))


def add_lavapipe(volume, arch, ident):
    """Use only the software ICD supplied by each signed Ubuntu package."""
    abi = "amd64" if ident == 2 else "i386"
    package = "mesa-vulkan-drivers:" + abi
    files = set(sp.check_output(["dpkg-query", "-L", package], text=True).splitlines())
    driver = Path("/usr/lib") / arch / "libvulkan_lvp.so"
    if str(driver) not in files:
        raise FileNotFoundError(f"{package} has no {driver}")
    data = volume.add(driver)
    machine = 62 if ident == 2 else 3
    if (len(data) < 52 or data[:6] != b"\x7fELF" + bytes((ident, 1)) or
            int.from_bytes(data[18:20], "little") != machine):
        raise ValueError(f"{driver}: wrong Vulkan architecture")
    # Mesa ships either one SONAME-based manifest shared across both ABIs,
    # or a separate JSON naming the absolute library of each architecture.
    accepted = []
    for path in sorted(map(Path, files)):
        if path.parent != Path("/usr/share/vulkan/icd.d") or not path.match("lvp_icd*.json"):
            continue
        icd = json.loads(path.read_text(encoding="utf-8"))["ICD"]
        if icd["library_path"] not in (str(driver), driver.name):
            continue
        if str(icd.get("library_arch", 32 * ident)) != str(32 * ident):
            continue
        volume.add(path)
        accepted.append(path.name)
    if not accepted:
        raise ValueError(f"{package}: missing compatible lavapipe ICD manifest")
    print("Vulkan software ICD", abi, *accepted)
    return driver.name


def add_x11(volume):
    for name in ("Xvfb", "xkbcomp", "xclock", "glxinfo"):
        exe = Path("/usr/bin") / name
        volume.add(exe)
        volume.dependencies(exe)
    volume.tree("/usr/share/fonts/X11/misc")
    volume.tree("/usr/share/X11/locale")
    volume.add("/usr/share/X11/XErrorDB")
    volume.tree("/usr/share/X11/app-defaults", "XClock*")
    for name in ("xsession", "shift-lane"):
        exe = (Path("build") / name).resolve()
        volume.add(exe, "/usr/bin/" + name)
        volume.dependencies(exe)
    # X clients must be able to load GLVND's vendor libraries with dlopen.
    # This is explicitly the software renderer for the isolated X server.
    # The VMware FIFO path is a separate device with separate tests.
    volume.tree("/usr/share/glvnd/egl_vendor.d", "*mesa*.json")
    for arch, ident in (("x86_64-linux-gnu", 2), ("i386-linux-gnu", 1)):
        base = Path("/usr/lib") / arch
        driver = base / "dri/swrast_dri.so"
        data = volume.add(driver)
        if data[:4] != b"\x7fELF" or data[4] != ident:
            raise ValueError(f"{arch} Mesa driver has wrong ELF class")
        # Follow the DRI driver's own dependency tree using the right
        # multiarch directory. A 32-bit process cannot use the 64-bit DSO.
        dynamic = sp.check_output(["readelf", "-Wd", driver], text=True,
                                  env={"LC_ALL": "C", "PATH": "/usr/bin:/bin"})
        roots = LIBS + (WEB if ident == 2 else [])
        # This also places the correct SONAME in ld.so.cache and follows
        # the driver's own LLVM and XCB dependencies for the selected ABI.
        roots.append(add_lavapipe(volume, arch, ident))
        roots.extend(line.split("[", 1)[1].split("]", 1)[0]
                     for line in dynamic.splitlines() if "(NEEDED)" in line)
        for lib in ("libnm.so.0", "libpipewire-0.3.so.0"):
            if ident == 2 or (base / lib).is_file():
                roots.append(lib)
            else:
                print(f"::warning::{arch} runtime unavailable for {lib}")
        libraries(volume, arch, roots, ident)
