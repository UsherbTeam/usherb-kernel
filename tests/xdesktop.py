# SPDX-License-Identifier: GPL-2.0-only
"""Launch X11 programs through the YDE menu and verify their visible pixels."""
import os
import re
import select
import time
from qt import save_frame, until
from u2launcher import card, launcher_active, selected
from windows import controls, crop, pixel
from yde import READY, key, text_samples, font


def _read_console(vm, data):
    while select.select([vm.process.stdout], [], [], 0)[0]:
        part = os.read(vm.process.stdout.fileno(), 8192)
        if not part:
            raise RuntimeError("VM stopped in X11")
        data.extend(part)
        if len(data) > 1024 * 1024:
            raise AssertionError("Excessive X11 diagnostics")


FOLDER_ID = 4294967294  # Local regression identifier, synthetic manifest.
FOLDER_TARGET = "'Board Fixture/bin/board.exe'"
SINGLE_ID = 4294967293
SINGLE_TARGET = "'Single Fixture/Board Game.exe'"


def _appid_samples(start, cy, app):
    # At 1280x720 the confirmation uses a 7x15 scaled subtitle. Verify all
    # ten digits of the request before the test presses Enter.
    bits, glyphs = font()
    samples = []
    for letter in f"AppID {app}":
        width, offset = glyphs[ord(letter)]
        for row in range(15):
            b, t = divmod(row * 19 * 256 // 14, 256)
            for col in range(7):
                a, f = divmod(col * (width - 1) * 256 // 6, 256)
                c = min(a + 1, width - 1)
                def line(y):
                    base = offset + y * width
                    return bits[base+a] * (256-f) + bits[base+c] * f
                alpha = (line(b) * (256-t) + line(min(19, b + 1)) * t) >> 16
                rgb = sum((((0xf0c685 >> shift & 255) * alpha + 27 * (255-alpha))
                           // 255) << shift for shift in (0, 8, 16))
                samples.append((start + col, cy + 4 + row, rgb))
        start += 7
    return samples


def launch(vm, slot, width=1280, height=720, input_test=False, *, folder=False, single=False):
    if input_test and slot != 5:
        raise ValueError("The X11 input test may only run on the isolated X test target")
    if folder and single:
        raise ValueError("Select exactly one approval format")
    approved = folder or single
    transport = "wire" if width == 800 else "shared"
    options = f"USHERB_X11_INPUT_TEST={transport} " if input_test else ""
    if slot == "play":
        if (width, height) != (1280, 720):
            raise ValueError("The offline Steam Play sample uses a 1280x720 desktop")
        if single:
            action = f"run {SINGLE_ID} {SINGLE_TARGET}"
        else:
            action = f"run {FOLDER_ID}" if folder else "demo"
        vm.process.stdin.write(f"steam-game {action}; echo play-window-rc=$?\n".encode())
    else:
        vm.process.stdin.write(f"{options}ushell2 {width}x{height}\n".encode())
    vm.process.stdin.flush()
    vm.expect(READY, timeout=120 if slot == "play" else 60)
    data = bytearray()
    descriptor = (b"X11 Steam Play approved descriptor ready" if approved else
                  b"X11 Steam Play sample descriptor ready")
    client = {4: b"steam", 5: b"xclock", 6: b"shift-lane", 7: b"shift-lane-rt",
              "beacon": b"beacon-lights", "play": b"steam-play"}[slot]

    def wait(label, condition, seconds=25):
        limit = time.monotonic() + seconds
        while time.monotonic() < limit:
            _read_console(vm, data)
            if b"CPU fault" in data or b"User fault" in data or (
                    b"native exit /usr/bin/" + client + b" " in data and label != "normal close"):
                break
            if (slot == "play" and label == "Win32 board" and
                    descriptor not in data):
                time.sleep(.25)
                continue
            w, h, frame = vm.screenshot()
            if (w, h) == (width, height) and condition(frame):
                return frame
            time.sleep(.25)
        if slot in ("play", "beacon"):
            status = re.search(rb"native exit /usr/bin/" + re.escape(client) +
                               rb" status=([0-9]{1,5})\b", data)
            if status:
                print("Win32 launcher wait status", int(status[1]), flush=True)
            steps = (b"X11 isolated game handoff OK", b"X11 anonymous setup refused",
                     b"X11 display", b"X11 mapped window", b"X11 private authority removed")
            print("Win32 handoff, auth, display, mapped, cleanup", [s in data for s in steps], flush=True)
        if slot not in (4, "play"):
            save_frame(vm, "native-" + client.decode() + "-failed")
        raise AssertionError(f"X11 {client.decode()} {label} failed, {len(data)} console bytes")

    base = wait("desktop", lambda frame: launcher_active(frame, width, height))
    key(vm, "f3")
    if slot == "play":
        # Search only for the game entry. Verify the complete selected
        # label before Enter, independently of catalog order and package icons.
        wait("F3 selection", lambda f: selected(f, 0))
        for code in "play":
            key(vm, code)
        left, top, _, h = card(0, width, height)
        start, cy = left + h + h // 4 + 13, top + h // 2
        label = text_samples("steam-play", start, cy - (18 if approved else 10), 0x1b1b1b, 0xdce1f1)
        if approved:
            label += _appid_samples(start, cy, SINGLE_ID if single else FOLDER_ID)
        wait("pending sample", lambda f: selected(f, 0) and
             all(pixel(f, x, y) == color for x, y, color in label))
    elif slot == "beacon":
        # The optional Steam runtime changes the number of preceding games.
        # Only activate the result when its original three-lamp icon matches.
        wait("F3 selection", lambda f: selected(f, 0, width, height))
        for code in "beacon":
            key(vm, code)
        left, top, _, h = card(0, width, height)
        size = min(30, h // 2)
        cx, cy = left + h // 3 + size // 2, top + h // 2
        wait("Beacon Lights catalog", lambda f: selected(f, 0, width, height) and
             all(pixel(f, cx + (i - 1) * (size // 3), cy, width) == color
                 for i, color in enumerate((0xffb938, 0x49dcca, 0x243756))))
    else:
        for row in range(slot + 1):
            if row:
                key(vm, "down")
            wait("F3 selection", lambda f: selected(f, row, width, height))
    key(vm, "ret")
    # Steam checks consume only filtered diagnostic markers after launch.
    # Do not expose a screenshot or input loop for the real account form.
    if slot == 4:
        return data, None, None
    return data, base, wait


def _pointer(vm, width, height, absolute):
    """YDE starts at a fixed desktop position. Keep PS/2 deltas in range."""
    from ushell2 import absolute_axes
    mx, my = width - 80, height - 60
    axes = []
    if absolute and not any(m["current"] and m["absolute"] for m in vm.qmp("query-mice")):
        raise AssertionError("VMMouse is not active in the X11 desktop")

    def move(x, y):
        nonlocal mx, my, axes
        if absolute:
            axes = absolute_axes(x, y, width, height)
            vm.qmp("input-send-event", events=axes)
            mx, my = x, y
        while (mx, my) != (x, y):
            dx = max(-94, min(94, x - mx))
            dy = max(-94, min(94, y - my))
            vm.qmp("input-send-event", events=[
                {"type": "rel", "data": {"axis": "x", "value": dx}},
                {"type": "rel", "data": {"axis": "y", "value": dy}}])
            mx += dx
            my += dy
            time.sleep(.14)

    def click():
        for down in (True, False):
            vm.qmp("input-send-event", events=axes + [
                {"type": "btn", "data": {"button": "left", "down": down}}])
            time.sleep(.15)

    return move, click


def run_input(vm, width, height, *, absolute=False):
    """Drive the isolated X11 target through PS/2 or VMMouse, never Steam."""
    data, _, wait = launch(vm, 5, width, height, input_test=True)
    cw, ch = (640, 480) if width == 800 else (800, 600)
    left, top = (width - cw) // 2, (height - ch) // 2 + 36
    x, y = left + 440 * cw // 800, top + 320 * ch // 600
    wait("input target", lambda f: b"X11 input target ready" in data and
         pixel(f, x - 10, y, width) == 0x22688f, 90)
    for marker in (b"X11 anonymous setup refused", b"X11 pathname peer verified",
                   b"X11 local peer verified", b"X11 stale pipe generations discarded",
                   b"X11 private descriptors closed and authority path validated"):
        if marker not in data:
            raise AssertionError(f"Missing X11 startup check {marker.decode()}")
    print(f"X11 {width}x{height} private display, descriptors and stale input OK", flush=True)
    if b"X11 stale geometry recovery OK" not in data:
        raise AssertionError("Desktop did not recover from a vanished X11 window")
    print(f"X11 {width}x{height} stale geometry recovery OK", flush=True)
    if b"X11 WM_STATE, activation request and focus tracking OK" not in data:
        raise AssertionError("X11 activation was not acknowledged")
    print(f"X11 {width}x{height} root-directed activation and focus OK", flush=True)
    shared = b"X11 shared frame ready" in data
    wire = b"X11 wire frame ready" in data
    if (shared, wire) != (width != 800, width == 800):
        raise AssertionError(f"Unexpected X11 transport flags {shared}/{wire}")
    print("X11 framebuffer transfer", "MIT-SHM" if shared else "GetImage", flush=True)
    move, click = _pointer(vm, width, height, absolute)
    move(x, y)
    wait("cursor", lambda f: pixel(f, x, y, width) == 0x0b0c12 and
         pixel(f, x + 1, y + 2, width) == 0xffffff)
    click()
    wait("XFixes cursor change without movement", lambda f:
         b"X11 click and focus OK" in data and
         all(pixel(f, x + a, y + b, width) == 0x37e1a3 for a, b in
             ((0, 0), (-3, 0), (3, 0), (0, -3), (0, 3))) and
         pixel(f, x + 1, y + 2, width) == 0x22688f and
         pixel(f, x - 3, y - 3, width) == 0x22688f)

    # Keep a physical modifier down until the isolated test client has
    # already observed its release. The intervening menu key belongs to YDE.
    def shift(down):
        vm.qmp("input-send-event", events=[{"type": "key", "data": {
            "down": down, "key": {"type": "qcode", "data": "shift"}}}])

    shift(True)
    try:
        wait("held modifier", lambda f: b"X11 isolated modifier held" in data)
        key(vm, "f3")
        wait("release on focus loss", lambda f:
             b"X11 isolated modifier released on focus loss" in data and
             selected(f, 0, width, height))
        key(vm, "down")
        wait("menu owns keyboard", lambda f: selected(f, 1, width, height))
    finally:
        shift(False)
    key(vm, "f3")
    wait("focus restored", lambda f: pixel(f, x, y, width) == 0x37e1a3)
    key(vm, "q")
    wait("key release and repaint", lambda f: b"X11 key press and release OK" in data and
         pixel(f, x - 10, y, width) == 0x269151 and
         pixel(f, x - 3, y, width) == 0x269151 and
         pixel(f, x, y, width) == 0x0b0c12 and
         pixel(f, x + 1, y + 2, width) == 0xffffff)
    print(f"X11 {width}x{height} XFixes sprite, hotspot and restoration OK", flush=True)
    # The dialog with a 2px border must move inside 800x600, overlap
    # its parent, then remain above it after a click on the parent.
    dx, dy = left + 588 * cw // 800, top + 462 * ch // 600
    wait("dialog placement", lambda f: pixel(f, dx, dy, width) == 0x7351b8)
    click()
    wait("WM_TAKE_FOCUS", lambda f: b"X11 WM_TAKE_FOCUS timestamp and child focus OK" in data)
    key(vm, "q")
    wait("modal child key and stacking", lambda f:
         b"X11 modal keyboard and click suppression OK" in data and
         pixel(f, dx, dy, width) == 0xe9a040)
    if b"X11 UTF-8 input context and child text OK" not in data:
        raise AssertionError("Missing UTF-8 input context after modal focus")
    print(f"X11 {width}x{height} XOpenIM and UTF-8 lookup OK", flush=True)
    print(f"X11 {width}x{height} modal placement, stacking and WM_TAKE_FOCUS OK", flush=True)
    key(vm, "f4", "alt")
    wait("normal close", lambda f: b"native exit /usr/bin/xclock status=0" in data and
         pixel(f, x - 10, y, width) != 0x269151, 40)
    if b"X11 private authority removed" not in data:
        raise AssertionError("Private Xauthority survived normal close")
    if b"X11 close delivered to focused modal only" not in data:
        raise AssertionError("Missing or misdirected WM_DELETE_WINDOW")
    if shared and b"X11 wire frame ready" in data:
        raise AssertionError("MIT-SHM stopped working during the redraw")
    device = "VMMouse" if absolute else "PS/2"
    print(f"X11 {width}x{height} {device} input, focus, recovery and desktop redraw OK", flush=True)


def run_xclock(vm):
    data, base, wait = launch(vm, 5)
    wall = crop(base, 4, 80, 16, 512)

    def shown(f):
        if b"X11 mapped window" not in data or not controls(f, (240, 96), True):
            return False
        client = crop(f, 240, 96, 800, 600)
        return (client.count(b"\x10\x22\x35") > 160000 and
                480000 - client.count(b"\x10\x22\x35") > 500 and
                crop(f, 4, 80, 16, 512) == wall)

    wait("Ubuntu clock pixels", shown, 130)
    save_frame(vm, "native-xclock")
    key(vm, "f4", "alt")
    wait("normal close", lambda f: b"native exit /usr/bin/xclock status=0" in data
         and not controls(f, (240, 96), True), 40)
    print("X11 application window and close OK", flush=True)


def _check_game_display(data, number):
    for marker in (f"X11 display :{number} starting".encode(), b"X11 anonymous setup refused",
                   b"X11 pathname peer verified", b"X11 local peer verified",
                   b"X11 isolated game handoff OK"):
        if marker not in data:
            raise AssertionError(f"Missing game launch check {marker.decode()}")


def _play_board(vm, sample, *, folder=False, single=False):
    """Play only the offline Win32 target via desktop input and visible pixels."""
    data, base, wait = launch(vm, "play" if sample else "beacon", folder=folder, single=single)
    left, top = 240, 96
    lamps = (208, 400, 592)
    wall = crop(base, 4, 80, 16, 512)

    def board(frame, step):
        # The PE draws a 640x384 board centered on an 800x600 private screen.
        # Six logical pixels left is inside both the GDI diamond and the
        # SVGA flat center, and outside the pointer hotspot.
        return (controls(frame, (left, top), True) and crop(frame, 4, 80, 16, 512) == wall
                and pixel(frame, left + 118, top + 156) == 0x0d1b32 and
                all(pixel(frame, left + x - 12, top + 300) ==
                    (0xffb938 if i < step else 0x49dcca if i == step else 0x243756)
                    for i, x in enumerate(lamps)))

    wait("Win32 board", lambda f: b"X11 mapped window" in data and board(f, 0), 240)
    _check_game_display(data, 7 if sample else 6)
    if not sample:
        save_frame(vm, "native-beacon-lights")
    absolute = any(m["current"] and m["absolute"] for m in vm.qmp("query-mice"))
    move, click = _pointer(vm, 1280, 720, absolute)
    for step, x in enumerate(lamps):
        wait(f"Win32 board {step + 1}", lambda f: board(f, step), 60)
        if step == 1:
            # Esc belongs to the launcher. Delivering it to the game would quit.
            key(vm, "f3")
            wait("launcher focus", lambda f: launcher_active(f) and selected(f, 0))
            if sample:
                # The consumed request is absent even while its window is open.
                for code in "play":
                    key(vm, code)
                wait("one-shot request consumed", lambda f: launcher_active(f) and not selected(f, 0))
            key(vm, "esc")
            wait("Win32 focus restored", lambda f: board(f, step))
        move(left + x, top + 300)
        click()
    client = b"steam-play" if sample else b"beacon-lights"
    wait("normal close", lambda f: b"native exit /usr/bin/" + client + b" status=0" in data
         and not controls(f, (left, top), True), 90)
    if sample and (b"Wine GDI DIB PatBlt" in data or b"Beacon Lights Win32 three clicks OK" in data):
        raise AssertionError("Steam Play game output reached the console")
    for marker in (b"X11 application tree stopped", b"X11 private authority removed"):
        if marker not in data:
            raise AssertionError(f"Missing game completion check {marker.decode()}")
    return data


def run_beacon(vm):
    if b"Beacon Lights Win32 three clicks OK" not in _play_board(vm, False):
        raise AssertionError("Missing Beacon Lights completion check")
    print("Beacon Lights Win32 GDI, three desktop clicks, focus and exit OK", flush=True)


def run_play(vm, *, folder=False, single=False):
    """Exercise steam-game demo and its one-shot launch, without a Steam client."""
    old_mode = vm.screenshot()[:2]
    data = _play_board(vm, True, folder=folder, single=single)
    success = b"Usherb Steam Play local game OK" if folder or single else b"Usherb Steam Play sample OK"
    # Enter returns uShell to the waiting sample launcher. Read status from
    # a separate output line, without assuming the root shell's prompt.
    vm.process.stdin.write(b"\n")
    vm.process.stdin.flush()
    deadline = time.monotonic() + 60
    while time.monotonic() < deadline:
        _read_console(vm, data)
        lines = [line.rstrip(b"\r") for line in data.split(b"\n")[:-1]]
        if any(line.startswith(b"play-window-rc=") for line in lines):
            if (b"play-window-rc=0" not in lines or
                    success not in lines):
                raise AssertionError("Steam Play launcher rejected the sample or its status")
            until(vm, "console after Steam Play", any, old_mode)
            print("Steam Play sample, sealed game handoff and console return OK", flush=True)
            return
        time.sleep(.1)
    raise AssertionError("Steam Play sample did not return to the console")


def _fixture_command(vm, cmd, expect=0):
    vm.process.stdin.write(f"{cmd}; echo fixture-rc=$?\n".encode("ascii"))
    vm.process.stdin.flush()
    out = vm.expect(b"tester@usherb:~$ ", timeout=120).splitlines()
    if f"fixture-rc={expect}" not in out:
        raise AssertionError(f"Game fixture expected exit {expect}")
    return out


def run_single(vm):
    """Offer one exact PE by path on a disposable, offline diagnostic image."""
    def command(cmd, expect=0):
        return _fixture_command(vm, cmd, expect)

    def setup(statement):
        return command("desktopuser --steam /usr/bin/python3.12 -I -S -B -c "
                       "'from pathlib import Path; "
                       'src=Path("/usr/lib/usherb/steam-play-tests"); '
                       'p=Path.home()/".local/share/Steam/steamapps/common/Single Fixture"; '
                       'exe=p/"Board Game.exe"; ' + statement + "'")

    # The marker is data on the diagnostic image only. No command-line
    # switch or environment setting reaches the game.
    lines = setup('print((src/"single.sha256").read_text(encoding="ascii"),end="")')
    checks = [line[:64] for line in lines if re.fullmatch(r"[a-f0-9]{64}  single\.exe", line)]
    if lines.count("--single") != 1 or len(checks) != 1:
        raise AssertionError("Missing the diagnostic single-file fixture")
    setup('p.mkdir(parents=True,mode=448); (p/"neighbour.bin").write_bytes(b"not offered")')
    copy = 'exe.write_bytes((src/"single.exe").read_bytes())'
    setup(copy)
    inspected = command(f"steam-game inspect {SINGLE_TARGET}")
    if f"SHA-256 {checks[0]}" not in inspected:
        raise AssertionError("Single PE changed before approval")
    command(f"steam-game allow {SINGLE_ID} {checks[0]}")
    launch_one = f"steam-game run {SINGLE_ID} {SINGLE_TARGET}"
    command(launch_one + " --single", expect=2)
    setup('exe.write_bytes(exe.read_bytes()+b"X")')
    command(launch_one, expect=126)
    setup(copy)
    run_play(vm, single=True)
    command(f"steam-game revoke {SINGLE_ID}")
    command(launch_one, expect=126)
    print("Approved single PE64, no arguments, changed image and revoked approval refused OK", flush=True)


def run_folder(vm):
    """Synthetic appmanifest. No client or credentials. Use a disposable guest Home."""
    def command(cmd, expect=0):
        return _fixture_command(vm, cmd, expect)

    def setup(statement):
        command("desktopuser --steam /usr/bin/python3.12 -I -S -B -c "
                "'from pathlib import Path; p=Path.home()/\".local/share/Steam/steamapps/common/Board Fixture/bin\"; "
                + statement + "'")

    setup('p.mkdir(parents=True,mode=448)')
    setup('(p/"board.exe").write_bytes(Path("/usr/lib/wine/x86_64-windows/folder.exe").read_bytes())')
    board = '(p/"board.bin").write_bytes(b"L R L 3")'
    setup(board)
    setup('(p.parents[2]/"appmanifest_4294967294.acf").write_bytes(bytes.fromhex("22417070537461746522207b2022617070696422202234323934393637323934222022696e7374616c6c646972222022426f61726420466978747572652220224c6173744f776e65722220225052495641544522207d"))')
    entries = command("steam-game list")
    if f"{FOLDER_ID} {FOLDER_TARGET}" not in entries or any("PRIVATE" in line for line in entries):
        raise AssertionError("Unexpected local PE64 library listing")
    def approve():
        lines = command(f"steam-game inspect-folder {FOLDER_TARGET}")
        digests = [s.split()[-1] for s in lines if re.fullmatch("SHA-256 [0-9a-f]{64}", s)]
        if len(digests) != 1:
            raise AssertionError("Missing canonical folder approval digest")
        by_id = command(f"steam-game inspect-folder {FOLDER_ID}")
        if f"SHA-256 {digests[0]}" not in by_id:
            raise AssertionError("AppID lookup and explicit path must identify the same game")
        command(f"steam-game allow-folder {FOLDER_ID} {digests[0]}")
        return digests[0]

    original = approve()
    setup('(p/"board.bin").write_bytes(b"L R L 4")')
    command(f"steam-game run {FOLDER_ID} {FOLDER_TARGET}", expect=126)
    setup(board)
    run_play(vm, folder=True)
    # A separately approved update can only start after reading the exact
    # save written by the previous PE from the same application's S: drive.
    setup('(p/"board.bin").write_bytes(b"LOAD v1")')
    if approve() == original:
        raise AssertionError("Changing a game asset must change its approval digest")
    run_play(vm, folder=True)
    print("Steam Play private S: save loaded after approved game update OK", flush=True)
    # No account state is consumed during any of these transitions.
    print("Approved Steam library fixture, altered asset refused, exact AppID and Win32 folder OK", flush=True)


def run_shift_lane(vm, *, runtime=False):
    data, base, wait = launch(vm, 7 if runtime else 6)
    client = b"shift-lane-rt" if runtime else b"shift-lane"
    wall = crop(base, 4, 80, 16, 512)

    def shown(f, *, overlay, lamp):
        # HUD texture bands, overlay border and the moving car's left tail light.
        return (b"X11 mapped window" in data and controls(f, (240, 96), True)
                and crop(f, 4, 80, 16, 512) == wall
                and pixel(f, 240 + 27, 96 + 22) == 0x2d2d2d
                and pixel(f, 240 + 35, 96 + 22) == 0xffffff
                and (pixel(f, 240 + 150, 96 + 146) == 0x49ffda) == overlay
                and pixel(f, 240 + lamp, 96 + 450) == 0xff4c83)

    wait("Shift Lane title", lambda f: shown(f, overlay=True, lamp=363), 210 if runtime else 115)
    if runtime:
        assert b"Shift Lane inside pressure-vessel as UID 1000" in data
        assert b"D-Bus session OK" in data
    else:
        _check_game_display(data, 4)
    save_frame(vm, "native-" + client.decode())
    key(vm, "spc")
    key(vm, "left")
    wait("Shift Lane steering", lambda f: shown(f, overlay=False, lamp=146), 55)
    key(vm, "spc")
    paused = wait("Shift Lane pause", lambda f: shown(f, overlay=True, lamp=146), 40)
    # A crash also brings up a panel, but its text is red.
    title = crop(paused, 240 + 175, 96 + 168, 450, 30)
    assert title.count(b"\xf3\xee\xff") > 100 and not title.count(b"\xff\x75\x75")
    key(vm, "esc")
    wait("normal close", lambda f: b"native exit /usr/bin/" + client + b" status=0" in data
         and not controls(f, (240, 96), True), 65)
    if runtime:
        assert b"X11 application tree stopped" in data and b"D-Bus session stopped" in data
    else:
        assert b"X11 application tree stopped" in data and b"X11 private authority removed" in data
    print("Shift Lane", "SteamRT" if runtime else "Mesa",
          "X11 window, live steering, pause and exit OK", flush=True)
