# SPDX-License-Identifier: GPL-2.0-only
"""Separate driver/transport regressions from external DNS and HTTPS availability."""
import http.server
import ipaddress
import threading
import time


class Fixture(http.server.BaseHTTPRequestHandler):
    def do_GET(self):
        if self.path not in ("/A", "/B", "/C"):
            self.send_error(404)
            return
        base = ord(self.path[-1])
        block = bytes((base+i) & 255 for i in range(251))
        body = (block * 523)[:131071]
        self.send_response(200)
        self.send_header("Content-Length", str(len(body)))
        self.end_headers()
        self.wfile.write(body)


def user_command(vm, command, result="", timeout=30):
    from accounts import USER, send
    send(vm, command.encode("ascii"))
    output = vm.expect(f"{USER}@usherb:~$ ".encode(), timeout=timeout)
    if "CPU fault vector=" in output or "recovery console" in output:
        raise AssertionError("Guest left the registered account")
    if result and result not in output.splitlines()[1:-1]:
        raise AssertionError(f"{command!r}: missing line {result!r}")
    return output


def await_interface(vm, prefix, *, as_user=False):
    # Reading resolv.conf reports the kernel's current lease. Do not call
    # 'net status' here, as that command explicitly retries configuration.
    deadline = time.monotonic() + 22
    while time.monotonic() < deadline:
        if as_user:
            response = user_command(vm, "cat /etc/resolv.conf")
        else:
            response = vm.run("cat /etc/resolv.conf")
        lines = response.splitlines()[1:-1]
        if any(line.startswith(prefix) for line in lines):
            return
        time.sleep(.5)
    raise AssertionError(f"Network did not reach {prefix!r}")


def desktop_lease(vm, tail):
    """Reproduce the registered user's terminal check over a running Firefox."""
    import re
    from yde import key
    from ushell2 import open_terminal
    key(vm, "f1")
    open_terminal(vm, 1280, 720)
    # Check the result over COM1 without relying on glyph colours or DNS.
    # This is the ordinary desktop Bash and the unprivileged status command.
    for code in "netstatus":
        key(vm, code)
    key(vm, "dot", "shift")
    for code in "/dev/console":
        key(vm, "slash" if code == "/" else code)
    # The reader holds only a rolling tail. Refuse pre-existing evidence.
    lease = re.compile(rb"e1000 [0-9.]+/[0-9]+ gateway [0-9.]+ dns [0-9.]+ DHCP\r?\n")
    if lease.search(tail):
        raise AssertionError("Unexpected status before the terminal command")
    key(vm, "ret")
    deadline = time.monotonic() + 30
    while time.monotonic() < deadline:
        if lease.search(tail):
            key(vm, "esc")
            print("uShell 2 user terminal retained E1000 DHCP with Firefox open", flush=True)
            return
        time.sleep(.2)
    raise AssertionError("Missing DHCP status from the user terminal while Firefox was open")


def test_network(session, build):
    errors = []
    with http.server.ThreadingHTTPServer(("127.0.0.1", 0), Fixture) as server:
        worker = threading.Thread(target=server.serve_forever, daemon=True)
        worker.start()
        try:
            with session(nat=True, unplugged=True) as vm:
                vm.run(f"webcheck --fixture {server.server_port}", "guest parallel TCP OK", timeout=95)
                (build / "tcp-ok").touch()
                vm.qmp("set_link", name="nic0", up=False)
                await_interface(vm, "# Interface offline")
                vm.qmp("set_link", name="nic0", up=True)
                await_interface(vm, "nameserver ")
                vm.run(f"webcheck --fixture {server.server_port}", "guest parallel TCP OK", timeout=95)
                print("E1000 link down, DHCP reconnect and three new transfers OK")
                (build / "reconnect-ok").touch()
        except (RuntimeError, TimeoutError, AssertionError) as error:
            print(repr(error), flush=True)
            errors.append("E1000 TCP")
        finally:
            server.shutdown()
            worker.join()
    try:
        with session(nat=True, as_user=True) as vm:
            user_command(vm, "id -u", "1000")
            status = user_command(vm, "netstatus")
            if not any(line.startswith("e1000 ") and line.endswith(" DHCP")
                       for line in status.splitlines()[1:-1]):
                raise AssertionError("netstatus did not report the DHCP lease")
            dns = user_command(vm, "net dns example.com")
            try:
                ipaddress.IPv4Address(dns.splitlines()[-2])
            except (ValueError, IndexError) as err:
                raise AssertionError("User resolver did not return an IPv4 address") from err
            user_command(vm, "webcheck", "guest HTTPS OK", timeout=95)
            print("Registered user E1000 status, net dns and HTTPS OK")
            (build / "https-ok").touch()
    except (RuntimeError, TimeoutError, AssertionError) as error:
        print(repr(error), flush=True)
        errors.append("external DNS/HTTPS")
    try:
        with session(nat=True) as vm:
            vm.run("desktopuser --lib32 /usr/bin/inet32", "inet32 OK", timeout=90)
            (build / "inet32-ok").touch()
    except (RuntimeError, TimeoutError, AssertionError) as error:
        print(repr(error), flush=True)
        errors.append("i386 DNS/TCP")
    if errors:
        raise AssertionError("Network tests failed: " + ", ".join(errors))
