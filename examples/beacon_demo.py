# SPDX-License-Identifier: GPL-2.0-only
"""Private board channel for the built-in Steam Play demo, AppID zero."""
from contextlib import contextmanager, ExitStack
import fcntl
import os
import select
import stat
import subprocess
import sys


_HELPER = ("/usr/bin/winegditest", "--serve-demo")
_DEMO = ["/usr/lib/usherb/proton11/proton", "runinprefix", r"G:\game.exe", "--play"]
_READY_MS = 15000
_FINISH = 8


def _start(proof):
    # Keep the sealed read-only image across setup only. Nothing else,
    # including the prefix lock or the original image, goes to Wine.
    if (sys.argv != _DEMO or proof.fileno() != 5 or os.get_inheritable(5) or
            os.environ.get("DISPLAY") != ":7" or not os.environ.get("XAUTHORITY") or
            os.environ.get("SteamAppId") not in (None, "0")):
        raise ValueError("Invalid built-in game handoff")
    for target in (0, 1):
        info = os.fstat(target)
        if not stat.S_ISCHR(info.st_mode) or info.st_rdev != os.makedev(1, 3):
            raise ValueError("Unexpected game standard streams")
    env = dict(DISPLAY=":7", XAUTHORITY=os.environ["XAUTHORITY"], HOME="/home/games",
               TMPDIR="/tmp/games", LC_ALL="C")
    return subprocess.Popen(_HELPER, env=env, stdin=subprocess.PIPE, stdout=subprocess.PIPE,
                            stderr=subprocess.DEVNULL, bufsize=0, close_fds=True, pass_fds=(5,))


def _bind(stack, source, target):
    # The originals are private null descriptors. Restore them before
    # waiting for the transcript checker, including on partial setup.
    saved = fcntl.fcntl(target, fcntl.F_DUPFD_CLOEXEC, 6)
    stack.callback(os.close, saved)
    stack.callback(os.dup2, saved, target, inheritable=os.get_inheritable(target))
    os.dup2(source.fileno(), target)
    source.close()


@contextmanager
def channel(proof):
    """Call strictly between the two Wine server waits, around runinprefix."""
    if proof is None:
        yield
        return
    child = _start(proof)
    try:
        proof.close()
        poll = select.poll()
        poll.register(child.stdout, select.POLLIN)
        if not poll.poll(_READY_MS):
            raise ValueError("Built-in game renderer probe timed out")
        ready = child.stdout.read(1)
        if not ready and child.wait(timeout=_FINISH) == 77:
            # Unsupported before any board was requested. Keep the
            # original argv and descriptors for the ordinary GDI game.
            child.stdout.close()
            child.stdin.close()
            yield
            return
        if ready != b"R":
            raise ValueError("Built-in game renderer unavailable")

        try:
            with ExitStack() as stack:
                _bind(stack, child.stdout, 0)
                _bind(stack, child.stdin, 1)
                stack.callback(setattr, sys, "argv", sys.argv)
                sys.argv = [*sys.argv[:-1], "--play-svga"]
                yield
        except SystemExit as result:
            # Independent checks. Require both the Valve exit status
            # and the exact device, visible frames and PE transcript.
            if (result.code, child.wait(timeout=_FINISH)) not in ((89, 0), (105, 105)):
                raise ValueError("Built-in game renderer status mismatch") from None
            raise
        raise ValueError("Missing built-in game status")
    finally:
        child.stdin.close()
        child.stdout.close()
        if child.poll() is None:
            child.kill()
        child.wait()
