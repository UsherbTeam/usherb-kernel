# SPDX-License-Identifier: GPL-2.0-only
"""Host regression. Private subprocesses and synthetic bytes, no display or device."""
import errno
import os
from pathlib import Path
import stat
import subprocess
import sys
import time


HERE = Path(__file__).resolve()
PYTHON = [sys.executable, "-I", "-B", "-S", str(HERE)]


def descriptors():
    result = {}
    for fd in range(32):
        try:
            st = os.fstat(fd)
        except OSError as exc:
            assert exc.errno == errno.EBADF
        else:
            result[fd] = st.st_dev, st.st_ino, os.get_inheritable(fd)
    return result


def helper(case):
    assert set(descriptors()) == {0, 1, 2, 5}
    assert os.environ["DISPLAY"] == ":7" and os.environ["XAUTHORITY"] == "synthetic"
    assert "SteamAppId" not in os.environ and "WINEPREFIX" not in os.environ
    assert os.pread(5, 6, 0) == b"sample" and not os.read(5, 1)
    os.close(5)
    if case == "fallback":
        return 77
    if case == "failed":
        return 1
    if case == "timeout":
        time.sleep(20)
    if case == "bad":
        os.write(1, b"?")
        return 77
    os.write(1, b"R")
    if case in ("exception", "hang"):
        time.sleep(20)
    assert os.read(0, 1) == b"x"
    os.write(1, b"y")
    assert not os.read(0, 1)
    return 105 if case in ("escape", "mismatch") else 0


def exercise(case):
    sys.path.insert(0, str(HERE.parents[1] / "examples"))
    import beacon_demo as demo
    sys.path.pop(0)
    demo._HELPER = [*PYTHON, "--helper", case]
    if case == "timeout":
        demo._READY_MS = 50
    if case == "hang":
        demo._FINISH = 0.1
    old = descriptors()
    assert set(old) == {0, 1, 2}
    with demo.channel(None):
        assert descriptors() == old
    os.environ.update(DISPLAY=":7", XAUTHORITY="synthetic", WINEPREFIX="synthetic",
                      SteamAppId="12" if case == "foreign" else "0")
    original = [*demo._DEMO]
    if case == "wrong":
        original[-1] = "--window"
    if case == "display":
        os.environ["DISPLAY"] = ":6"
    sys.argv = original

    fd = os.memfd_create("sample")
    os.write(fd, b"sample")
    os.dup2(fd, 5, inheritable=False)
    os.dup2(fd, 13, inheritable=True)  # may not enter the helper
    os.close(fd)
    outcome = None
    if case == "inherited":
        os.set_inheritable(5, True)
    with os.fdopen(5, "rb") as proof:
        try:
            with demo.channel(proof):
                assert proof.closed and 5 not in descriptors()
                if case == "fallback":
                    assert sys.argv is original
                    assert descriptors()[0] == old[0] and descriptors()[1] == old[1]
                    raise SystemExit(89)
                assert sys.argv == [*original[:-1], "--play-svga"]
                assert all(stat.S_ISFIFO(os.fstat(i).st_mode) for i in (0, 1))
                assert all(not flags[-1] for n, flags in descriptors().items() if n > 2 and n != 13)
                if case == "exception":
                    raise RuntimeError("interrupted")
                if case != "hang":
                    os.write(1, b"x")
                    assert os.read(0, 1) == b"y"
                raise SystemExit(105 if case == "escape" else 89)
        except SystemExit as exc:
            outcome = exc.code
        except RuntimeError as exc:
            assert str(exc) == "interrupted"
            outcome = "interrupted"
        except subprocess.TimeoutExpired:
            outcome = "timeout"
        except ValueError:
            outcome = "error"
    os.close(13)
    expected = {"success": 89, "escape": 105, "fallback": 89,
                "exception": "interrupted", "hang": "timeout"}
    assert outcome == expected.get(case, "error"), (case, outcome)
    assert sys.argv is original and descriptors() == old
    try:
        os.waitpid(-1, os.WNOHANG)
    except ChildProcessError:
        pass
    else:
        raise AssertionError("renderer left running or unreaped")


if __name__ == "__main__":
    if sys.argv[1:2] == ["--helper"]:
        sys.exit(helper(sys.argv[2]))
    if sys.argv[1:2] == ["--case"]:
        exercise(sys.argv[2])
    else:
        for name in ("success", "escape", "fallback", "foreign", "wrong", "failed",
                     "bad", "timeout", "mismatch", "exception", "hang", "display", "inherited"):
            subprocess.run([*PYTHON, "--case", name], env={"LC_ALL": "C"},
                           stdin=subprocess.DEVNULL, stdout=subprocess.DEVNULL,
                           check=True, timeout=15)
        print("Beacon Lights private Steam Play channel checks OK")
