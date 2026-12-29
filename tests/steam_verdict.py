# SPDX-License-Identifier: GPL-2.0-only
"""Regression checks for the Steam observer. No accounts or user input."""
from pathlib import Path
import subprocess
from tempfile import TemporaryDirectory

from native import steam_outcome, steam_issue, steam_socket_counts


def check():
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
