# SPDX-License-Identifier: GPL-2.0-only
"""Prepare a private copy of the exact local Steam Linux Runtime 4.

The static guest launcher selects two different unprivileged profiles. It
keeps only a directional pipe between them and grants neither one a network.
No app identifier, source path or destination is read from the command line.
This module never executes or authorizes a program from the library.
"""
import errno
import fcntl
import os
import stat
import struct
import sys

SHARE = "/usr/share/usherb"
if __name__ == "__main__":
    if (not sys.flags.isolated or not sys.flags.no_site or not sys.dont_write_bytecode
            or __file__ != SHARE + "/slr4_prepare.py"):
        sys.exit(126)
    sys.path.insert(0, SHARE)
import slr4_inventory as inventory
import slr4_stage as stage
if __name__ == "__main__":
    sys.path.pop(0)

GAME = "/home/games"
INSTALLED = ".usherb-slr4"
RUNTIME = inventory.ROOT[-1]
UID = inventory.UID
EXPECTED = inventory.EXPECTED
BLOCKS = 13501
INODES = 17124
require = inventory.require


def policy():
    with open(SHARE + "/slr4-layout.sha256", "rb") as file:
        layout = file.read(33)
    with open(SHARE + "/slr4-transfer.v1", "rb") as file:
        pin = file.read(37)
    require(len(layout) == 32 and len(pin) == 36)
    return layout, struct.unpack("<I32s", pin)


def check_session(sender):
    home = inventory.HOME if sender else GAME
    scratch = "/tmp/steam" if sender else "/tmp/games"
    require(os.readlink("/proc/self/exe") == "/usr/bin/python3.12"
            and os.getuid() == os.geteuid() == os.getgid() == os.getegid() == UID
            and os.getcwd() == os.getenv("HOME") == home and os.getenv("TMPDIR") == scratch
            and os.path.samefile("/tmp", scratch)
            and not os.access(GAME if sender else inventory.HOME, os.F_OK)
            and not os.access("/home/guest", os.F_OK))
    require(not any(k in os.environ for k in (
        "LD_PRELOAD", "LD_LIBRARY_PATH", "PYTHONPATH", "SteamAppId", "STEAM_COMPAT_APP_ID",
        "STEAM_COMPAT_CLIENT_INSTALL_PATH", "STEAM_COMPAT_DATA_PATH",
        "DISPLAY", "XAUTHORITY", "WAYLAND_DISPLAY", "DBUS_SESSION_BUS_ADDRESS")))


def check_pipe(fd, direction):
    # The static launcher and kernel exclude named FIFOs and unrelated fds.
    require(stat.S_ISFIFO(os.fstat(fd).st_mode)
            and fcntl.fcntl(fd, fcntl.F_GETFL) & (os.O_ACCMODE | os.O_NONBLOCK) == direction)


def checked_plan(home, parts, layout, pin):
    args = home, parts, UID, EXPECTED, layout
    plan = stage.plan_transfer(*args)
    encoded = plan.encode()
    require((len(plan.parts), stage.fingerprint(encoded)) == pin)
    return args, plan, encoded


def send(output, layout, pin):
    args, plan, encoded = checked_plan(inventory.HOME, inventory.ROOT, layout, pin)
    require(output.write(encoded) == len(encoded))
    stage.transmit(plan, output, *args)
    output.flush()


def storage(fd):
    # home_stats() already subtracts the block reserved for replacement.
    # Include room for pressure-vessel's private copy and its runtime files.
    info = os.fstatvfs(fd)
    require(info.f_bsize == info.f_frsize == inventory.BLOCK
            and info.f_blocks == 64512 and info.f_files == 61440
            and 0 <= info.f_bavail <= info.f_bfree <= info.f_blocks
            and 0 <= info.f_ffree <= info.f_files)
    if info.f_bavail < BLOCKS or info.f_ffree < INODES:
        raise OSError(errno.ENOSPC, "Insufficient free M4 space")


def identity(info):
    return info.st_dev, info.st_ino, stat.S_IFMT(info.st_mode), info.st_uid


def verify(top, leaf, layout, pin):
    """Check all names, contents, roles and plan hashes afresh under GAME."""
    with stage.directory(top, (leaf,), UID) as folder:
        before = os.fstat(folder)
        require(stat.S_IMODE(before.st_mode) == 0o700)
        with os.scandir(folder) as listing:
            entry = next(listing, None)
            require(entry is not None and entry.name == RUNTIME and next(listing, None) is None)
        with stage.directory(folder, (RUNTIME,), UID) as root:
            require(stat.S_IMODE(os.fstat(root).st_mode) == 0o700)
        checked_plan(GAME, (leaf, RUNTIME), layout, pin)
        require(inventory.stamp(before) == inventory.stamp(os.fstat(folder))
                == inventory.stamp(inventory.lstat(top, leaf)))
        return identity(before)


def publish(top, leaf):
    """Linux renameat2 with RENAME_NOREPLACE. Never emulate it with replace()."""
    import ctypes
    rename = ctypes.CDLL(None, use_errno=True).renameat2
    rename.argtypes = (ctypes.c_int, ctypes.c_char_p, ctypes.c_int, ctypes.c_char_p, ctypes.c_uint)
    rename.restype = ctypes.c_int
    if rename(top, leaf.encode("ascii"), top, INSTALLED.encode("ascii"), 1):
        raise OSError(ctypes.get_errno(), "Could not publish the runtime")


def discard(top, journal):
    # Only this exclusive GAME process may write during installation. Keep
    # a journal of the actual objects created. Do not recurse into unknown
    # directories, follow symlinks or remove a replaced object.
    for parts, key in reversed(journal):
        with stage.directory(top, parts[:-1], UID) as parent:
            info = inventory.lstat(parent, parts[-1])
            require(identity(info) == key and info.st_uid == UID)
            if stat.S_ISDIR(info.st_mode):
                os.rmdir(parts[-1], dir_fd=parent)
            else:
                require(info.st_nlink == 1 and
                        (stat.S_ISREG(info.st_mode) or stat.S_ISLNK(info.st_mode)))
                os.unlink(parts[-1], dir_fd=parent)


def install(top, source, layout, pin):
    storage(top)
    stream = stage.VerifiedInput(source, pin)
    leaf = ".slr4-" + os.urandom(8).hex()
    parts = (leaf, RUNTIME)
    base = len(os.path.join(GAME, *parts).encode("utf-8")) + 1
    journal = []

    def created(names, info):
        journal.append((parts + tuple(names), identity(info)))

    try:
        os.mkdir(leaf, 0o700, dir_fd=top)
        journal.append(((leaf,), identity(inventory.lstat(top, leaf))))
        with stage.directory(top, (leaf,), UID) as folder:
            os.mkdir(RUNTIME, 0o700, dir_fd=folder)
            journal.append((parts, identity(inventory.lstat(folder, RUNTIME))))
        with stage.directory(top, parts, UID) as root:
            stage.unpack(stream, root, base, UID, EXPECTED, layout, created=created)
            os.fsync(root)
        require(len(journal) == EXPECTED[0] + 2)
        key = verify(top, leaf, layout, pin)
        require(key == journal[0][1])
        publish(top, leaf)
        journal.clear()
        os.fsync(top)
        require(identity(inventory.lstat(top, INSTALLED)) == key)
    finally:
        if journal:
            discard(top, journal)


def game(source, layout, pin):
    top = os.open(GAME, inventory.FLAGS | os.O_DIRECTORY)
    try:
        info = os.fstat(top)
        require(info.st_uid == UID and stat.S_IMODE(info.st_mode) == 0o700)
        try:
            inventory.lstat(top, INSTALLED)
        except FileNotFoundError:
            if source is None:
                return 3
            install(top, source, layout, pin)
            return 0
        # Always verify an existing copy. Never replace or merge it, even
        # if a prior execution or a different release has changed its files.
        verify(top, INSTALLED, layout, pin)
        return 0 if source is None else 4
    finally:
        os.close(top)


def main():
    if len(sys.argv) != 2 or sys.argv[1] not in ("--send", "--receive", "--check"):
        return 2
    mode = sys.argv[1]
    os.umask(0o077)
    check_session(mode == "--send")
    layout, pin = policy()
    if mode == "--send":
        check_pipe(1, os.O_WRONLY)
        with open(1, "wb", buffering=inventory.BLOCK, closefd=False) as output:
            send(output, layout, pin)
        return 0
    if mode == "--receive":
        check_pipe(0, os.O_RDONLY)
        with open(0, "rb", buffering=inventory.BLOCK, closefd=False) as source:
            return game(source, layout, pin)
    return game(None, layout, pin)


if __name__ == "__main__":
    # Never report exception messages, names or data from either profile.
    try:
        result = main()
    except BrokenPipeError:
        # A receiver may legitimately refuse a second installation.
        sys.exit(126)
    except OSError as error:
        result = 5 if error.errno == errno.ENOSPC else 126
    except (ValueError, AttributeError, ImportError, struct.error):
        result = 126
    if result == 0:
        message = {"--send": "SLR4 verified source sent",
                   "--receive": "SLR4 verified private copy published",
                   "--check": "SLR4 verified prepared copy"}[sys.argv[1]]
    else:
        message = {2: "Invalid SLR4 operation",
                   3: "SLR4 has not been prepared",
                   4: "SLR4 existing verified copy left untouched",
                   5: "Insufficient M4 space for SLR4",
                   126: "SLR4 source, transfer or private copy rejected"}[result]
    print(message, file=sys.stderr, flush=True)
    sys.exit(result)
