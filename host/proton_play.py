# SPDX-License-Identifier: GPL-2.0-only
"""Package the verified Valve launch components for approved GAME windows."""
import ast
import hashlib
from pathlib import Path
import re

ROOT = Path(__file__).resolve().parents[1]
RUNTIME = "/usr/lib/usherb/steam-pe64/runtime"
PROTON = "e78e12322b45bb31e95420a98d41e9aa13c2c07f"
WINE = "957ac7cfa4f533fe995b3cccdddf9646b25f16f0"
INF = "4a41978be3ac8cd6a7c55800e5c2c14261c0a33a727895a996fa69a70e4d7544"
VENDOR = {
    "proton": "35ba91bd4b541cd964c94c54fc6c11a856402a0646475c7bf60ffc222ad3e847",
    "filelock.py": "c50e07ad2bc2245c30037034f940581ad18b15d084b0702b33242fff7015ee34",
    "LICENSE": "216d230e098800b1e8f8814f20d4057f4a7a0b484a9132809f2c9a1eb921cac7",
    "LICENSE.proton": "eb61fb9ebaf41402d2d1a21fde9eae0c87e164daa20e388eac7c1a8099401a7a",
    "ORIGIN": "0cbdcbe9fe0e3fa28482b55141060c84c029fd4b38c040f9bcd67e22c4832c0a",
}
UNIX = "files/lib/wine/x86_64-unix/"
WINDOWS = "files/lib/wine/x86_64-windows/"
PROGRAMS = ("wineboot.exe", "rundll32.exe", "services.exe", "explorer.exe", "steam.exe")
LIBS = ("ntdll", "win32u", "winex11", "ws2_32", "dnsapi", "netapi32", "bcrypt", "crypt32", "secur32")
NLS = ("locale", "l_intl", "normnfc", "c_1252", "c_437", "c_20127", "sortdefault")
# The prefix profile closes these imports at the pinned Wine gitlink.
# Any change to that closure needs an explicit packaging update.
DLLS = frozenset("""
    advapi32 apisetschema bcrypt cabinet combase comctl32 comdlg32 coml2 crypt32
    cryptbase cryptsp dhcpcsvc dnsapi gdi32 imagehlp imm32 iphlpapi kernel32 kernelbase
    mpr msi mspatcha msvcrt netapi32 netutils newdev nsi ntdll odbccp32 ole32 oleaut32
    propsys rpcrt4 sechost secur32 setupapi shcore shell32 shlwapi sspicli sxs ucrtbase
    urlmon user32 userenv version win32u wininet wintrust ws2_32
""".split())


def digest(data):
    return hashlib.sha256(data).hexdigest()


def verified_sources(root):
    inventory = root / "SOURCE"
    if root.is_symlink() or inventory.is_symlink() or not inventory.is_file():
        raise ValueError("Invalid Wine inventory")
    lines = inventory.read_text(encoding="ascii").splitlines()
    for line in (f"Proton: https://github.com/ValveSoftware/Proton/tree/{PROTON}",
                 f"Wine: https://github.com/ValveSoftware/wine/tree/{WINE}",
                 f"Valve Proton steam_helper from commit {PROTON} (unmodified)."):
        if lines.count(line) != 1:
            raise ValueError("Missing or unexpected Valve revision")
    expected = {}
    for line in lines:
        match = re.fullmatch(r"([0-9a-f]{64})  ([a-z0-9_][a-z0-9_.-]*)", line)
        if match:
            checksum, name = match.groups()
            if name in expected:
                raise ValueError(f"Duplicate Wine source record for {name}")
            expected[name] = checksum
    if expected.get("wine.inf") != INF:
        raise ValueError("Expected the directory-only Wine configuration")
    dlls = {name[:-4] for name in expected if name.endswith(".dll")}
    if dlls not in (DLLS, DLLS | {"opengl32"}, DLLS | {"opengl32", "wined3d", "d3d9"}) or (
            ("opengl32" in dlls) != ("opengl32.so" in expected)):
        raise ValueError("Unexpected Wine DLL inventory")
    return expected


def add_runtime(volume, root):
    """Use a fresh build's prefix components. Never copy a probe or scan a stale directory."""
    expected = verified_sources(root)
    files = {}

    def add(name, dest):
        if name not in expected:
            raise ValueError(f"Missing Wine component {name}")
        path = root / name
        if path.is_symlink() or not path.is_file():
            raise ValueError(f"Invalid Wine build output {name}")
        data = path.read_bytes()
        if not data or digest(data) != expected[name]:
            raise ValueError(f"Changed Wine component {name}")
        if name.endswith((".dll", ".exe", ".drv")):
            pe = int.from_bytes(data[60:64], "little")
            if (data[:2] != b"MZ" or pe < 64 or data[pe:pe+6] != b"PE\0\0\x64\x86"
                    or data[pe+24:pe+26] != b"\x0b\x02"):
                raise ValueError(f"Expected AMD64 PE32+ for {name}")
        elif name.endswith(".so") or name in ("wine", "wineserver", "preloader"):
            if not data.startswith(b"\x7fELF\x02\x01") or data[18:20] != b">\x00":
                raise ValueError(f"Expected AMD64 ELF for {name}")
        files[dest] = data
        return data

    add("wineserver", "files/bin/wineserver")
    for name in ("wine", "wine-preloader"):
        data = add("preloader" if name.endswith("-preloader") else name, UNIX + name)
        files["files/lib/wine/i386-unix/" + name.replace("wine", "wine64")] = data
    for name in LIBS:
        add(name + ".so", UNIX + name + ".so")
    if "opengl32.dll" in expected:
        add("opengl32.so", UNIX + "opengl32.so")
    for name in NLS:
        add(name + ".nls", "files/share/wine/nls/" + name + ".nls")
    add("wine.inf", "files/share/wine/wine.inf")
    for name in (*PROGRAMS, "winex11.drv"):
        add(name, WINDOWS + name)

    # The prefix build has already closed static imports and forwarded
    # exports. Only the PE DLLs in that SHA-256 inventory are eligible.
    for name in sorted(name for name in expected if name.endswith(".dll")):
        data = add(name, WINDOWS + name)
        for alias in (name.upper(), name[:-4].upper() + ".dll"):
            files[WINDOWS + alias] = data

    vendor = ROOT / "vendor/valve-proton"
    for name, checksum in VENDOR.items():
        data = (vendor / name).read_bytes()
        if digest(data) != checksum:
            raise ValueError(f"Unexpected Valve {name}")
        files[name] = data
    for name in ("LICENSE", "COPYING.LIB", "AUTHORS"):
        files["files/share/doc/wine/" + name] = (root / name).read_bytes()

    module = ROOT / "examples/proton_play.py"
    files[module.name] = module.read_bytes()
    ast.parse(files[module.name], filename=str(module))
    if not all(files.values()):
        raise ValueError("Empty Valve runtime component")
    manifest = "".join(f"{digest(files[name])}  {name}\n" for name in sorted(files)).encode("ascii")
    files["manifest.sha256"] = manifest
    payload = {RUNTIME + "/" + name: data for name, data in files.items()}
    payload[RUNTIME + ".sha256"] = (f"{digest(manifest)}  manifest.sha256\n"
                                    f"{digest(files[module.name])}  proton_play.py\n").encode("ascii")
    if any(path.startswith(RUNTIME + "/") or path in (RUNTIME, RUNTIME + ".sha256") for path in volume.files):
        raise ValueError("Valve runtime destination is not empty")
    volume.files.update(payload)
