# SPDX-License-Identifier: GPL-2.0-only
"""Separate driver/transport regressions from external DNS and HTTPS availability."""
import http.server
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


def await_interface(vm, prefix, *, as_user=False):
    # Reading resolv.conf reports the kernel's current lease. Do not call
    # 'net status' here, as that command explicitly retries configuration.
    deadline = time.monotonic() + 22
    while time.monotonic() < deadline:
        if as_user:
            from accounts import USER, send
            send(vm, b"cat /etc/resolv.conf")
            response = vm.expect(f"{USER}@usherb:~$ ".encode())
        else:
            response = vm.run("cat /etc/resolv.conf")
        lines = response.splitlines()[1:-1]
        if any(line.startswith(prefix) for line in lines):
            return
        time.sleep(.5)
    raise AssertionError(f"Network did not reach {prefix!r}")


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
        with session(nat=True) as vm:
            vm.run("webcheck", "guest HTTPS OK", timeout=95)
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
