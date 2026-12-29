# SPDX-License-Identifier: GPL-2.0-only
"""Mouse-only observation in a disposable, unregistered Steam client."""
import re
import time

# X11 uses an 800x600 surface. The desktop is explicitly launched at
# 1280x720, with the pointer at (1200, 660) and content at (240, 96).
_REPORT = re.compile(rb"^X11 Steam interaction ([0-9]{1,3}) ([0-9]{1,3}) ([0-9]{1,3}) "
                     rb"([0-3]) ([0-3]) ([01]) ([0-9]{1,10}) ([0-9]{1,20})\r?$", re.M)
_SHOWN = re.compile(rb"^YDE Steam frame ([0-9]{1,10})\r?$", re.M)


def move(vm, pos, destination):
    """Only PS/2 relative motion, never a button, key or clipboard event."""
    x, y = pos
    while (x, y) != destination:
        dx = max(-94, min(94, destination[0] - x))
        dy = max(-94, min(94, destination[1] - y))
        vm.qmp("input-send-event", events=[
            {"type": "rel", "data": {"axis": "x", "value": dx}},
            {"type": "rel", "data": {"axis": "y", "value": dy}}])
        x += dx
        y += dy
        time.sleep(.14)
    return destination


class SteamHover:
    """Require each field to change and change back in presented frames."""
    # 3 is empty space above the inputs. The gap between inputs can
    # itself be part of a control. 1 and 2 are the empty fields.
    order = (3, 1, 3, 2, 3)

    def __init__(self):
        self.pos = (1200, 660)
        self.field = None
        self.step = self.offset = self.routes = self.responses = 0
        self.last = None
        self.until = None
        self.reason = "awaiting presentation"
        self.last_state = None
        self.arrived = None
        self.nudged = False
        self.states = [[] for _ in self.order]
        self.cursors = {0: 0}

    def observe(self, vm, log):
        now = time.monotonic()
        if self.until is None:
            self.until = now + 50
        if now >= self.until or self.step == len(self.order):
            return True
        matches = _REPORT.findall(log, self.offset)
        if not matches:
            return False
        x, y1, y2, target, shade, focused, seq, cursor = map(int, matches[-1])
        shown = str(seq).encode() in _SHOWN.findall(log)
        self.last_state = target, shade, focused, int(shown)
        neutral = y1 - 3 * (y2 - y1) // 4
        if not (0 < x < 794 and 6 < neutral < y1 < y2 < 600 and y2 - y1 >= 32):
            self.reason = "invalid field geometry"
            return True
        if self.field is not None and self.field != (x, y1, y2):
            self.reason = "window moved"
            return True  # Never follow an unexpected window move.
        if not focused or not seq or seq % 2 or not shown:
            self.reason = "focus" if not focused else "presentation"
            return False
        if self.field is not None:
            if target != self.order[self.step]:
                self.reason = "pointer routing"
                return False
            self.routes |= 1 << self.step
            if self.arrived is None:
                self.arrived = now
            state = (shade, self.cursors.setdefault(cursor, len(self.cursors)))
            history = self.states[self.step]
            if len(history) < 6 and (not history or history[-1] != state):
                history.append(state)
            matches = shade == (0 if target == 3 else target)
            if matches and seq != self.last:
                self.responses |= 1 << self.step
            else:
                self.reason = "unchanged frame" if matches else "hover state"
                if not self.nudged and now - self.arrived >= 2:
                    # Motion within the same destination lets the client
                    # process a separate motion after an EnterNotify.
                    self.nudged = True
                    self.offset = len(log)
                    self.pos = move(vm, self.pos, (self.pos[0] + 4, self.pos[1]))
                    return False
                if now - self.arrived < 7:
                    return False
                # Preserve the failed bit. Still check the other target.
            self.last = seq
            self.arrived = None
            self.nudged = False
            self.step += 1
            if self.step == len(self.order):
                return True
        self.field = x, y1, y2
        y = (y1, y2, neutral)[self.order[self.step] - 1]
        self.reason = "waiting for pointer feedback"
        self.offset = len(log)
        self.pos = move(vm, self.pos, (240 + x, 96 + y))
        return False

    def summary(self):
        print("Steam focused mouse targets seen", self.routes.bit_count(),
              "matching field states presented", self.responses.bit_count(),
              "of", len(self.order))
        print("Steam mouse states (field highlight, anonymous cursor index)", self.states)
        print("Steam both fields changed and restored:", self.responses == 31)
        if self.step != len(self.order):
            print("Steam mouse stopped at step", self.step + 1, self.reason,
                  "(target, shade, focus, shown)", self.last_state)
