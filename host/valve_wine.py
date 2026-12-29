# SPDX-License-Identifier: GPL-2.0-only
"""Package the selected binaries built from the Proton Wine gitlink."""
import hashlib
import os
import re


def add_runtime(volume, root):
    """Keep Unix binaries, PE files and NLS data in Wine's own layout."""
    expected = {}
    desktop = None
    for line in (root / "SOURCE").read_text(encoding="ascii").splitlines():
        if line.startswith("DESKTOP_DLLS="):
            if desktop is not None:
                raise ValueError("Duplicate Wine desktop record")
            desktop = line.partition("=")[2].split()
            continue
        pair = re.fullmatch(r"([0-9a-f]{64})  ([a-z0-9_.-]+)", line)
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
                    "coml2.dll", "ole32.dll", "comctl32.dll", "shell32.dll", "oleaut32.dll",
                    "shlwapi.dll", "shcore.dll", "cryptbase.dll", "explorer.exe", "gdi.exe", "folder.exe"]
        if "render.exe" in expected:
            unix.append("opengl32.so")
            windows += ["opengl32.dll", "render.exe"]
            if "d3d9.dll" in expected:
                windows += ["d3d9.dll", "wined3d.dll"]
        # The builder recorded this closure before staging any diagnostic
        # helpers. Every module is also checked against SOURCE by add_pe.
        required = {name for name in windows if name.endswith(".dll")}
        if (not desktop or len(desktop) > 160 or desktop != sorted(set(desktop)) or
                not required.issubset(desktop) or
                any(not re.fullmatch(r"[a-z0-9_][a-z0-9_-]*(?:\.[a-z0-9_-]+)*\.dll", name)
                    or name not in expected for name in desktop)):
            raise ValueError("Invalid Wine desktop DLL manifest")
        windows.extend(name for name in desktop if name not in required)
    elif desktop is not None:
        raise ValueError("Unexpected Wine desktop DLL manifest")

    def add_elf(name, target):
        data = add(name, target)
        if not data.startswith(b"\x7fELF\x02\x01") or data[18:20] != b">\x00":
            raise ValueError(f"Expected x86-64 Unix component {name}")

    def add_pe(name, target):
        data = add(name, target)
        pe = int.from_bytes(data[60:64], "little")
        if (data[:2] != b"MZ" or pe < 64 or data[pe:pe + 6] != b"PE\0\0\x64\x86"
                or data[pe + 24:pe + 26] != b"\x0b\x02"):
            raise ValueError(f"Expected x86-64 PE32+ component {name}")
        # A confined prefix may not link Z: to /. The Wine Unix device
        # uses exact names even for case-insensitive Windows imports.
        # Publish aliases only for verified PE DLLs in this read-only
        # tree. The volume stores identical bytes just once.
        if name.endswith(".dll"):
            for alias in (name[:-4].upper() + ".dll", name.upper()):
                path = target.removesuffix(name) + alias
                if volume.files.setdefault(path, data) != data:
                    raise ValueError(f"Conflicting Wine DLL alias {path}")

    for name in unix + programs:
        dest = "/usr/lib/wine/x86_64-unix/" if name in unix else "/usr/bin/"
        if name == "steamproton":
            target = "/usr/lib/usherb/steam-pe64/proton"
        else:
            target = dest + name
        add_elf(name, target)
        # Graphics libraries need Wine's own win32u.so in addition to
        # the native X runtime. The builder's ld cache cannot resolve it.
        if name not in ("wineserver", "wineservertest", "steamproton",
                        "win32u.so", "winex11.so", "opengl32.so"):
            volume.dependencies(root / name)

    if "winegditest" in expected:
        # AMD64 CreateProcess (including explorer /desktop) tries
        # i386-unix/wine64-preloader, then execs i386-unix/wine64.
        # Publish only the already verified x86-64 loader fallback.
        loader = volume.files["/usr/lib/wine/x86_64-unix/wine"]
        if volume.files.setdefault("/usr/lib/wine/i386-unix/wine64", loader) != loader:
            raise ValueError("Conflicting Wine child loader")

    for name in windows:
        # A fresh prefix has no wineboot-populated C:\\windows\\system32.
        # Wine searches the application's directory first, so keep our
        # test PE alongside its actual Valve-built dependencies.
        add_pe(name, "/usr/lib/wine/x86_64-windows/" + name)

    # MSVCRT's initial C locale requests ASCII (20127) even when the
    # guest language and Windows ANSI code page are en_US and 1252.
    for name in ("l_intl", "locale", "normnfc", "c_1252", "c_437", "c_20127", "sortdefault"):
        add(name + ".nls", "/usr/share/wine/nls/" + name + ".nls")

    if "wineboottest" in expected:
        # Keep the optional experiments completely outside the system
        # loader's search path. A neighboring wine-preloader or wineboot
        # would change normal Wine startup even without a test command.
        probe = "/usr/lib/usherb/wineboot/"
        add_elf("wineboottest", "/usr/bin/wineboottest")
        add_elf("preloader", probe + "wine-preloader")
        add("wine_boot.py", probe + "test.py")
        files = volume.files
        files[probe + "apps/argv.exe"] = files["/usr/lib/wine/x86_64-windows/argv.exe"]
        if "wineboot.exe" in expected:
            if "winegditest" not in expected:
                raise ValueError("The wineboot diagnostic needs the GUI modules")
            # Wine discovers share/wine relative to its ntdll.so. Provide
            # a private loader and data tree with no client registration.
            private = probe + "lib/wine/"
            for name in ("wine", "ntdll.so"):
                files[private + "x86_64-unix/" + name] = files["/usr/lib/wine/x86_64-unix/" + name]
            files[private + "x86_64-unix/wine-preloader"] = files[probe + "wine-preloader"]
            # Valve's ntdll preloader_exec redirects AMD64 subprocesses
            # to i386-unix/wine64{,-preloader}. loader/main.c maps those
            # names back to x86_64-unix for ntdll.so. Both are 64-bit ELF.
            # Only the private diagnostic tree includes a preloader.
            for suffix in ("", "-preloader"):
                files[private + "i386-unix/wine64" + suffix] = files[private + "x86_64-unix/wine" + suffix]
            # load_ntdll and load_apiset_dll open these two files directly,
            # before normal DLL search and WINEDLLPATH take effect.
            for name in ("ntdll.dll", "apisetschema.dll"):
                base = "x86_64-windows/" + name
                files[private + base] = files["/usr/lib/wine/" + base]
            for path, data in list(files.items()):
                if path.startswith("/usr/share/wine/nls/"):
                    files[probe + path[len("/usr/"):]] = data
            add("wine.inf", probe + "share/wine/wine.inf")
            for name in ("ws2_32", "dnsapi", "netapi32", "bcrypt", "crypt32", "secur32"):
                add_elf(name + ".so", private + "x86_64-unix/" + name + ".so")
            for name in ("setupapi", "newdev", "version", "userenv", "shell32", "shcore", "shlwapi",
                         "oleaut32", "comctl32", "comdlg32", "cabinet", "wintrust", "crypt32",
                         "cryptsp", "bcrypt", "wininet", "mpr", "ws2_32", "dnsapi", "iphlpapi",
                         "nsi", "dhcpcsvc", "secur32", "netapi32", "netutils"):
                add_pe(name + ".dll", private + "x86_64-windows/" + name + ".dll")
            for name in ("wineboot.exe", "services.exe", "rundll32.exe"):
                add_pe(name, private + "x86_64-windows/" + name)
            add_pe("prefix.exe", probe + "apps/prefix.exe")
            if "steam.exe" in expected:
                # The helper and its imports are private to the offline probe.
                # Never add an alternate steam.exe to a game or the client.
                add_pe("steam.exe", private + "x86_64-windows/steam.exe")
                add_pe("child.exe", probe + "apps/child.exe")
                if "session-play.sha256" in expected:
                    add("session-play.sha256", probe + "session-play.sha256")
                for name in sorted(expected):
                    dest = private + "x86_64-windows/" + name
                    if name.endswith(".dll") and name not in windows and dest not in files:
                        if not re.fullmatch(r"[a-z0-9_][a-z0-9_.-]*\.dll", name):
                            raise ValueError(f"Bad Wine DLL name: {name}")
                        add_pe(name, dest)

    if os.getenv("USHERB_WINE_PLAY") == "1":
        if "session-play.sha256" in expected:
            raise ValueError("Choose only one external game launcher")
        from proton_play import add_runtime as add_play_runtime
        add_play_runtime(volume, root)
        if os.getenv("NATIVE_DIAGNOSTICS") == "1" and os.getenv("USHERB_WINE_TEST") == "1":
            fixture = "/usr/lib/usherb/steam-play-tests/"
            add_pe("single.exe", fixture + "single.exe")
            volume.files[fixture + "single.sha256"] = (
                f"--single\n{expected['single.exe']}  single.exe\n").encode("ascii")
