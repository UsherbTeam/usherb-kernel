# SPDX-License-Identifier: GPL-2.0-only
"""Test registration via the same serial console as an interactive install."""
from pathlib import Path
import os
import re
import secrets
import subprocess
from boot import PROMPT

USER = "tester"


def password():
    return secrets.token_hex(10).encode("ascii")


def send(vm, data):
    vm.process.stdin.write(data + b"\n")
    vm.process.stdin.flush()


def require_hidden(vm, value, prompt):
    send(vm, value)
    result = vm.expect(prompt, timeout=100, sensitive=True)
    if any(value[i:i+7].decode() in result for i in range(len(value)-6)):
        raise AssertionError("Password was echoed")


def enroll(vm, credentials, exercise=False):
    user, root = credentials
    banner = vm.expect(b"Username: ", timeout=90)
    if "System installation" not in banner:
        raise AssertionError("Expected first-start installation")
    if exercise:
        for bad in (b"root", b"../root", b"test:0", b"abc" * 10):
            send(vm, bad)
            assert "Invalid or reserved" in vm.expect(b"Username: ")
    send(vm, USER.encode())
    vm.expect(b"New user password: ")
    if exercise:
        require_hidden(vm, user, b"Repeat password: ")
        require_hidden(vm, password(), b"New user password: ")
    require_hidden(vm, user, b"Repeat password: ")
    require_hidden(vm, user, b"New root password: ")
    if exercise:
        require_hidden(vm, user, b"Repeat password: ")
        require_hidden(vm, user, b"New root password: ")
    require_hidden(vm, root, b"Repeat password: ")
    require_hidden(vm, root, b"Type INSTALL to save: ")
    return banner


def start(vm, credentials=None, *, first=True, as_user=False, negative=False):
    credentials = credentials or (password(), password())
    banner = ""
    if first:
        banner = enroll(vm, credentials, exercise=negative)
        send(vm, b"INSTALL")
    banner += vm.expect(b"usherb login: ", timeout=80)
    if not first and "System installation" in banner:
        raise AssertionError("Second boot re-enabled registration")
    if negative:
        for name, value in ((b"root", credentials[0]), (USER.encode(), credentials[1])):
            send(vm, name)
            vm.expect(b"Password: ")
            require_hidden(vm, value, b"usherb login: ")
    send(vm, USER.encode() if as_user else b"root")
    vm.expect(b"Password: ")
    require_hidden(vm, credentials[0 if as_user else 1],
                   b"tester@usherb:~$ " if as_user else PROMPT)
    return banner


def test(session, machine):
    system = Path.cwd() / "system.raw"
    subprocess.run(["cp", "--sparse=always", machine / "Usherb-flat.vmdk", system], check=True)
    creds = password(), password()
    with session(system=system, credentials=creds, negative=True) as vm:
        vm.run("id -u", "0")
        vm.run("grep -q '^tester:x:1000:1000:' /etc/passwd && echo provisioned", "provisioned")
        identity = vm.run("cat /etc/machine-id").splitlines()[1]
        assert re.fullmatch("[0-9a-f]{32}", identity)
        send(vm, b"halt")
        vm.expect(b"Usherb halted.\r\n", timeout=40)
    with system.open("rb") as disk:
        disk.seek(-(4 << 20), os.SEEK_END)
        ext = disk.read()
    assert not any(secret in ext for secret in creds)
    assert ext.count(b"$2b$10$") == 2 and b"!Usherb-Setup-v1!" not in ext
    with session(system=system, credentials=creds, first=False, as_user=True) as vm:
        prompt = b"tester@usherb:~$ "
        for cmd, expected in (
                (b"id -u", "1000"),
                (b"desktopuser --profile-test", "Steam profile isolation OK"),
                (b"net status", "Network offline"),
                (b"netstatus", "Network offline"),
                (b"net get example.com", "net get requires root. Use webcheck to test HTTPS."),
                (b"echo $USER", USER),
                (b"cat /etc/machine-id", identity),
                (b"dbus-send --session --print-reply --reply-timeout=5000 --dest=org.freedesktop.DBus "
                 b"/org/freedesktop/DBus org.freedesktop.DBus.ListNames && echo bus-ready", "bus-ready"),
                (b"desktopuser /usr/bin/id -un", USER),
                (b"echo $HOME", "/home/guest"),
                (b"if read pw < /etc/shadow; then echo exposed; else echo protected; fi", "protected"),
                (b"if echo hi > /etc/passwd; then echo changed; else echo protected; fi", "protected"),
                (b"echo saved > note && cat note", "saved")):
            send(vm, cmd)
            assert expected in vm.expect(prompt, timeout=40).splitlines()[1:-1]
        # On QEMU the VMware PCI device has no SVGA3D. A status of zero
        # would give a false indication this guest verified acceleration.
        send(vm, b"svga-guest --report; echo report-rc=$?")
        lines = vm.expect(prompt, timeout=70).splitlines()
        assert "report-rc=77" in lines and "svga-guest SVGA3D unavailable, no verified device frames" in lines
        assert any(line.startswith("svga-guest caps=") for line in lines)
        assert not any("two frames, fresh fences" in line for line in lines)
        # Run the compositor as the authenticated, non-root seat owner.
        from yde import READY, key
        from ushell2 import open_terminal
        send(vm, b"ushell2")
        vm.expect(READY, timeout=60)
        open_terminal(vm, 1280, 720)
        for k in (*"svga", "minus", *"window", "ret"):
            key(vm, k)
        vm.expect(b"native exit /usr/bin/svga-window status=19712\r\n", timeout=60)
        send(vm, b"")
        vm.expect(prompt, timeout=30)
        send(vm, b"sleep 60 & exit 111")
        tail = vm.expect(b"Usherb halted.\r\n", timeout=45)
        assert "usherb login:" not in tail and "recovery console" not in tail
        assert "Usherb: console stopped" in tail
    # Damage a detached test database. Startup must neither enroll again nor
    # open the development console, even when the expected marker is absent.
    from boot import boot
    with system.open("r+b") as disk:
        disk.seek(-(4 << 20), os.SEEK_END)
        offset = disk.read().index(b"root:$2b$10$")
        disk.seek(offset - (4 << 20), os.SEEK_END)
        disk.write(b"X")
    args = ["-nic", "none"]
    for i, name in enumerate(("Packages", "Home", "Desktop"), 1):
        path = machine / (name + "-flat.vmdk")
        args += ["-drive", f"file={path},format=raw,if=ide,index={i},snapshot=on"]
    with boot(system, video="vmware", iso=None, network=args,
              memory=(machine / "RAM").read_text().strip() + "M") as vm:
        out = vm.expect(b"Usherb halted.\r\n", timeout=90, sensitive=True)
        assert "Invalid account record." in out
        assert all(t not in out for t in ("System installation", "usherb login:",
                                           "recovery console", "root@usherb:"))
    print("Installer rejected invalid credentials, protected secrets and kept UID 1000 after restart")
