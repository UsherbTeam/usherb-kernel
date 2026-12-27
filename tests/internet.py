# SPDX-License-Identifier: GPL-2.0-only
"""Separate driver/transport regressions from external DNS and HTTPS availability."""
import http.server
import threading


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


def test_network(session, build):
    errors = []
    with http.server.ThreadingHTTPServer(("127.0.0.1", 0), Fixture) as server:
        worker = threading.Thread(target=server.serve_forever, daemon=True)
        worker.start()
        try:
            with session(nat=True) as vm:
                vm.run("cat /etc/resolv.conf")
                vm.run(f"webcheck --fixture {server.server_port}", "guest parallel TCP OK", timeout=95)
                (build / "tcp-ok").touch()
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
