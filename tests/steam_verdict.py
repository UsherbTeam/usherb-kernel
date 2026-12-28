# SPDX-License-Identifier: GPL-2.0-only
"""Regression checks for the Steam observer. No accounts or user input."""
from native import steam_outcome, steam_issue


def check():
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
    print("Steam observer requires a live client and two matched desktop frames")


if __name__ == "__main__":
    check()
