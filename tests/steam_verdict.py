# SPDX-License-Identifier: GPL-2.0-only
"""Regression checks for the Steam observer. No accounts or user input."""
from pathlib import Path
import subprocess
from tempfile import TemporaryDirectory

from unittest.mock import patch
from native import (SteamCM, browser_shutdown_issue, exhausted_webhelper, shutdown_faults,
                    steam_issue, steam_outcome, steam_socket_counts)
from steam_hover import SteamHover


def check_motion():
    # Feed only categorical records. No client window, pixels or account.
    class Mouse:
        def qmp(self, command, *, events):
            assert command == "input-send-event" and len(events) == 2
            for event, axis in zip(events, "xy"):
                assert event["type"] == "rel" and event["data"]["axis"] == axis
                assert abs(event["data"]["value"]) <= 94

    log = bytearray()

    def feed(target, shade, seq, focus=1, shown=True):
        if shown:
            log.extend(f"YDE Steam frame {seq}\r\n".encode())
        log.extend(f"X11 Steam interaction 240 180 250 {target} {shade} {focus} {seq} 4\r\n".encode())
        return state.observe(vm, log)

    with patch("steam_hover.time.sleep"):
        vm, state = Mouse(), SteamHover()
        assert not feed(0, 0, 2)
        assert not feed(3, 0, 2)
        assert not feed(1, 0, 4)
        assert not feed(1, 1, 6, focus=0)
        assert not feed(1, 1, 8, shown=False)
        assert not feed(1, 1, 2)
        assert state.responses == 1
        assert not feed(1, 1, 10)
        assert not feed(3, 0, 12)
        assert not feed(2, 2, 14)
        assert feed(3, 0, 16)
        assert state.responses == state.routes == 31
        class AbsoluteMouse:
            def __init__(self):
                self.coords = []

            def qmp(self, command, *, events=None):
                if command == "query-mice":
                    return [{"current": True, "absolute": True}]
                assert command == "input-send-event" and len(events) == 2
                assert [e["type"] for e in events] == ["abs", "abs"]
                assert [e["data"]["axis"] for e in events] == ["x", "y"]
                self.coords.append(tuple(round(e["data"]["value"] * n / 32767)
                                         for e, n in zip(events, (2559, 1439))))

        log.clear()
        vm, state = AbsoluteMouse(), SteamHover(qhd=True)
        assert not feed(0, 0, 2)
        for i, t in enumerate(state.order):
            assert feed(t, 0 if t == 3 else t, 4 + 2*i) == (i == 4)
        assert state.responses == state.routes == 31
        assert vm.coords == [(1120, 584), (1120, 636), (1120, 584), (1120, 706), (1120, 584)]
        vm = Mouse()
        # A persistent highlight must never count as a reversible change.
        with patch("steam_hover.time.monotonic", return_value=0) as clock:
            log.clear()
            state = SteamHover()
            assert not feed(0, 2, 2)
            for i, t in enumerate(state.order):
                clock.return_value = 8 * i
                assert not feed(t, 2, 2)
                clock.return_value += 3
                assert not feed(t, 2, 2)
                clock.return_value += 5
                assert feed(t, 2, 2) == (i == 4)
            assert state.routes == 31 and not state.responses


def check():
    check_motion()
    cm = SteamCM()
    records = ["GetCMListForConnect -- got 2 WebSocket CMs", "PingWebSocketCM()",
               "Websocket connection from: local", "ConnectionCompleted() (local UI)"]
    assert cm.observe(records) == {"directory": 1, "probe": 1}
    records.append("ConnectionCompleted() (private, WebSocket)")
    assert cm.observe(records) == {"completed": 1}
    assert cm.observe(records) == {}
    records.extend(["ConnectFailed('Connection Failed')", "ConnectionDisconnected() 'OK'"])
    assert cm.observe(records) == {"failed": 1, "disconnected": 1}
    assert cm.observe(records[4:]) is None
    fatal = "D-Bus connection was disconnected. Aborting."
    assert browser_shutdown_issue(f"[12:65:FATAL:bus.cc(1246)] {fatal} user-data") == (
        "Chromium FATAL D-Bus disconnected at bus.cc line 1246")
    assert browser_shutdown_issue(f"[FATAL:dbus/bus.cc:1248] {fatal}") == (
        "Chromium FATAL D-Bus disconnected at bus.cc line 1248")
    assert not browser_shutdown_issue(f"[ERROR:bus.cc(1246)] {fatal}")
    assert not browser_shutdown_issue("[FATAL:bus.cc:1246] unclassified")
    assert not browser_shutdown_issue(f"[FATAL:private.cc:1246] {fatal}")
    helper = (70, 0x7ff7, 0, 5)
    size = (4 << 12) | (26 << 6) | 46
    exhausted = (70, 0x7f1c, -28, size)
    stalled = [helper] + [exhausted] * 8
    assert exhausted_webhelper(stalled) and not exhausted_webhelper(stalled[:-1])
    assert not exhausted_webhelper(stalled[1:])  # unrelated process
    assert not exhausted_webhelper(stalled + [(70, 0x7ff6, 0, 0)])
    assert not exhausted_webhelper(stalled + [(70, 0x7f1c, 0, size)])
    assert not exhausted_webhelper([helper] + [(70, 0x7f1c, -28, 4 << 12)] * 8)
    assert shutdown_faults(bytearray(
        b"User fault vector=0x0000000000000003 pid=0x000000000000006c "
        b"program=/private/steamwebhelper error=0x0000000000000000 rip=0x1234\r\n"
        b"User fault vector=0x000000000000000e pid=0x0000000000000009 "
        b"program=/unknown/private error=0x0000000000000004\r\n"
        b"CPU fault vector=0x000000000000000d error=0x0000000000000001\r\n")) == [
            ("User", 3, 108, "steamwebhelper", 0), ("User", 14, 9, "other", 4),
            ("CPU", 13, 0, "other", 1)]
    with TemporaryDirectory() as tmp:
        binary = Path(tmp) / "steam-bands"
        subprocess.run(["cc", "-Wall", "-Wextra", "-Werror", "-O2",
                        Path(__file__).with_name("steam_bands.c"), "-o", binary], check=True)
        subprocess.run([binary], check=True)
    stages = list(enumerate((10, 4, 2, 3, 1, 5), 1))

    def marker(n, shown=None):
        return (f"X11 Steam sign-in title and painted window 630x400 frame {n}\r\n"
                f"YDE Steam frame {n if shown is None else shown}\r\n").encode()

    ok = marker(8) + marker(10)
    assert steam_outcome(stages, {}, ok) == (True, True, True)
    assert steam_outcome(stages[:-1], {}, ok) == (True, False, False)
    assert steam_outcome(stages[1:], {}, ok) == (False, False, False)
    for pid in (5, 6):
        assert steam_outcome(stages, {pid: 0}, ok) == (True, True, False)
    for incomplete in (b"X11 mapped window 400x129\n", b"X11 Steam candidate 700x440 title 1 geometry 0\n",
                       marker(8), marker(8)*3, marker(8, 10) + marker(12, 14),
                       marker(7) + marker(9), ok + b"X11 launcher wait status 256\n",
                       ok + b"native exit /usr/bin/steam status=0\n"):
        assert steam_outcome(stages, {}, incomplete) == (True, True, False)
    assert steam_issue("steamwebhelper[5]: https://invalid.example/account") is None
    assert steam_issue("Timed out waiting for webhelper init, secret") == "Timed out waiting for webhelper init"
    err = "Failed to connect to the bus"
    assert steam_issue(err + ": /var/run/dbus/system_bus_socket: private") == err + " (system)"
    assert steam_issue(err + ": unix:abstract=usherb-secret") == err + " (desktop session)"
    assert steam_issue(err + ": missing credentials") == err + " (unknown)"

    def inspection(*parts):
        return ["GetIPCConnectionDetails: " + p for p in parts]

    query = inspection("/usr/sbin/lsof -P -F upnR -i TCP@127.0.0.1:20123")
    first = inspection("p12", "R11", "u1000", "nlocalhost:4321->localhost:20123")
    second = inspection("p23", "R12", "u1000", "n127.0.0.1:20123->127.0.0.1:4321")
    assert steam_issue("WaitingForCredentials - OK [redacted]") == "WaitingForCredentials - OK"
    libexec = inspection("/usr/libexec/lsof -P -F upnR -i TCP@127.0.0.1:20123")
    assert steam_socket_counts(libexec + first[:3] + inspection("f72") + first[3:] + second) == (1, 1)
    assert steam_socket_counts(query + first + second) == (1, 1)
    assert steam_socket_counts(query + first + first) == (1, 0)
    assert steam_socket_counts(query + first + query + second) == (2, 0)
    assert steam_socket_counts(second + first) == (0, 0)
    assert steam_socket_counts(query + first + second[1:]) == (1, 0)
    assert steam_socket_counts(query + first + second[:2] + second[3:]) == (1, 0)
    print("Steam observer requires a live client and two matched desktop frames")


if __name__ == "__main__":
    check()
