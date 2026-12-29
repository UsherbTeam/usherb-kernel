# SPDX-License-Identifier: GPL-2.0-only
"""Package the selected binaries built from the Proton Wine gitlink."""
import hashlib
import re


def add_runtime(volume, root):
    """Keep Unix binaries, PE files and NLS data in Wine's own layout."""
    expected = {}
    for line in (root / "SOURCE").read_text(encoding="ascii").splitlines():
        pair = re.fullmatch(r"([0-9a-f]{64})  ([a-z0-9_.]+)", line)
        if pair:
            digest, name = pair.groups()
            if name in expected:
                raise ValueError(f"Duplicate Wine build record for {name}")
            expected[name] = digest

    def add(name, dest):
        data = volume.add(root / name, dest)
        if not data or hashlib.sha256(data).hexdigest() != expected.get(name):
            raise ValueError(f"Inconsistent Wine build output for {name}")
        return data

    unix = ["wine", "ntdll.so"]
    programs = ["winepetest", "wineservertest", "wineserver", "steamproton"]
    windows = ["ntdll.dll", "kernelbase.dll", "kernel32.dll", "apisetschema.dll", "msvcrt.dll",
               "hello.exe", "beacon.exe", "argv.exe"]
    if "winegditest" in expected:
        # Only the optional diagnostic image adds X11 and graphics modules.
        # Ignore stale outputs left in the build directory by a prior build.
        unix += ["win32u.so", "winex11.so"]
        programs.append("winegditest")
        windows += ["win32u.dll", "winex11.drv", "user32.dll", "gdi32.dll", "imm32.dll",
                    "ucrtbase.dll", "sechost.dll", "advapi32.dll", "rpcrt4.dll", "combase.dll",
                    "coml2.dll", "ole32.dll", "gdi.exe"]
        if "render.exe" in expected:
            unix.append("opengl32.so")
            windows += ["opengl32.dll", "render.exe"]
            if "d3d9.dll" in expected:
                windows += ["d3d9.dll", "wined3d.dll"]

    for name in unix + programs:
        dest = "/usr/lib/wine/x86_64-unix/" if name in unix else "/usr/bin/"
        if name == "steamproton":
            target = "/usr/lib/usherb/steam-pe64/proton"
        else:
            target = dest + name
        data = add(name, target)
        if not data.startswith(b"\x7fELF\x02\x01") or data[18:20] != b">\x00":
            raise ValueError(f"Expected x86-64 Unix component {name}")
        # Graphics libraries need Wine's own win32u.so in addition to
        # the native X runtime. The builder's ld cache cannot resolve it.
        if name not in ("wineserver", "wineservertest", "steamproton",
                        "win32u.so", "winex11.so", "opengl32.so"):
            volume.dependencies(root / name)

    for name in windows:
        # A fresh prefix has no wineboot-populated C:\\windows\\system32.
        # Wine searches the application's directory first, so keep our
        # test PE alongside its actual Valve-built dependencies.
        data = add(name, "/usr/lib/wine/x86_64-windows/" + name)
        pe = int.from_bytes(data[60:64], "little")
        if (data[:2] != b"MZ" or pe < 64 or data[pe:pe + 6] != b"PE\0\0\x64\x86"
                or data[pe + 24:pe + 26] != b"\x0b\x02"):
            raise ValueError(f"Expected x86-64 PE32+ component {name}")

    # MSVCRT's initial C locale requests ASCII (20127) even when the
    # guest language and Windows ANSI code page are en_US and 1252.
    for name in ("l_intl", "locale", "normnfc", "c_1252", "c_437", "c_20127", "sortdefault"):
        add(name + ".nls", "/usr/share/wine/nls/" + name + ".nls")
