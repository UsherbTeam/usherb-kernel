# SPDX-License-Identifier: GPL-2.0-only
"""Collect signed Ubuntu and Mozilla applications for the read-only IDE volume."""
import hashlib
import os
from pathlib import Path
import subprocess as sp
import sys
import tempfile

ROOT = Path(__file__).resolve().parents[1]
BUILD = ROOT / "build"
LIB = Path("/usr/lib/x86_64-linux-gnu")
MOZ = Path("/usr/lib/firefox")
QPA = BUILD / "qpa/libqusherb.so"
KDE = ("dolphin", "kate", "konsole")
PROGRAMS = (*KDE, "firefox")


def installed(name):
    return sp.check_output(["dpkg-query", "-W", "-f=${Version}", name], text=True)


class Volume:
    def __init__(self):
        self.files = {}
        self.source = set()

    def add(self, path, dest=None):
        path = Path(path)
        real = path.resolve(strict=True)
        if not (real.is_relative_to("/usr") or real.is_relative_to(BUILD)
                or real.is_relative_to("/etc/fonts")):
            raise ValueError(f"Outside the package tree: {path} -> {real}")
        dest = dest or str(path)
        if dest not in self.files:
            self.files[dest] = real.read_bytes()
            if real.is_relative_to("/usr"):
                self.source.add(str(real))
        return self.files[dest]

    def tree(self, directory, pattern="**/*"):
        for path in sorted(Path(directory).glob(pattern)):
            if path.is_file():
                self.add(path)

    def dependencies(self, program):
        # Only signed distribution executables and the plugin built in this job.
        env = dict(os.environ, LC_ALL="C")
        if program.is_relative_to(MOZ):
            env["LD_LIBRARY_PATH"] = str(MOZ)
        results = sp.check_output(["ldd", program], text=True, env=env)
        for line in results.splitlines():
            if "not found" in line:
                raise ValueError(f"{program}: {line}")
            fields = line.split()
            if len(fields) < 3 or fields[1] != "=>":
                continue
            name, path = fields[0], Path(fields[2])
            if not path.is_relative_to(MOZ):
                self.add(path, "/lib/x86_64-linux-gnu/" + name)

    def versions(self):
        packages = set(PROGRAMS)
        pending = set(self.source)
        for listing in sorted(Path("/var/lib/dpkg/info").glob("*.list")):
            if not pending:
                break
            for line in listing.read_text(errors="replace").splitlines():
                if line.startswith(("/lib/", "/bin/")):
                    line = "/usr" + line
                if line in pending:
                    pending.remove(line)
                    packages.add(listing.stem)
        # Shared MIME caches are generated from the packaged XML files.
        pending.discard("/usr/share/mime/mime.cache")
        if pending:
            print("Generated resources or unowned paths:", sorted(pending)[:10])
        packages.add("shared-mime-info")
        fmt = r"${binary:Package} ${Version} ${source:Package}=${source:Version}\n"
        rows = sp.check_output(["dpkg-query", "-W", "-f=" + fmt, *sorted(packages)], text=True)
        (BUILD / "native-versions").write_text(rows)
        for name in packages:
            name = name.split(":")[0]
            notice = Path("/usr/share/doc") / name / "copyright"
            if notice.is_file():
                self.add(notice)
        self.files["/usr/share/usherb/native-versions"] = rows.encode()


def add_guest_cache(volume):
    """Build glibc's on-disk cache from guest files only, for libcapsule."""
    directories = ("/lib/x86_64-linux-gnu", "/lib32", "/lib64")
    with tempfile.TemporaryDirectory() as work:
        root = Path(work)
        etc = root / "etc"
        etc.mkdir()
        for directory in directories:
            (root / directory[1:]).mkdir(parents=True, exist_ok=True)
        for name, blob in volume.files.items():
            parent, _, base = name.rpartition("/")
            if parent not in directories or ".so" not in base or not blob.startswith(b"\x7fELF"):
                continue
            (root / name[1:]).write_bytes(blob)
        # Native's ELF interpreter comes from the immutable boot archive.
        loader = "/lib64/ld-linux-x86-64.so.2"
        if loader not in volume.files:
            (root / loader[1:]).write_bytes(Path(loader).read_bytes())
        (etc / "ld.so.conf").write_text("\n".join(directories) + "\n", encoding="ascii")
        # No symlink updates. No host configuration or auxiliary cache.
        env = dict(os.environ, LC_ALL="C")
        ldconfig = "/sbin/ldconfig"
        sp.run([ldconfig, "-r", root, "-X", "-i", "-c", "new"], check=True, env=env)
        cache = etc / "ld.so.cache"
        listing = sp.check_output([ldconfig, "-C", cache, "-p"], text=True, env=env)
        names = {line.rsplit(" => ", 1)[1] for line in listing.splitlines() if " => " in line}
        if ("/lib/x86_64-linux-gnu/libgcc_s.so.1" not in names or
                not names <= set(volume.files) | {loader}):
            raise ValueError("Invalid guest dynamic library cache")
        print("Guest ld.so.cache covers", len(names), "library paths")
        volume.files["/etc/ld.so.cache"] = cache.read_bytes()


def collect():
    from xkb import us_keymap
    volume = Volume()
    volume.files["/usr/share/usherb/us.xkb"] = us_keymap()
    for name in PROGRAMS:
        path = MOZ / name if name == "firefox" else Path("/usr/bin") / name
        blob = volume.add(path)
        if not blob.startswith(b"\x7fELF\x02\x01") or blob[18:20] != b">\x00":
            raise ValueError(f"Expected an x86-64 ELF at {path}")
        print("Native ELF", name, installed(name), hashlib.sha256(blob).hexdigest())
        volume.dependencies(path)
        if name == "firefox":
            sp.run(["readelf", "-Wl", path], check=True)
    for binary in ("usherb-login", "desktopbus", "mountns", "guest_hardlinks", "guest_interp", "lowvm", "traps", "devshm", "userns64", "userns32", "filter64", "filter32", "caps64", "caps32", "epollet", "epollet32", "svga-guest", "vkcheck", "vkcheck32", "svga-gl", "svga-window", "svga-game", "guest_scripttest", "ptytest", "hometest", "resourcestest", "locktest", "memfdtest",
                   "pairtest", "waketest", "urandomtest", "fdcookietest", "sigchldtest", "signalfdtest", "signalfd32", "inotifytest", "inotify32",
                   "spawntest", "memopstest", "kptytest", "wlsession", "elf32test",
                   "elf32pie", "elf32exec", "stackattrstest", "stackattrs32", "sigstack",
                   "desktopuser", "steam-probe", "webcheck", "clock32", "socket32", "inet32", "valve32", "signals32", "crossmsg", "crossmsg32", "shmwindow", "threadscale", "pthreadcancel", "sockscale",
                   "sockopts", "sockopts32",
                   "elf32check", "elf32bad", "elf32interp", "elf32bounds", "elf32short"):
        volume.add(BUILD / binary, "/usr/bin/" + binary)
    # The pressure-vessel C.UTF-8 fallback uses the provider's locale data
    # when it selects the provider's libc. It is installed with libc-bin.
    volume.tree("/usr/lib/locale/C.utf8")
    loc = BUILD / "en_US.utf8"
    for entry in loc.rglob("*"):
        if entry.is_file():
            volume.add(entry, "/usr/lib/locale/en_US.utf8/" + str(entry.relative_to(loc)))
    # pthread_cancel loads the unwinder dynamically, outside of DT_NEEDED.
    volume.add(LIB / "libgcc_s.so.1", "/lib/x86_64-linux-gnu/libgcc_s.so.1")
    # Keep the signed Ubuntu multilib libc and unwinder
    # separate from /lib/x86_64-linux-gnu, including the i386 ELF loader.
    for name in ("ld-linux.so.2", "libc.so.6", "libdl.so.2", "librt.so.1",
                 "libm.so.6", "libpthread.so.0", "libgcc_s.so.1"):
        source = Path("/usr/lib32") / name
        blob = volume.add(source, "/lib32/" + name)
        if not blob.startswith(b"\x7fELF\x01\x01") or blob[18:20] != b"\x03\x00":
            raise ValueError(f"Expected ELF32 EM_386: {source}")
        volume.add(source)
        if name == "ld-linux.so.2":
            volume.add(source, "/lib/" + name)
    volume.dependencies(BUILD / "webcheck")
    volume.dependencies(BUILD / "steam-probe")
    # libcapsule in the signed Steam Runtime uses this provider-side library.
    volume.add(LIB / "libelf.so.1", "/lib/x86_64-linux-gnu/libelf.so.1")
    volume.dependencies(LIB / "libelf.so.1")
    # pv-adverb and pressure-vessel-wrap use JSON-GLib before they can
    # configure their own runtime. Keep the provider independent of Home.
    volume.add(LIB / "libjson-glib-1.0.so.0", "/lib/x86_64-linux-gnu/libjson-glib-1.0.so.0")
    volume.dependencies(LIB / "libjson-glib-1.0.so.0")
    volume.dependencies(BUILD / "usherb-login")
    volume.dependencies(BUILD / "desktopbus")
    volume.files["/usr/share/usherb/session.conf"] = (ROOT / "examples/session.conf").read_bytes()
    from proton_runtime import add_proton
    add_proton(volume)
    from slr4_prepare import add_prepare
    add_prepare(volume)
    if os.getenv("USHERB_WINE_TEST") == "1" or os.getenv("NATIVE_INSTALL_TARGET") == "build/install.iso":
        if not (BUILD / "valve-wine-source.tar.gz").is_file():
            raise ValueError("Missing corresponding source archive for the Wine component")
        wine = BUILD / "valve-wine"
        for name in ("wineserver", "wineservertest"):
            volume.add(wine / name, "/usr/bin/" + name)
            volume.dependencies(wine / name)
        volume.add(wine / "l_intl.nls", "/usr/share/wine/nls/l_intl.nls")
        for name in ("LICENSE", "COPYING.LIB", "AUTHORS", "SOURCE"):
            volume.add(wine / name, "/usr/share/doc/valve-wine/" + name)
        from valve_wine import add_runtime
        add_runtime(volume, wine)
    from svga_x11 import add_svga_x11
    add_svga_x11(volume)
    from mesa_svga_package import add_mesa_svga
    add_mesa_svga(volume)
    manifest = volume.add(BUILD / "steam.manifest", "/usr/share/usherb/steam.manifest")
    digest = bytes.fromhex(manifest.decode("ascii").splitlines()[4])
    if len(digest) != 32:
        raise ValueError("Invalid installer executable hash")
    # Binary SHA-256 allowlist for immutable snapshots of installed i386
    # programs. The update digests are appended separately by add_client.
    volume.files["/usr/share/usherb/approved-i386"] = (
        digest + hashlib.sha256((BUILD / "elf32pie").read_bytes()).digest())
    volume.add(BUILD / "installed64", "/usr/bin/installed64")
    volume.files["/usr/share/usherb/approved-amd64"] = hashlib.sha256(
        volume.files["/usr/bin/installed64"]).digest()
    # Boundary test for immutable Home files. This is the same inert test
    # program with zero padding, never an arbitrary user-supplied digest.
    volume.files["/usr/share/usherb/approved-amd64"] += hashlib.sha256(
        volume.files["/usr/bin/installed64"].ljust(24 << 20, b"\0")).digest()
    from steam_client import add_client
    # The amd64 linker is already part of the boot archive. Include
    # its immutable bytes only while generating the PT_INTERP policy.
    loader = "/lib64/ld-linux-x86-64.so.2"
    already_present = loader in volume.files
    volume.add(loader)
    add_client(volume)
    if os.getenv("USHERB_SLR4_TEST") == "1":
        from steam_game_runtime import add_runtime
        add_runtime(volume)
    if "/usr/bin/wineserver" in volume.files:
        from proton_runtime import add_compat_tool
        add_compat_tool(volume)
    if os.getenv("USHERB_SLR4_PE") == "1":
        from slr4_pe import add_probe
        add_probe(volume)
    if os.getenv("USHERB_SRT_AUDIT") == "1":
        if os.getenv("NATIVE_DIAGNOSTICS") == "1" and os.getenv("USHERB_WINE_TEST") == "1":
            volume.add(BUILD / "steamrt-pe64test", "/usr/bin/steamrt-pe64test")
        volume.add(BUILD / "steam-window", "/usr/bin/steam-window")
    if not already_present:
        del volume.files[loader]
    # SteamRT scripts require GNU realpath --no-symlinks and util-linux
    # getopt with long options. Keep the general-purpose tools available
    # to other desktop applications without overriding shell commands.
    for name in ("realpath", "readlink", "getopt", "dirname", "basename", "stat",
                 "mktemp", "head", "tail", "sed", "grep", "cut", "id", "env",
                 "install", "find", "xargs", "flock", "sort", "tr", "uniq", "wc",
                 "cp", "ln", "mv", "chmod", "sha256sum", "cmp", "tar", "xz",
                 "gzip", "bzip2", "zstd", "timeout", "date", "diff", "rmdir", "file",
                 "mkfifo", "du", "getconf", "locale", "localedef", "lspci", "lsof", "nproc", "sleep", "true", "false", "test", "unshare", "bwrap", "dbus-daemon", "dbus-send"):
        path = Path("/usr/bin") / name
        blob = volume.add(path)
        if not blob.startswith(b"\x7fELF\x02\x01"):
            raise ValueError(f"Expected a native Ubuntu program at {path}")
        volume.dependencies(path)
    # dbus-send depends on its distribution's private libdbus symbols.
    # A caller inside a different runtime can select just this one DSO
    # without overriding that runtime's libc or graphical libraries.
    volume.add(LIB / "libdbus-1.so.3", "/usr/lib/usherb-runtime/dbus/libdbus-1.so.3")
    # These shell scripts and the static cache tool do not need ldd.
    volume.add("/usr/bin/which")
    volume.add("/usr/bin/ldd")
    # On Ubuntu ldconfig may be a shell front-end for dpkg triggers.
    # Pressure Vessel reads the ELF header before binding it into the
    # runtime. Ship libc-bin's actual tool at both names in the guest.
    ldconfig = Path("/usr/sbin/ldconfig")
    if ldconfig.read_bytes().startswith(b"#!"):
        ldconfig = ldconfig.with_name("ldconfig.real")
    data = volume.add(ldconfig, "/usr/sbin/ldconfig")
    if not data.startswith(b"\x7fELF\x02\x01") or data[18:20] != b"\x3e\0":
        raise ValueError("Expected the amd64 ldconfig from libc-bin")
    volume.add(ldconfig, "/sbin/ldconfig")
    # Use the distribution's PCI names with the read-only sysfs inventory.
    # No raw PCI configuration access or setpci in the guest.
    for location in ("/usr/share/misc/pci.ids", "/usr/share/hwdata/pci.ids"):
        if Path(location).is_file():
            volume.add(location, "/usr/share/misc/pci.ids")
            break
    volume.add("/usr/share/misc/magic.mgc")
    volume.add("/usr/share/misc/magic.mgc", "/usr/lib/file/magic.mgc")
    # Steam's PATH is private. Leave the kernel's small built-ins intact
    # for the rest of the system, including the recovery console.
    for name in ("ls", "cat", "mkdir", "rm", "touch"):
        path = Path("/usr/bin") / name
        volume.add(path, "/usr/lib/usherb-runtime/bin/" + name)
        volume.dependencies(path)
    from x11_runtime import add_x11
    add_x11(volume)
    # Use only the Mozilla root certificates from the distribution package.
    # Do not import the runner's locally installed trust anchors.
    roots = sorted(Path("/usr/share/ca-certificates/mozilla").glob("*.crt"))
    if not roots:
        raise ValueError("No distribution trust store")
    volume.files["/etc/ssl/certs/ca-certificates.crt"] = b"\n".join(p.read_bytes() for p in roots)
    volume.source.update(str(p) for p in roots)
    volume.files["/etc/resolv.conf"] = b"# DNS is supplied by the guest network driver.\n"
    volume.dependencies(BUILD / "kptytest")
    volume.dependencies(BUILD / "wlsession")
    # KPtyProcess registers Konsole sessions before exec'ing Bash.
    utempter = LIB / "utempter/utempter"
    volume.add(utempter)
    volume.dependencies(utempter)
    # KService can regenerate its local catalogue. KIO also ships helpers
    # outside the standard plugin directory on Ubuntu.
    helpers = [Path("/usr/bin/kbuildsycoca5")]
    for binary in ("kioslave5", "kioworker"):
        helpers.extend((LIB / "libexec").glob("**/" + binary))
    for helper in helpers:
        if helper.is_file():
            volume.add(helper)
            volume.dependencies(helper)
    for name in KDE:
        desktop = Path("/usr/share/applications") / f"org.kde.{name}.desktop"
        if desktop.is_file():
            volume.add(desktop)
    # GTK constructs a client-side xkb context in addition to the keymap
    # supplied by wl_keyboard. Include the distribution's layout rules.
    volume.tree("/usr/share/X11/xkb")
    volume.tree(MOZ)
    # Display the same Mozilla and Valve assets as the installed packages.
    volume.add(MOZ / "browser/chrome/icons/default/default128.png",
               "/usr/share/usherb/icons/firefox.png")
    volume.add(BUILD / "steam.png", "/usr/share/usherb/icons/steam.png")
    volume.add(BUILD / "steam.txt", "/usr/share/usherb/icons/steam.txt")
    # Firefox reads application defaults before user preferences. Keep its
    # signed executables, security configuration and user.js untouched.
    volume.files["/usr/lib/firefox/browser/defaults/preferences/usherb.js"] = (
        Path("examples/firefox-defaults.js").read_bytes())
    for name in ("firefox-bin", "plugin-container"):
        path = MOZ / name
        if path.is_file():
            sp.run(["readelf", "-Wl", path], check=True)
    volume.add("/usr/share/glib-2.0/schemas/gschemas.compiled")
    for icon in ("index.theme", "cursors/left_ptr", "cursors/xterm", "cursors/hand2"):
        path = Path("/usr/share/icons/Adwaita") / icon
        if path.is_file():
            volume.add(path)
    volume.dependencies(MOZ / "libxul.so")
    for lib in ("libgtk-3.so.0", "libdbus-glib-1.so.2", "libasound.so.2", "libXt.so.6"):
        path = LIB / lib
        if path.is_file():
            volume.add(path, "/lib/x86_64-linux-gnu/" + lib)
            volume.dependencies(path)
    volume.files["/usr/bin/firefox"] = (
        b'#!/bin/bash\nexport LD_LIBRARY_PATH=/usr/lib/firefox\n'
        b'case "$1" in --version|-v|--help|-h|--headless) exec /usr/lib/firefox/firefox "$@" ;; esac\n'
        b'if (( $# == 0 )); then\n'
        b'    profile="$HOME/.mozilla-usherb"\n'
        b'    [[ -d "$profile" ]] || (umask 077; mkdir "$profile") || exit 1\n'
        b'    set -- --no-remote --profile "$profile" about:blank\n'
        b'fi\n'
        b'exec /usr/bin/wlrun --gtk /usr/lib/firefox/firefox "$@"\n')
    for folder in ("kate", "katepart", "konsole", "dolphin", "katexmltools",
                   "org.kde.syntax-highlighting", "kservices5", "kservicetypes5",
                   "kxmlgui5", "kf5", "mime"):
        volume.tree(Path("/usr/share") / folder)
    # KService needs a freedesktop application menu when generating its
    # per-user cache. This is the complete list of standalone guest entries.
    volume.files["/etc/xdg/menus/kf5-applications.menu"] = (
        b"<Menu><Name>Applications</Name><DefaultAppDirs/>"
        b"<Include><All/></Include></Menu>\n")
    for folder in ("platforminputcontexts", "imageformats", "iconengines",
                   "styles", "kf5/parts", "kf5/kio", "ktexteditor"):
        for plugin in sorted((LIB / "qt5/plugins" / folder).rglob("*.so")):
            volume.add(plugin)
            volume.dependencies(plugin)
    for name in ("DejaVuSans.ttf", "DejaVuSansMono.ttf", "DejaVuSans-Bold.ttf"):
        volume.add(Path("/usr/share/fonts/truetype/dejavu") / name,
                   "/usr/lib/usherb-qt5/fonts/" + name)
    if QPA.is_file():
        volume.add(QPA, "/usr/lib/usherb-qt5/platforms/libqusherb.so")
        volume.dependencies(QPA)
    volume.add("/usr/share/icons/hicolor/index.theme")
    volume.files["/usr/share/usherb/check.html"] = Path("examples/check.html").read_bytes()
    volume.tree("/usr/share/terminfo/x", "xterm*")
    volume.tree("/usr/lib/terminfo/x", "xterm*")
    # passwd, group and machine-id belong to each installed system.
    volume.files["/etc/nsswitch.conf"] = b"passwd: files\ngroup: files\nhosts: files dns\n"
    volume.files["/etc/hosts"] = b"127.0.0.1 localhost usherb\n"
    volume.files["/etc/fonts/fonts.conf"] = (
        b'<?xml version="1.0"?><fontconfig><dir>/usr/lib/usherb-qt5/fonts</dir>'
        b'<cachedir>/tmp/fonts</cachedir></fontconfig>\n')
    volume.files["/usr/share/usherb/native-list"] = "".join(
        f"native {name} {installed(name)}\n" for name in PROGRAMS).encode("ascii")
    if os.getenv("USHERB_ELF_AUDIT"):
        if os.getenv("NATIVE_DIAGNOSTICS") != "1":
            raise ValueError("The installer object is restricted to the disposable test VM")
        # Only the disposable diagnostic VM has the signed i386 bootstrap.
        # It is outside PATH. desktopuser drops privileges before exec.
        volume.files["/opt/audit/steam"] = Path(os.environ["USHERB_ELF_AUDIT"]).read_bytes()
        from steam64_audit import add_steam64_audit
        add_steam64_audit(volume)
    add_guest_cache(volume)
    volume.versions()
    print("Native payload", len(volume.files), "files,",
          sum(map(len, volume.files.values())) >> 20, "MiB")
    return volume.files


if __name__ == "__main__":
    BUILD.mkdir(exist_ok=True)
    files = collect()
    if len(sys.argv) > 1:
        from native_disk import write_image
        size = write_image(Path(sys.argv[1]), files)
        print("Native disk", size >> 20, "MiB")
        if os.getenv("USHERB_VERIFY_STEAM_LAUNCHER") == "1":
            # Use the same signed distribution files and X11 observers
            # with an untouched production launcher on a separate disk.
            if os.getenv("NATIVE_DIAGNOSTICS") != "1":
                raise ValueError("Expected a disposable diagnostic image")
            release = (BUILD / "steam-probe-release").read_bytes()
            diagnostic = files["/usr/bin/steam-probe"]
            if (not release.startswith(b"\x7fELF\x02") or release == diagnostic
                    or diagnostic != files["/usr/bin/steam"]):
                raise ValueError("Expected two distinct Steam launchers")
            files["/usr/bin/steam-probe"] = files["/usr/bin/steam"] = release
            write_image(BUILD / "desktop-release.img", files)
            print("Steam release launcher SHA256", hashlib.sha256(release).hexdigest())
