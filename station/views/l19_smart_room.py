"""
l19_smart_room.py - the station's view of the SMART ROOM CONTROLLER
(projects2026_arm/Smart_Room_Controller).  The board decides, the PC draws:

    $ROOM,<real ms>,<room s of day>,<speed>,<motion>,<occupied>,<quiet s>,
          <lamp>,<lamp mode>,<air>,<ac>,<alarm>,<vac>,<cleaned s>,<run s>,<clean at>   9 Hz
    $CFG,<lamp min>,<empty min>,<clean at>,<clean min>,<wait min>,<aq on>,
         <aq off>,<aq alarm>,<ac min>,<ac mode>,<runs>,<stops>,<ac switches>             1 Hz
    $SYS,<ms>,<idle per mille>,<switches>,<i2c errors>,<oled bytes>,<feeds>              1 Hz
    $CPU,<per mille for each task: input app telem display health shell idle>,
         <gas raw 0..1000>,<gas clean-air baseline>                                     1 Hz
    [HH:MM text]   the board's event log, one plain line each

LEFT - the room from above, animated at the station's 30 frames a second:
  * daylight through the window follows the ROOM clock (night, dawn, day,
    dusk); the ceiling lamp fades the whole room up when the board turns it on
  * a person walks while the PIR sees motion, and sits on the sofa while the
    room is still occupied; the PIR's cone ripples on every detection
  * the AC blows cool air while its relay is on; haze thickens with the air
    index; the alarm pulses the walls red
  * the vacuum robot drives its lanes, leaving a freshly cleaned trail, and
    freezes with a red ring when someone walks in (the safety stop)
RIGHT - one card per device, the room's day as a timeline, the air for the
last minute, the board's own event log and its health (CPU per task).

Keys (click the picture first): s = someone moves (hold), a = lamp button,
b = vacuum button, 1..5 = the air (overrides the gas sensor), ? = key list.

Is the air bad?  The AIR QUALITY card says it in one word, the same word the
board's OLED shows: OK (below the AC's off threshold), FAIR (between the two:
the AC keeps what it has), BAD (the AC turns on), ALARM (red LED, beeps), or
SENSOR FAULT.  BAD and ALARM also light a pill in the header.

When does the robot clean?  The SET TIME button on the vacuum card opens a
small window: pick the start time and the length, press Save, and the station
sends the board's own shell command (`clean HH:MM N`, `clean now`,
`clean off`).  The window says "board confirmed" only when the board's next
$CFG frame carries the new plan - the board decides, the station asks.

A Tk canvas has neither clipping nor transparency, so: the room is drawn
inside-out (contents, then walls and a background frame on top), and
"light" and "haze" are colour arithmetic - every colour in the room passes
through shade(), which mixes it towards night, smoke or lamplight.
"""

import math
import time
import tkinter as tk
from collections import deque

from .base import View, num

# ---- palette ----------------------------------------------------------------
BG = "#0e1217"
CARD = "#161d25"
CARD_HI = "#1d2630"
EDGE = "#26313d"
FG = "#e6edf3"
DIM = "#7d8a97"
FAINT = "#3a4654"
GOOD = "#7ee08a"
WARN = "#ffc15e"
HOT = "#ff9150"
BAD = "#ff6b6b"
COOL = "#6cc8ff"
LAMP_C = "#ffd36e"
VAC_C = "#8be9c8"
PEOPLE_C = "#c79bff"

NIGHT = "#0b1020"
SMOKE = "#8f8579"
WARM = "#ffdca0"

VAC_NAMES = ["DOCKED", "WAITING", "CLEANING", "PAUSED"]
VAC_COLS = [DIM, WARN, VAC_C, BAD]
LAMP_MODES = ["auto - follows the motion sensor", "manual ON (button A)", "manual OFF (button A)"]
AC_MODES = ["auto", "forced on", "forced off"]
TASKS = ["input", "app", "telem", "display", "health", "shell", "idle"]
LANES = 7


def mix(a, b, k):
    """Colour a -> b, k in 0..1."""
    k = max(0.0, min(1.0, k))
    a = [int(a[i:i + 2], 16) for i in (1, 3, 5)]
    b = [int(b[i:i + 2], 16) for i in (1, 3, 5)]
    return "#%02x%02x%02x" % tuple(int(x + (y - x) * k) for x, y in zip(a, b))


def clamp(x, lo=0.0, hi=1.0):
    return lo if x < lo else hi if x > hi else x


def hhmm(minute):
    minute = int(minute) % 1440
    return f"{minute // 60:02d}:{minute % 60:02d}"


def rrect(c, x0, y0, x1, y1, r, **kw):
    """A rounded rectangle (a smoothed polygon)."""
    r = max(0.0, min(r, (x1 - x0) / 2, (y1 - y0) / 2))
    pts = [x0 + r, y0, x1 - r, y0, x1, y0, x1, y0 + r, x1, y1 - r, x1, y1,
           x1 - r, y1, x0 + r, y1, x0, y1, x0, y1 - r, x0, y0 + r, x0, y0]
    return c.create_polygon(pts, smooth=True, **kw)


def ellipse_pts(cx, cy, rx, ry, ang, n=14):
    ca, sa = math.cos(ang), math.sin(ang)
    pts = []
    for i in range(n):
        t = 2 * math.pi * i / n
        x, y = rx * math.cos(t), ry * math.sin(t)
        pts += [cx + x * ca - y * sa, cy + x * sa + y * ca]
    return pts


class SmartRoom(View):
    name = "smartroom"
    title = "Smart Room Controller"
    frames = ("ROOM", "CFG", "SYS", "CPU")
    layout = "view"
    help = ("click here, then:  s = someone moves (hold)   a = lamp   b = vacuum   1-5 = air"
            "      shell: status  clean now  speed 600  aq cal")

    def __init__(self, canvas, station):
        super().__init__(canvas, station)
        self.room = None
        self.room_t = None
        self.cfg = None
        self.sys = None
        self.feeds_rate = None
        self.cpu = None
        self.events = deque(maxlen=8)
        self.air_hist = deque()                      # (t, air)
        self.day = {k: [0] * 1440 for k in ("occ", "lamp", "ac", "vac")}
        self.last_min = None
        self.light = 0.0                             # the lamp, faded
        self.ripples = deque()                       # PIR detections: start times
        self.prev_motion = 0
        self.stop_pos = None                         # where the robot froze
        self.last_vac_pos = None
        self._bubbles = []                           # drawn last, over the room
        self._cw = 200
        # Clickable areas on the canvas, rebuilt every frame: name -> (x0, y0, x1, y1).
        # The canvas is cleared 30 times a second, so clicks are matched by
        # position rather than bound to items that live for one frame.
        self._buttons = {}
        self._hover = None
        self._dlg = None                             # the schedule window, when open
        self.sent = None                             # what the station last asked the board
        canvas.bind("<Button-1>", self._click, add="+")
        canvas.bind("<Motion>", self._motion, add="+")

    # ---- frames ---------------------------------------------------------------
    def frame(self, name, f, t):
        v = [num(x) for x in f]
        if any(x is None for x in v):
            return
        if name == "ROOM" and len(v) >= 15:
            keys = ("ms", "tod", "speed", "motion", "occ", "quiet", "lamp", "lmode", "air",
                    "ac", "alarm", "vac", "done", "len", "at")
            self.room = dict(zip(keys, v))
            self.room_t = t
            r = self.room
            if r["motion"] and not self.prev_motion:
                self.ripples.append(t)
            self.prev_motion = r["motion"]
            self.air_hist.append((t, max(0, r["air"])))
            while self.air_hist and self.air_hist[0][0] < t - 60:
                self.air_hist.popleft()
            self._timeline(r)
        elif name == "CFG" and len(v) >= 13:
            # the last three (firmware with the room air model): model on/off,
            # the AC's cleaning per room minute, and the sensor's own reading
            keys = ("lamp_min", "empty", "at", "clean", "wait", "on", "off", "alarm", "acmin",
                    "acmode", "runs", "stops", "acsw", "airsim", "acclean", "sensor")
            self.cfg = dict(zip(keys, v))
        elif name == "SYS" and len(v) >= 6:
            if self.sys and v[0] > self.sys[0]:
                self.feeds_rate = (v[5] - self.sys[5]) * 1000.0 / (v[0] - self.sys[0])
            self.sys = v
        elif name == "CPU" and len(v) >= 7:
            self.cpu = v

    def _timeline(self, r):
        m = int(r["tod"] // 60) % 1440
        state = {"occ": r["occ"], "lamp": r["lamp"], "ac": r["ac"], "vac": 1 if r["vac"] == 2 else 0}
        if self.last_min is not None:
            gap = (m - self.last_min) % 1440
            if 0 < gap <= 240:                           # fast clock: fill what it skipped
                for k in range(1, gap):
                    for key, val in state.items():
                        self.day[key][(self.last_min + k) % 1440] = val
        for key, val in state.items():
            self.day[key][m] = val
        self.last_min = m

    def text(self, line):
        s = line.strip()
        if s.startswith("[") and s.endswith("]") and len(s) > 8:
            self.events.appendleft(" ".join(s[1:-1].split()))
        elif s.startswith("health:"):
            self.events.appendleft(s)

    def _cfg(self, key, default):
        return self.cfg[key] if self.cfg else default

    def air_verdict(self, air):
        """(word, colour, what it means) - the board's own words (app_air_word)."""
        off_t, on_t, al = self._cfg("off", 450), self._cfg("on", 600), self._cfg("alarm", 850)
        if air < 0:
            return "SENSOR FAULT", BAD, "no reading: AC on (fail-safe)"
        if air < off_t:
            return "OK", GOOD, "clean - AC not needed"
        if air < on_t:
            return "FAIR", WARN, f"AC turns on at {on_t}"
        if air < al:
            return "BAD", HOT, f"AC on until air <= {off_t}"
        return "ALARM", BAD, "alarm: red LED + beeps"

    # ---- clicks ---------------------------------------------------------------
    def _hit(self, x, y):
        for name, (x0, y0, x1, y1) in self._buttons.items():
            if x0 <= x <= x1 and y0 <= y <= y1:
                return name
        return None

    def _motion(self, e):
        hit = self._hit(e.x, e.y)
        if hit != self._hover:
            self._hover = hit
            self.c.configure(cursor="hand2" if hit else "")

    def _click(self, e):
        if self._hit(e.x, e.y) == "vac_set":
            self.open_schedule()

    def open_schedule(self):
        if self._dlg is not None and self._dlg.alive():
            self._dlg.t.lift()
            self._dlg.t.focus_force()
            return
        self._dlg = ScheduleDialog(self)

    def send(self, line, kind, expect=None):
        """A shell command to the board; `expect` is what confirms it."""
        self.station.send_line(line)
        say = getattr(self.station, "_say", None)
        if say:
            say("me", f"> {line}")
        self.sent = {"line": line, "kind": kind, "expect": expect, "t": time.monotonic(), "ok": False}

    def sent_state(self):
        """'' (nothing pending), 'wait', 'ok' or 'lost' for the last command sent."""
        s = self.sent
        if not s:
            return ""
        if not s["ok"]:
            exp = s["expect"]
            if exp and self.cfg and all(self.cfg.get(k) == v for k, v in exp.items()):
                s["ok"] = True
            elif s["kind"] == "now" and self.room and self.room["vac"] in (1, 2):
                s["ok"] = True
        if s["ok"]:
            return "ok"
        return "wait" if time.monotonic() - s["t"] < 3.0 else "lost"

    # ---- the frame ------------------------------------------------------------
    def draw(self):
        c, w, h = self.c, self.w, self.h
        c.delete("all")
        c.configure(bg=BG)
        self._buttons = {}
        if self.room is None:
            c.create_text(w / 2, h / 2 - 20, fill=FG, font=self.fnt(20, True), text="SMART ROOM")
            c.create_text(w / 2, h / 2 + 16, fill=DIM, font=self.fnt(12),
                          text="waiting for the board ...  start the Wokwi simulation  (quiet?  type loud)")
            return
        now = time.monotonic()
        r = self.room
        target = 1.0 if r["lamp"] else 0.0
        self.light += (target - self.light) * 0.12
        top = int(h * 0.085)
        lw = int(w * 0.56)
        self._room(16, top, lw - 30, h - top - 34, now)
        self._header(16, 8, w - 32, top - 14, now)
        self._panel(lw, top, w - lw - 14, h - top - 34, now)
        c.create_text(16, h - 10, anchor="sw", fill=DIM, font=self.fnt(9), text=self.help)

    def _est(self, now):
        """The room's time and the run's progress, between frames."""
        r = self.room
        dt = clamp(now - self.room_t, 0, 1.5)
        tod = (r["tod"] + dt * r["speed"]) % 86400
        done = r["done"]
        if r["vac"] == 2:
            done = min(r["len"], done + dt * r["speed"])
        return tod, done

    # ---- header -----------------------------------------------------------------
    def _header(self, x, y, w, h, now):
        c, r = self.c, self.room
        tod, _ = self._est(now)
        c.create_text(x, y + 2, anchor="nw", fill=FG, font=self.fnt(20, True), text="SMART ROOM")
        c.create_text(x, y + self.fnt(20)[1] * 1.75, anchor="nw", fill=DIM, font=self.fnt(9),
                      text="STM32C031 Nucleo  -  live from the board")
        # the clock, with a sun or a moon
        cx = x + w * 0.33
        hour = tod / 3600.0
        day = 6 <= hour < 18
        ic = c.create_text(cx, y + h / 2 + 2, anchor="w", fill=FG, font=self.fnt(28, True),
                           text=f"{int(tod // 3600):02d}{':' if int(now * 2) % 2 else ' '}{int(tod // 60 % 60):02d}")
        bx = c.bbox(ic)
        sx, sy, sr = bx[0] - 22, y + h / 2 + 2, 9
        if day:
            for k in range(8):
                a = k * math.pi / 4 + now * 0.3
                c.create_line(sx + math.cos(a) * (sr + 3), sy + math.sin(a) * (sr + 3),
                              sx + math.cos(a) * (sr + 7), sy + math.sin(a) * (sr + 7), fill=WARN, width=2)
            c.create_oval(sx - sr, sy - sr, sx + sr, sy + sr, fill=WARN, outline="")
        else:
            c.create_oval(sx - sr, sy - sr, sx + sr, sy + sr, fill="#dfe6f2", outline="")
            c.create_oval(sx - sr + 5, sy - sr - 3, sx + sr + 5, sy + sr - 3, fill=BG, outline="")
        tx = bx[2] + 16
        rrect(c, tx, y + h / 2 - 12, tx + 70, y + h / 2 + 14, 12, fill=CARD_HI, outline="")
        c.create_text(tx + 35, y + h / 2 + 1, fill=COOL, font=self.fnt(11, True), text=f"x{r['speed']}")
        c.create_text(tx + 80, y + h / 2 + 1, anchor="w", fill=DIM, font=self.fnt(9),
                      text=f"1 s = {r['speed'] / 60:g} room min")
        # presence pill
        if r["motion"]:
            txt, col = "MOTION", WARN
        elif r["occ"]:
            txt, col = "OCCUPIED", PEOPLE_C
        else:
            txt, col = "EMPTY", DIM
        px1 = x + w
        px0 = px1 - 170
        rrect(c, px0, y + h / 2 - 17, px1, y + h / 2 + 17, 17, fill=CARD, outline=col, width=2)
        c.create_oval(px0 + 16, y + h / 2 - 5, px0 + 26, y + h / 2 + 5, fill=col, outline="")
        c.create_text((px0 + px1) / 2 + 10, y + h / 2, fill=col, font=self.fnt(13, True), text=txt)
        if r["alarm"]:
            if int(now * 2) % 2:
                rrect(c, px0 - 150, y + h / 2 - 17, px0 - 12, y + h / 2 + 17, 17, fill=BAD, outline="")
                c.create_text(px0 - 81, y + h / 2, fill="#ffffff", font=self.fnt(12, True), text="AIR ALARM")
        elif r["air"] >= self._cfg("on", 600):          # bad, not yet dangerous: steady
            rrect(c, px0 - 150, y + h / 2 - 17, px0 - 12, y + h / 2 + 17, 17, fill=HOT, outline="")
            c.create_text(px0 - 81, y + h / 2, fill="#10151b", font=self.fnt(12, True), text="AIR BAD")
        if now - self.room_t > 1.5:
            c.create_text(px0 - 170, y + h / 2, anchor="e", fill=BAD, font=self.fnt(10),
                          text=f"no data for {now - self.room_t:.0f} s - simulation paused?")

    # ---- the room -------------------------------------------------------------------
    def _room(self, x0, y0, w, h, now):
        c, r = self.c, self.room
        tod, done = self._est(now)
        wall = max(10, int(min(w, h) * 0.024))
        x1, y1 = x0 + w, y0 + h
        ix0, iy0, ix1, iy1 = x0 + wall, y0 + wall, x1 - wall, y1 - wall
        iw, ih = ix1 - ix0, iy1 - iy0
        S = min(iw, ih) / 520.0                                    # size of things

        def P(u, v):
            return ix0 + u * iw, iy0 + v * ih

        # light: daylight from the room clock, plus the lamp
        hour = tod / 3600.0
        daylight = math.sin(math.pi * (hour - 6) / 12) if 6 < hour < 18 else 0.0
        ambient = 0.22 + 0.42 * daylight
        bright = 0.30 + 0.70 * max(ambient, self.light)
        air = max(0, r["air"])
        off_t, on_t = self._cfg("off", 450), self._cfg("on", 600)
        haze = clamp((air - off_t * 0.8) / 600.0) * 0.55

        def shade(col, lit=1.0):
            k = 0.30 + 0.70 * max(ambient, self.light * lit)
            out = mix(NIGHT, col, k)
            if self.light > 0.02:
                out = mix(out, WARM, 0.10 * self.light * lit)
            return mix(out, SMOKE, haze)

        floor = shade("#c9a37b")
        # ---- 1. floor: planks ---------------------------------------------------
        c.create_rectangle(ix0, iy0, ix1, iy1, fill=floor, outline="")
        step = max(16, ih / 18)
        joint = shade("#a9845f")
        alt = shade("#c09a72")
        row = 0
        yy = iy0
        while yy < iy1:
            if row % 2:
                c.create_rectangle(ix0, yy, ix1, min(iy1, yy + step), fill=alt, outline="")
            c.create_line(ix0, yy, ix1, yy, fill=joint)
            off = (row * 0.37) % 1.0
            xx = ix0 + off * iw * 0.3
            while xx < ix1:
                c.create_line(xx, yy, xx, min(iy1, yy + step), fill=joint)
                xx += iw * 0.3
            yy += step
            row += 1

        # ---- 2. the lamp's pool of light on the floor ----------------------------
        lx, ly = P(0.52, 0.56)
        if self.light > 0.03:
            rmax = max(iw, ih) * 0.62
            for i in range(14, 0, -1):
                k = i / 14
                rr = rmax * k
                c.create_oval(lx - rr, ly - rr * 0.9, lx + rr, ly + rr * 0.9, outline="",
                              fill=mix(floor, mix(floor, "#ffe2a8", 0.55), (1 - k) ** 1.3 * self.light))

        # ---- 3. the cleaned trail ----------------------------------------------------
        lanes = self._lanes(P)
        frac = clamp(done / r["len"]) if r["len"] else 0.0
        if r["vac"] in (2, 3) or (r["vac"] == 0 and 0 < done < r["len"]):
            shine = mix(floor, "#fff8ec", 0.13)
            edge = mix(floor, "#fff8ec", 0.22)
            lane_w = ih * 0.075
            pts = self._path_upto(lanes, frac)[2:]             # not the drive out of the dock
            if len(pts) >= 4:
                c.create_line(*pts, fill=edge, width=lane_w + 3, capstyle="round", joinstyle="round")
                c.create_line(*pts, fill=shine, width=lane_w - 3, capstyle="round", joinstyle="round")

        # ---- 4. rug, furniture -------------------------------------------------------
        rx, ry = P(0.27, 0.66)
        for k, col in ((1.0, "#7d4f5a"), (0.86, "#a8696f"), (0.72, "#c98e7c"), (0.58, "#a8696f")):
            c.create_oval(rx - iw * 0.11 * k, ry - ih * 0.13 * k, rx + iw * 0.11 * k, ry + ih * 0.13 * k,
                          fill=shade(col), outline="")
        tx0, ty0 = P(0.22, 0.61)
        tx1, ty1 = P(0.32, 0.71)
        rrect(c, tx0 + 4, ty0 + 5, tx1 + 4, ty1 + 5, 8, fill=shade("#3b2e24"), outline="")
        rrect(c, tx0, ty0, tx1, ty1, 8, fill=shade("#9a7352"), outline=shade("#7a5a40"))
        c.create_rectangle(tx0 + 10 * S, ty0 + 8 * S, tx0 + 40 * S, ty0 + 26 * S, fill=shade("#4f7cb3"), outline="")
        mx, my = tx1 - 18 * S, ty0 + 18 * S
        c.create_oval(mx - 7 * S, my - 7 * S, mx + 7 * S, my + 7 * S, fill=shade("#f1ece4"), outline=shade("#b9b1a5"))

        # bed (top right)
        bx0, by0 = P(0.65, 0.04)
        bx1, by1 = P(0.96, 0.42)
        rrect(c, bx0 + 5, by0 + 6, bx1 + 5, by1 + 6, 10, fill=shade("#3b2e24"), outline="")
        rrect(c, bx0, by0, bx1, by1, 10, fill=shade("#7a5841"), outline="")
        rrect(c, bx0 + 7, by0 + 7, bx1 - 7, by1 - 7, 8, fill=shade("#f4f0e8"), outline="")
        bh = by1 - by0
        rrect(c, bx0 + 7, by0 + bh * 0.38, bx1 - 7, by1 - 7, 8, fill=shade("#5a8fd0"), outline="")
        c.create_line(bx0 + 7, by0 + bh * 0.44, bx1 - 7, by0 + bh * 0.44, fill=shade("#7fa9de"), width=3)
        pw = (bx1 - bx0 - 30) / 2
        for k in range(2):
            px = bx0 + 12 + k * (pw + 6)
            rrect(c, px, by0 + 12, px + pw, by0 + bh * 0.3, 10, fill=shade("#ffffff"), outline=shade("#ddd6cb"))
        # nightstand with a little lamp
        nx0, ny0 = bx0 - iw * 0.08, by0 + 4
        c.create_rectangle(nx0, ny0, bx0 - 6, ny0 + iw * 0.07, fill=shade("#8a6649"), outline=shade("#6b4e37"))

        # desk under the window (top left) with a laptop and a chair
        dx0, dy0 = P(0.10, 0.015)
        dx1, dy1 = P(0.42, 0.13)
        c.create_rectangle(dx0 + 4, dy0 + 5, dx1 + 4, dy1 + 5, fill=shade("#3b2e24"), outline="")
        c.create_rectangle(dx0, dy0, dx1, dy1, fill=shade("#a68461"), outline=shade("#80623f"))
        lpx, lpy = (dx0 + dx1) / 2, (dy0 + dy1) / 2
        c.create_rectangle(lpx - 26 * S, lpy - 14 * S, lpx + 26 * S, lpy + 12 * S, fill=shade("#39424e"), outline="")
        c.create_rectangle(lpx - 22 * S, lpy - 11 * S, lpx + 22 * S, lpy - 2 * S, fill="#5ec4ff" if bright > 0.4 else "#2c5f80", outline="")
        chx, chy = lpx, dy1 + 26 * S
        c.create_oval(chx - 18 * S, chy - 16 * S, chx + 18 * S, chy + 16 * S, fill=shade("#4a5563"), outline=shade("#2f3843"))

        # sofa (left wall)
        sx0, sy0 = P(0.015, 0.42)
        sx1, sy1 = P(0.15, 0.86)
        rrect(c, sx0 + 5, sy0 + 6, sx1 + 5, sy1 + 6, 12, fill=shade("#2e2620"), outline="")
        rrect(c, sx0, sy0, sx1, sy1, 12, fill=shade("#5f7d6a"), outline="")
        cw = (sy1 - sy0 - 20) / 3
        for k in range(3):
            cy0 = sy0 + 10 + k * cw
            rrect(c, sx0 + (sx1 - sx0) * 0.32, cy0 + 2, sx1 - 6, cy0 + cw - 2, 8, fill=shade("#7f9f8a"), outline=shade("#6a8a75"))

        # plants
        for (u, v, s) in ((0.93, 0.90, 1.0), (0.05, 0.08, 0.8), (0.58, 0.07, 0.7)):
            self._plant(*P(u, v), 24 * S * s, shade, now)

        # the dock (bottom, by the wall)
        dkx, dky = P(0.56, 0.975)
        c.create_rectangle(dkx - 26 * S, dky - 10 * S, dkx + 26 * S, dky + 8 * S, fill=shade("#38404a"), outline="")
        c.create_oval(dkx - 4 * S, dky - 4 * S, dkx + 4 * S, dky + 4 * S,
                      fill=GOOD if r["vac"] == 0 else WARN, outline="")

        # ---- 5. the vacuum robot ------------------------------------------------------
        self._robot(lanes, frac, P, S, shade, now)

        # ---- 6. the person ---------------------------------------------------------------
        self._person(P, S, shade, now)

        # ---- 7. air: haze puffs, AC airflow ------------------------------------------------
        self._haze(ix0, iy0, iw, ih, S, air, floor, now)
        acx0, acy0 = ix1 - 16 * S, iy0 + ih * 0.56
        acy1 = acy0 + ih * 0.22
        if r["ac"]:
            for k in range(5):
                yb = acy0 + (k + 0.5) * (acy1 - acy0) / 5
                pts = []
                length = iw * 0.42
                for j in range(26):
                    f = j / 25
                    xx = acx0 - f * length
                    yy2 = yb + math.sin(f * 9 - now * 5 + k) * 9 * S * f + (k - 2) * f * 26 * S
                    pts.append((xx, yy2, f))
                for j in range(len(pts) - 1):
                    a, b = pts[j], pts[j + 1]
                    col = mix("#bfe8ff", floor, a[2] ** 0.8)
                    c.create_line(a[0], a[1], b[0], b[1], fill=col, width=2 * S + 1)
            for k in range(10):                           # little cold flecks riding the flow
                f = ((now * 0.45 + k * 0.1) % 1.0)
                yb = acy0 + ((k * 7) % 10 + 0.5) * (acy1 - acy0) / 10
                xx = acx0 - f * iw * 0.42
                yy2 = yb + math.sin(f * 9 - now * 5 + k) * 9 * S * f
                c.create_oval(xx - 2, yy2 - 2, xx + 2, yy2 + 2, fill=mix("#ffffff", floor, f), outline="")

        # ---- 8. ceiling lamp (drawn last: it hangs above everything) ------------------------
        lr = 16 * S
        if self.light > 0.05:
            for k in range(4, 0, -1):
                rr = lr * (1 + k * 0.55)
                c.create_oval(lx - rr, ly - rr, lx + rr, ly + rr, outline="",
                              fill=mix(floor, "#ffe9b8", self.light * (0.25 + 0.15 * (4 - k))))
        c.create_oval(lx - lr, ly - lr, lx + lr, ly + lr, fill=mix("#6d737c", "#fff6dc", self.light),
                      outline=mix("#4a5058", "#ffd36e", self.light), width=2)
        c.create_oval(lx - lr * 0.45, ly - lr * 0.45, lx + lr * 0.45, ly + lr * 0.45,
                      fill=mix("#8a9099", "#ffffff", self.light), outline="")

        # ---- 9. walls, window, door, AC unit, PIR ---------------------------------------------
        W, H = self.w, self.h                          # masks reach the canvas edges
        for (a, b, cc, d) in ((0, 0, W, y0), (0, y1, W, H), (0, y0, x0, y1), (x1, y0, W, y1)):
            c.create_rectangle(a, b, cc, d, fill=BG, outline="")
        wallc = mix("#2a313b", "#e9e4da", 0.25 + 0.6 * bright)
        for (a, b, cc, d) in ((x0, y0, x1, iy0), (x0, iy1, x1, y1), (x0, y0, ix0, y1), (ix1, y0, x1, y1)):
            c.create_rectangle(a, b, cc, d, fill=wallc, outline="")
        c.create_rectangle(x0, y0, x1, y1, outline=mix(wallc, "#000000", 0.35), width=1)
        # window: the sky follows the room's clock
        wx0, wx1 = ix0 + iw * 0.12, ix0 + iw * 0.40
        sky = self._sky(hour)
        c.create_rectangle(wx0, y0 + 2, wx1, iy0 - 1, fill=sky, outline="#cfd8e3", width=2)
        for k in range(1, 3):
            xx = wx0 + (wx1 - wx0) * k / 3
            c.create_line(xx, y0 + 2, xx, iy0 - 1, fill="#cfd8e3", width=2)
        # door, bottom right
        d0, d1 = ix0 + iw * 0.74, ix0 + iw * 0.92
        c.create_rectangle(d0, iy1, d1, y1, fill=BG, outline="")
        c.create_line(d0, iy1, d0, iy1 - (d1 - d0), fill=mix(wallc, "#5c4632", 0.6), width=4)
        c.create_arc(d0 - (d1 - d0), iy1 - (d1 - d0), d1, iy1 + (d1 - d0), start=0, extent=90,
                     style="arc", outline=mix(floor, "#000000", 0.25), dash=(4, 4))
        # AC unit on the right wall
        c.create_rectangle(acx0, acy0, ix1 + wall * 0.4, acy1, fill="#eef3f7", outline="#9fb0bf", width=2)
        for k in range(1, 6):
            yy = acy0 + (acy1 - acy0) * k / 6
            c.create_line(acx0 + 3, yy, ix1, yy, fill="#b6c4d1")
        c.create_oval(acx0 + 3, acy0 + 4, acx0 + 9, acy0 + 10, fill=COOL if r["ac"] else "#9aa6b2", outline="")
        # PIR in the top-left corner, with its detection cone
        pirx, piry = ix0 + 6, iy0 + 6
        cone = max(iw, ih) * 0.55
        c.create_arc(pirx - cone, piry - cone, pirx + cone, piry + cone, start=-80, extent=70,
                     style="pieslice", fill="", outline=mix(floor, "#ffffff", 0.22), dash=(3, 6))
        while self.ripples and now - self.ripples[0] > 1.6:
            self.ripples.popleft()
        for t0 in self.ripples:
            k = (now - t0) / 1.6
            rr = cone * k
            c.create_arc(pirx - rr, piry - rr, pirx + rr, piry + rr, start=-80, extent=70, style="arc",
                         outline=mix(HOT, floor, k), width=3)
        if r["motion"]:
            k = (now * 1.4) % 1.0
            rr = cone * (0.25 + 0.75 * k)
            c.create_arc(pirx - rr, piry - rr, pirx + rr, piry + rr, start=-80, extent=70, style="arc",
                         outline=mix(WARN, floor, k), width=2)
        c.create_oval(pirx - 9, piry - 9, pirx + 9, piry + 9, fill="#f4f4f4", outline="#9aa4ae", width=2)
        c.create_oval(pirx - 4, piry - 4, pirx + 4, piry + 4, fill=BAD if r["motion"] else "#3c4650", outline="")
        # labels on the walls
        lf = self.fnt(8)
        c.create_text(pirx + 14, y0 + wall / 2, anchor="w", fill=mix(wallc, "#000000", 0.6), font=lf, text="PIR")
        c.create_text(x1 - wall / 2, (acy0 + acy1) / 2, fill=mix(wallc, "#000000", 0.6),
                      font=lf, text="AC", angle=90)
        c.create_text((d0 + d1) / 2, y1 - wall / 2, fill=mix(wallc, "#000000", 0.6), font=lf, text="door")
        # alarm: the walls pulse red
        if r["alarm"]:
            k = 0.5 + 0.5 * math.sin(now * 6)
            c.create_rectangle(x0 - 3, y0 - 3, x1 + 3, y1 + 3, outline=mix("#5a1c1c", BAD, k), width=5)
        # speech bubbles last, over everything
        for args in self._bubbles:
            self._draw_bubble(*args)
        self._bubbles = []

    def _sky(self, hour):
        if hour < 5 or hour >= 20.5:
            return "#18213d"
        if hour < 7:
            return mix("#18213d", "#f2a65a", (hour - 5) / 2)
        if hour < 9:
            return mix("#f2a65a", "#9fd4f5", (hour - 7) / 2)
        if hour < 17:
            return "#9fd4f5"
        if hour < 19:
            return mix("#9fd4f5", "#f08a5d", (hour - 17) / 2)
        return mix("#f08a5d", "#18213d", (hour - 19) / 1.5)

    def _plant(self, x, y, r, shade, now):
        c = self.c
        c.create_oval(x - r * 0.7, y - r * 0.7, x + r * 0.7, y + r * 0.7, fill=shade("#9b6a4b"), outline=shade("#6f4a33"))
        for k in range(7):
            a = k * 2 * math.pi / 7 + 0.05 * math.sin(now * 0.8 + k)
            lx, ly = x + math.cos(a) * r * 0.75, y + math.sin(a) * r * 0.75
            c.create_polygon(ellipse_pts(lx, ly, r * 0.55, r * 0.22, a, 10), smooth=True,
                             fill=shade("#4f9a5a" if k % 2 else "#68b56f"), outline="")
        c.create_oval(x - r * 0.25, y - r * 0.25, x + r * 0.25, y + r * 0.25, fill=shade("#3f7f48"), outline="")

    # ---- the robot's lanes: a lawnmower path over the open floor ------------------------
    def _lanes(self, P):
        """Out of the dock, lanes over the open floor (bottom right, then the
        middle), never through the furniture."""
        pts = [P(0.56, 0.93)]
        k = 0
        for v in (0.88, 0.80, 0.72, 0.64, 0.56, 0.49):
            a, b = (0.40, 0.88) if k % 2 == 0 else (0.88, 0.40)
            pts += [P(a, v), P(b, v)]
            k += 1
        for v in (0.42, 0.34, 0.26):
            a, b = (0.58, 0.22) if k % 2 == 0 else (0.22, 0.58)
            pts += [P(a, v), P(b, v)]
            k += 1
        return pts

    @staticmethod
    def _seglen(a, b):
        return math.hypot(b[0] - a[0], b[1] - a[1])

    def _path_upto(self, lanes, frac):
        total = sum(self._seglen(lanes[i], lanes[i + 1]) for i in range(len(lanes) - 1))
        left = total * frac
        out = [lanes[0][0], lanes[0][1]]
        for i in range(len(lanes) - 1):
            a, b = lanes[i], lanes[i + 1]
            L = self._seglen(a, b)
            if left >= L:
                out += [b[0], b[1]]
                left -= L
            else:
                k = left / L if L else 0
                out += [a[0] + (b[0] - a[0]) * k, a[1] + (b[1] - a[1]) * k]
                break
        return out

    def _robot(self, lanes, frac, P, S, shade, now):
        c, r = self.c, self.room
        vac = r["vac"]
        dock = P(0.56, 0.93)
        if vac in (2, 3):
            pts = self._path_upto(lanes, frac)
            x, y = pts[-2], pts[-1]
            if len(pts) >= 4:
                ang = math.atan2(pts[-1] - pts[-3], pts[-2] - pts[-4])
            else:
                ang = 0.0
            self.last_vac_pos = (x, y, ang)
        else:
            x, y = dock
            ang = -math.pi / 2
        rad = 19 * S
        c.create_oval(x - rad + 3, y - rad + 4, x + rad + 3, y + rad + 4, fill=shade("#2a221b"), outline="")
        if vac == 3:                                       # the safety stop: a red pulse
            k = (now * 1.5) % 1.0
            rr = rad * (1.2 + 1.3 * k)
            c.create_oval(x - rr, y - rr, x + rr, y + rr, outline=mix(BAD, shade("#c9a37b"), k), width=3)
        if vac == 1:
            k = 0.5 + 0.5 * math.sin(now * 5)
            c.create_oval(x - rad * 1.5, y - rad * 1.5, x + rad * 1.5, y + rad * 1.5, outline=mix("#5a4520", WARN, k), width=2)
        c.create_oval(x - rad, y - rad, x + rad, y + rad, fill="#2f3640", outline="#59636f", width=2)
        c.create_oval(x - rad * 0.78, y - rad * 0.78, x + rad * 0.78, y + rad * 0.78, fill="#3b4450", outline="")
        # bumper on the front half
        fx, fy = math.cos(ang), math.sin(ang)
        c.create_arc(x - rad, y - rad, x + rad, y + rad, start=-math.degrees(ang) - 70, extent=140,
                     style="arc", outline="#9aa6b2", width=3)
        # spinning side brush
        if vac == 2:
            bx, by = x + fx * rad * 0.8 - fy * rad * 0.6, y + fy * rad * 0.8 + fx * rad * 0.6
            for k in range(3):
                a = now * 14 + k * 2 * math.pi / 3
                c.create_line(bx, by, bx + math.cos(a) * rad * 0.55, by + math.sin(a) * rad * 0.55,
                              fill="#c6ced6", width=2)
        light = VAC_COLS[vac] if vac else (GOOD if int(now) % 2 else "#2f6a3a")
        c.create_oval(x - rad * 0.28, y - rad * 0.28, x + rad * 0.28, y + rad * 0.28, fill=light, outline="")
        if vac == 3:
            self._bubble(x, y - rad * 1.9, "STOP - someone came in", BAD)
        elif vac == 1:
            self._bubble(x, y - rad * 1.9, "waiting for an empty room", WARN)

    def _bubble(self, x, y, text, col):
        self._bubbles.append((x, y, text, col))

    def _draw_bubble(self, x, y, text, col):
        c = self.c
        f = self.fnt(9, True)
        t = c.create_text(x, y, text=text, fill="#10151b", font=f)
        b = c.bbox(t)
        rrect(c, b[0] - 8, b[1] - 4, b[2] + 8, b[3] + 4, 9, fill=col, outline="")
        c.tag_raise(t)

    # ---- the person ---------------------------------------------------------------------
    def _person(self, P, S, shade, now):
        r = self.room
        if r["motion"]:
            t = now * 0.5
            u = 0.62 + 0.20 * math.cos(t)
            v = 0.68 + 0.15 * math.sin(2 * t)
            du, dv = -0.20 * math.sin(t) * self.w, 0.30 * math.cos(2 * t) * self.h
            x, y = P(u, v)
            ang = math.atan2(dv, du)
            swing = math.sin(now * 9)
            self._figure(x, y, ang, swing, S, shade)
            self._bubble(x, y - 46 * S, "motion!", WARN)
        elif r["occ"]:
            x, y = P(0.085, 0.64)
            breathe = 0.03 * math.sin(now * 1.8)
            self._figure(x, y, 0.0, 0.0, S * (1 + breathe), shade, sitting=True)

    def _figure(self, x, y, ang, swing, S, shade, sitting=False):
        c = self.c
        S *= 1.75
        c.create_oval(x - 18 * S + 3, y - 12 * S + 4, x + 18 * S + 3, y + 12 * S + 4, fill=shade("#2a221b"), outline="")
        fx, fy = math.cos(ang), math.sin(ang)
        nx, ny = -fy, fx                                   # to the person's side
        for side in (-1, 1):                               # arms
            ax = x + nx * side * 15 * S + fx * swing * side * 7 * S
            ay = y + ny * side * 15 * S + fy * swing * side * 7 * S
            c.create_oval(ax - 5 * S, ay - 5 * S, ax + 5 * S, ay + 5 * S, fill=shade("#e5b38f"), outline="")
        c.create_polygon(ellipse_pts(x, y, 9 * S, 17 * S, ang), smooth=True,
                         fill=shade("#d9534f" if not sitting else "#7e57c2"), outline=shade("#9c2f2c"))
        hx, hy = x + fx * 2 * S, y + fy * 2 * S
        c.create_oval(hx - 8 * S, hy - 8 * S, hx + 8 * S, hy + 8 * S, fill=shade("#3b2a20"), outline="")
        c.create_oval(hx + fx * 3 * S - 4 * S, hy + fy * 3 * S - 4 * S, hx + fx * 3 * S + 4 * S, hy + fy * 3 * S + 4 * S,
                      fill=shade("#e5b38f"), outline="")

    def _haze(self, ix0, iy0, iw, ih, S, air, floor, now):
        c = self.c
        """Soft clouds of haze drifting up the room: three rings each, every
        ring a little more smoke and a little less floor - fake transparency."""
        k_air = clamp((air - self._cfg("off", 450) * 0.7) / 500.0)
        n = int(k_air * 14)
        puff = "#cfc9c0"
        for i in range(n):
            ph = i * 1.618
            u = (0.10 + ((i * 0.381966) % 0.80) + 0.05 * math.sin(now * 0.22 + ph)) % 1.0
            v = (0.10 + ((i * 0.618034 + 0.2) % 0.80) - now * 0.010 * (1 + i % 3)) % 1.0
            x, y = ix0 + u * iw, iy0 + v * ih
            rr = (22 + (i % 4) * 8) * S * (1 + 0.12 * math.sin(now * 0.7 + ph))
            for j, (kr, km) in enumerate(((1.0, 0.10), (0.72, 0.17), (0.45, 0.24))):
                c.create_oval(x - rr * kr, y - rr * kr * 0.8, x + rr * kr, y + rr * kr * 0.8,
                              fill=mix(floor, puff, km * (0.6 + 0.6 * k_air)), outline="")

    # ---- the right side ---------------------------------------------------------------------
    def _card(self, x, y, w, h, title, col=FAINT):
        c = self.c
        rrect(c, x, y, x + w, y + h, 14, fill=CARD, outline=EDGE)
        c.create_text(x + 14, y + 10, anchor="nw", fill=DIM, font=self.fnt(9, True), text=title.upper())
        self._cw = w - 28                              # text wraps inside the card
        return x + 14, y + 10 + self.fnt(9)[1] * 2

    def _say(self, x, y, text, col=DIM, size=9, bold=False):
        """Wrapped text inside the current card; returns the y under it."""
        t = self.c.create_text(x, y, anchor="nw", fill=col, font=self.fnt(size, bold), text=text, width=self._cw)
        return self.c.bbox(t)[3] + 4

    def _pill(self, x, y, text, col, fg="#10151b", size=15):
        c = self.c
        t = c.create_text(x + 14, y, anchor="w", text=text, fill=fg, font=self.fnt(size, True))
        b = c.bbox(t)
        rrect(c, b[0] - 12, b[1] - 3, b[2] + 12, b[3] + 3, (b[3] - b[1]) / 2 + 3, fill=col, outline="")
        c.tag_raise(t)
        return b[2] + 12

    def _bar(self, x, y, w, h, frac, col, bg=FAINT):
        c = self.c
        rrect(c, x, y, x + w, y + h, h / 2, fill=bg, outline="")
        if frac > 0.01:
            rrect(c, x, y, x + max(h, w * clamp(frac)), y + h, h / 2, fill=col, outline="")

    def _panel(self, x, y, w, h, now):
        r = self.room
        gap = 12
        cw = (w - gap) / 2
        h1 = h * 0.215
        self._lamp_card(x, y, cw, h1, now)
        self._ac_card(x + cw + gap, y, cw, h1, now)
        y2 = y + h1 + gap
        self._vac_card(x, y2, cw, h1, now)
        self._air_card(x + cw + gap, y2, cw, h1, now)
        y3 = y2 + h1 + gap
        h3 = h * 0.19
        self._day_card(x, y3, w, h3, now)
        y4 = y3 + h3 + gap
        h4 = h - (y4 - y)
        self._events_card(x, y4, w * 0.58, h4)
        self._system_card(x + w * 0.58 + gap, y4, w * 0.42 - gap, h4)
        del r

    def _lamp_card(self, x, y, w, h, now):
        c, r = self.c, self.room
        cx, cy = self._card(x, y, w, h, "lamp")
        on = r["lamp"]
        # bulb icon
        bx, by, br = x + w - 34, y + 34, 14
        if on:
            for k in range(8):
                a = k * math.pi / 4
                c.create_line(bx + math.cos(a) * (br + 3), by + math.sin(a) * (br + 3),
                              bx + math.cos(a) * (br + 8), by + math.sin(a) * (br + 8), fill=LAMP_C, width=2)
        c.create_oval(bx - br, by - br, bx + br, by + br, fill=LAMP_C if on else FAINT, outline="")
        c.create_rectangle(bx - 6, by + br - 2, bx + 6, by + br + 7, fill=DIM, outline="")
        self._pill(cx - 14, cy + 18, "ON" if on else "OFF", LAMP_C if on else FAINT, "#10151b" if on else FG)
        ty = self._say(cx, cy + 42, LAMP_MODES[int(r["lmode"]) % 3], FG)
        lamp_min = self._cfg("lamp_min", 5)
        quiet_min = r["quiet"] / 60.0
        if on and r["lmode"] == 0:
            left = max(0.0, lamp_min - quiet_min)
            self._say(cx, ty, f"turns off in {left:.0f} min unless someone moves")
            self._bar(cx, y + h - 20, w - 28, 8, 1 - quiet_min / max(1, lamp_min), LAMP_C)
        else:
            self._say(cx, ty, f"motion turns it on, {lamp_min} min of quiet turns it off")

    def _ac_card(self, x, y, w, h, now):
        c, r = self.c, self.room
        cx, cy = self._card(x, y, w, h, "air conditioner  (relay)")
        on = r["ac"]
        # snowflake icon
        sx, sy, sr = x + w - 34, y + 34, 15
        rot_a = now * 0.8 if on else 0
        for k in range(3):
            a = rot_a + k * math.pi / 3
            c.create_line(sx - math.cos(a) * sr, sy - math.sin(a) * sr, sx + math.cos(a) * sr, sy + math.sin(a) * sr,
                          fill=COOL if on else FAINT, width=3)
        self._pill(cx - 14, cy + 18, "ON" if on else "OFF", COOL if on else FAINT, "#10151b" if on else FG)
        mode = AC_MODES[int(self._cfg("acmode", 0)) % 3]
        ty = self._say(cx, cy + 42, f"{mode}: on at air {self._cfg('on', 600)}, off below {self._cfg('off', 450)}", FG)
        self._say(cx, ty, f"stays on/off at least {self._cfg('acmin', 3)} min - switched {self._cfg('acsw', 0)} times")

    def _vac_card(self, x, y, w, h, now):
        c, r = self.c, self.room
        cx, cy = self._card(x, y, w, h, "vacuum robot  (stepper)")
        vac = int(r["vac"]) % 4
        _, done = self._est(now)
        col = VAC_COLS[vac]
        self._pill(cx - 14, cy + 18, VAC_NAMES[vac], col if vac else FAINT, "#10151b" if vac else FG, size=13)
        # the SET TIME button, right of the state pill: opens the schedule window
        hover = self._hover == "vac_set"
        t = c.create_text(x + w - 26, cy + 18, anchor="e", text="SET TIME", font=self.fnt(10, True),
                          fill="#10151b" if hover else VAC_C)
        b = c.bbox(t)
        bx0, by0, bx1, by1 = b[0] - 12, b[1] - 5, b[2] + 12, b[3] + 5
        rrect(c, bx0, by0, bx1, by1, 9, fill=VAC_C if hover else CARD_HI, outline=VAC_C, width=2)
        c.tag_raise(t)
        self._buttons["vac_set"] = (bx0, by0, bx1, by1)
        at = int(self._cfg("at", r["at"]))
        plan = "no plan" if at < 0 else f"plan {hhmm(at)} for {self._cfg('clean', r['len'] // 60)} min"
        ty = self._say(cx, cy + 42, f"{plan}  -  runs {self._cfg('runs', 0)}, safety stops {self._cfg('stops', 0)}", FG)
        st = self.sent_state()
        if st == "wait":
            ty = self._say(cx, ty, f"sent \"{self.sent['line']}\" - waiting for the board ...", WARN)
        elif st == "lost" and time.monotonic() - self.sent["t"] < 10:
            ty = self._say(cx, ty, f"\"{self.sent['line']}\": no answer - is the simulation running?", BAD)
        frac = clamp(done / r["len"]) if r["len"] else 0
        if vac in (2, 3) or 0 < frac < 1:
            self._say(cx, ty, f"cleaned {done / 60:.0f} of {r['len'] / 60:.0f} min ({frac * 100:.0f} %)")
        else:
            self._say(cx, ty, "cleans only an empty room; any motion stops it at once")
        self._bar(cx, y + h - 20, w - 28, 8, frac, col if vac else VAC_C)

    def _air_card(self, x, y, w, h, now):
        c, r = self.c, self.room
        self._card(x, y, w, h, "air quality  (MQ-2)")
        word, wcol, meaning = self.air_verdict(r["air"])
        if word in ("ALARM", "SENSOR FAULT") and int(now * 2) % 2 == 0:
            wcol = mix(wcol, CARD, 0.45)                # these two blink
        # the verdict, top right, in the board's own word
        t = c.create_text(x + w - 26, y + 22, anchor="e", text=word, fill="#10151b", font=self.fnt(12, True))
        b = c.bbox(t)
        rrect(c, b[0] - 12, b[1] - 3, b[2] + 12, b[3] + 3, (b[3] - b[1]) / 2 + 3, fill=wcol, outline="")
        c.tag_raise(t)
        air = max(0, r["air"])
        off_t, on_t, al = self._cfg("off", 450), self._cfg("on", 600), self._cfg("alarm", 850)
        gx, gy = x + w / 2, y + h * 0.74
        gr = min(w * 0.34, h * 0.44)
        zones = ((0, off_t, GOOD), (off_t, on_t, WARN), (on_t, al, HOT), (al, 1000, BAD))
        for a, b, col in zones:
            c.create_arc(gx - gr, gy - gr, gx + gr, gy + gr, start=180 - b * 0.18, extent=(b - a) * 0.18,
                         style="arc", outline=col, width=max(6, int(gr * 0.16)))
        ang = math.pi - clamp(air / 1000.0) * math.pi
        c.create_line(gx, gy, gx + math.cos(ang) * gr * 0.82, gy - math.sin(ang) * gr * 0.82, fill=FG, width=3)
        c.create_oval(gx - 5, gy - 5, gx + 5, gy + 5, fill=FG, outline="")
        col = self.air_verdict(r["air"])[1]
        c.create_text(gx, gy - gr * 0.38, fill=col, font=self.fnt(17, True),
                      text="--" if r["air"] < 0 else f"{air}")
        # With the room air model on, the AC really cleans: say how long it will take.
        model = bool(self._cfg("airsim", 0))
        rate = self._cfg("acclean", 30) or 30
        if model and r["ac"] and r["air"] > off_t:
            room_min = (r["air"] - off_t) / rate                 # until the AC's off line
            real_s = room_min * 60.0 / max(1, r["speed"])
            meaning = f"AC cleaning: <= {off_t} in ~{real_s:.0f} s"
        c.create_text(gx, gy + 12, fill=col, font=self.fnt(8, True), text=meaning)
        parts = []
        if self.cpu and len(self.cpu) >= 9:
            raw, base = self.cpu[-2], self.cpu[-1]
            parts.append(f"sensor {raw}/1000, clean air {base if base >= 0 else '...'}")
        if model:
            parts.append(f"model: AC -{rate}/min")
        if parts:
            c.create_text(x + w / 2, y + h - 8, anchor="s", fill=DIM, font=self.fnt(8), text="  ·  ".join(parts))

    def _day_card(self, x, y, w, h, now):
        c = self.c
        cx, cy = self._card(x, y, w, h, "the room's day")
        rows = (("people", "occ", PEOPLE_C), ("lamp", "lamp", LAMP_C), ("AC", "ac", COOL), ("vacuum", "vac", VAC_C))
        lab = 64
        x0, x1 = cx + lab, x + w - 16
        top, bot = cy + 2, y + h - 22
        rh = (bot - top) / len(rows)
        for i, (name, key, col) in enumerate(rows):
            yy = top + i * rh
            c.create_text(cx, yy + rh / 2, anchor="w", fill=DIM, font=self.fnt(8), text=name)
            rrect(c, x0, yy + rh * 0.2, x1, yy + rh * 0.8, rh * 0.3, fill="#11171e", outline="")
            arr = self.day[key]
            m = 0
            while m < 1440:
                if arr[m]:
                    s = m
                    while m < 1440 and arr[m]:
                        m += 1
                    c.create_rectangle(x0 + (x1 - x0) * s / 1440, yy + rh * 0.25,
                                       x0 + (x1 - x0) * m / 1440, yy + rh * 0.75, fill=col, outline="")
                m += 1
        for hr in range(0, 25, 3):
            xx = x0 + (x1 - x0) * hr / 24
            c.create_text(xx, bot + 2, anchor="n", fill=FAINT, font=self.fnt(7), text=f"{hr:02d}")
        at = self._cfg("at", -1)
        if at >= 0:
            xx = x0 + (x1 - x0) * at / 1440
            c.create_line(xx, top, xx, bot, fill=VAC_C, dash=(2, 3))
        tod, _ = self._est(now)
        xx = x0 + (x1 - x0) * tod / 86400
        c.create_line(xx, top - 4, xx, bot, fill=FG, width=2)
        c.create_polygon(xx - 5, top - 8, xx + 5, top - 8, xx, top - 2, fill=FG, outline="")

    def _events_card(self, x, y, w, h):
        c = self.c
        cx, cy = self._card(x, y, w, h, "what the board decided")
        # the air for the last minute, along the top of this card
        ch = h * 0.34
        x0, x1 = cx, x + w - 14
        y0, y1 = cy, cy + ch
        off_t, on_t, al = self._cfg("off", 450), self._cfg("on", 600), self._cfg("alarm", 850)

        def Y(v):
            return y1 - clamp(v / 1000.0) * (y1 - y0)

        for a, b, col in ((0, off_t, "#15241a"), (off_t, on_t, "#2a2516"), (on_t, al, "#2e1f14"), (al, 1000, "#311718")):
            c.create_rectangle(x0, Y(b), x1, Y(a), fill=col, outline="")
        now = time.monotonic()
        pts = []
        for t, v in self.air_hist:
            pts += [x1 - (now - t) / 60.0 * (x1 - x0), Y(v)]
        if len(pts) >= 4:
            c.create_line(*pts, fill=FG, width=2, smooth=True)
        c.create_text(x0 + 4, y0 + 2, anchor="nw", fill=DIM, font=self.fnt(7), text="air, last 60 s")
        c.create_text(x1 - 4, Y(on_t), anchor="se", fill=HOT, font=self.fnt(7), text=f"AC on {on_t}")
        c.create_text(x1 - 4, Y(off_t), anchor="ne", fill=WARN, font=self.fnt(7), text=f"AC off {off_t}")
        # the events
        ly = y1 + 10
        step = self.fnt(9)[1] * 1.9
        if not self.events:
            c.create_text(x0, ly, anchor="nw", fill=FAINT, font=self.fnt(9),
                          text="nothing yet - press s, a, b or 1-5")
        for i, e in enumerate(self.events):
            if ly + step > y + h - 6:
                break
            low = e.lower()
            col = BAD if ("alarm" in low or "stop" in low or "health" in low) else VAC_C if "vacuum" in low \
                else LAMP_C if "lamp" in low else COOL if "ac " in low or low.startswith("ac") or " ac" in low \
                else PEOPLE_C if "room" in low else DIM
            c.create_oval(x0, ly + 4, x0 + 8, ly + 12, fill=col, outline="")
            fit = max(20, int((w - 44) / (self.fnt(9)[1] * 0.80)))
            c.create_text(x0 + 16, ly, anchor="nw", fill=FG if i == 0 else DIM, font=self.fnt(9),
                          text=e if len(e) <= fit else e[:fit - 1] + "~")
            ly += step

    def _system_card(self, x, y, w, h):
        c = self.c
        cx, cy = self._card(x, y, w, h, "board health")
        line = self.fnt(9)[1] * 1.9
        if self.sys:
            idle = self.sys[1] / 10.0
            feeds = self.feeds_rate
            ok = feeds is not None and feeds > 0.5
            self._pill(cx - 14, cy + 12, "WATCHDOG FED" if ok else "WATCHDOG STARVED", GOOD if ok else BAD, size=10)
            c.create_text(cx, cy + 32, anchor="nw", fill=DIM, font=self.fnt(9),
                          text=f"feeds {feeds or 0:.1f}/s    idle {idle:.0f} %")
            c.create_text(cx, cy + 32 + line * 0.8, anchor="nw", fill=DIM, font=self.fnt(9),
                          text=f"I2C errors {self.sys[3]}")
        ty = cy + 32 + line * 1.8
        if self.cpu and len(self.cpu) >= 7:
            bw = w - 28 - 70
            for i, name in enumerate(TASKS):
                if ty + line * 0.8 > y + h - 4:
                    break
                pm = self.cpu[i] if i < len(self.cpu) else 0
                c.create_text(cx, ty, anchor="nw", fill=DIM, font=self.fnt(8), text=name)
                col = GOOD if name == "idle" else (BAD if pm > 600 else WARN if pm > 300 else COOL)
                self._bar(cx + 58, ty + 3, bw, 7, pm / 1000.0, col)
                c.create_text(x + w - 12, ty, anchor="ne", fill=DIM, font=self.fnt(8), text=f"{pm / 10:.0f}%")
                ty += line * 0.78
        else:
            c.create_text(cx, ty, anchor="nw", fill=FAINT, font=self.fnt(8), text="CPU per task: waiting for $CPU")


# ---- the schedule window ------------------------------------------------------------------
DFONT = ("Consolas", 11)
DFONT_B = ("Consolas", 11, "bold")
DFONT_T = ("Consolas", 14, "bold")
FIELD = "#0b0e11"
PRESETS = ("07:00", "09:00", "12:00", "15:00", "18:00", "22:00")


class ScheduleDialog:
    """When does the vacuum robot clean?  Pick a time and a length, Save.

    The window only ASKS: it sends the board's shell commands and shows
    "board confirmed" when the board's $CFG carries the new plan.  The board
    checks the numbers itself (clean 25:00 is refused there, not here)."""

    def __init__(self, view):
        self.v = view
        root = view.c.winfo_toplevel()
        t = self.t = tk.Toplevel(root)
        t.title("Vacuum robot - cleaning schedule")
        t.configure(bg=CARD, padx=18, pady=14)
        t.transient(root)
        t.resizable(False, False)
        t.protocol("WM_DELETE_WINDOW", self.close)
        t.bind("<Escape>", lambda e: self.close())
        t.bind("<Return>", lambda e: self.save())

        cfg = view.cfg or {}
        at = cfg.get("at", -1)
        if at is None or at < 0:                       # no plan yet: suggest half an hour from now
            tod = view._est(time.monotonic())[0] if view.room else 8 * 3600
            at = (int(tod // 60) + 30) // 5 * 5 % 1440
        self.hh = tk.StringVar(value=f"{at // 60:02d}")
        self.mm = tk.StringVar(value=f"{at % 60:02d}")
        self.dur = tk.StringVar(value=str(cfg.get("clean", 20)))
        self.mine = None                               # the command THIS window sent
        for var in (self.hh, self.mm, self.dur):       # editing again: the old answer no longer applies
            var.trace_add("write", lambda *_: setattr(self, "mine", None))

        def label(parent, text, fg=FG, font=DFONT, **kw):
            return tk.Label(parent, text=text, bg=CARD, fg=fg, font=font, anchor="w", justify="left", **kw)

        def spin(parent, var, lo, hi, width, fmt):
            return tk.Spinbox(parent, from_=lo, to=hi, wrap=True, width=width, format=fmt, textvariable=var,
                              font=DFONT_T, justify="center", bg=FIELD, fg=FG, buttonbackground=CARD_HI,
                              insertbackground=FG, relief="flat", highlightthickness=1,
                              highlightbackground=EDGE, highlightcolor=VAC_C)

        def button(parent, text, cmd, bg=CARD_HI, fg=FG):
            return tk.Button(parent, text=text, command=cmd, bg=bg, fg=fg, activebackground=VAC_C,
                             activeforeground="#10151b", font=DFONT_B, relief="flat", padx=12, pady=4,
                             cursor="hand2", bd=0)

        label(t, "VACUUM ROBOT - CLEANING SCHEDULE", VAC_C, DFONT_T).pack(fill="x")
        self.now_lbl = label(t, "", DIM)
        self.now_lbl.pack(fill="x", pady=(2, 0))
        self.cur_lbl = label(t, "", FG)
        self.cur_lbl.pack(fill="x", pady=(0, 10))

        row = tk.Frame(t, bg=CARD)
        row.pack(fill="x", pady=4)
        label(row, "start every day at   ").pack(side="left")
        spin(row, self.hh, 0, 23, 3, "%02.0f").pack(side="left")
        label(row, " : ", FG, DFONT_T).pack(side="left")
        spin(row, self.mm, 0, 59, 3, "%02.0f").pack(side="left")

        row = tk.Frame(t, bg=CARD)
        row.pack(fill="x", pady=4)
        label(row, "clean for            ").pack(side="left")
        spin(row, self.dur, 1, 600, 4, "%.0f").pack(side="left")
        label(row, "  minutes (room time)", DIM).pack(side="left")

        row = tk.Frame(t, bg=CARD)
        row.pack(fill="x", pady=(8, 2))
        label(row, "quick:  ", DIM).pack(side="left")
        for p in PRESETS:
            button(row, p, lambda p=p: self.preset(p)).pack(side="left", padx=2)
        button(row, "in 5 min", self.soon).pack(side="left", padx=(8, 0))

        self.preview = label(t, "", FG)
        self.preview.pack(fill="x", pady=(10, 2))
        label(t, f"The robot starts only once the room has been empty {cfg.get('empty', 10)} min,\n"
                 f"and any motion stops it at once (the safety rule).", DIM).pack(fill="x")

        row = tk.Frame(t, bg=CARD)
        row.pack(fill="x", pady=(14, 4))
        button(row, "SAVE SCHEDULE", self.save, VAC_C, "#10151b").pack(side="left")
        button(row, "Clean now", self.now).pack(side="left", padx=(8, 0))
        button(row, "No schedule", self.off).pack(side="left", padx=(8, 0))
        button(row, "Close", self.close).pack(side="right")

        self.status = label(t, "", DIM)
        self.status.pack(fill="x", pady=(6, 0))

        # over the station window, not wherever the window manager likes
        t.update_idletasks()
        x = root.winfo_rootx() + (root.winfo_width() - t.winfo_reqwidth()) // 2
        y = root.winfo_rooty() + (root.winfo_height() - t.winfo_reqheight()) // 3
        t.geometry(f"+{max(0, x)}+{max(0, y)}")
        t.focus_force()
        self.tick()

    def alive(self):
        try:
            return bool(self.t.winfo_exists())
        except tk.TclError:
            return False

    # ---- what was typed ---------------------------------------------------------
    def read(self):
        """(start minute of the day, minutes) or an error text."""
        try:
            h, m, d = int(self.hh.get()), int(self.mm.get()), int(self.dur.get())
        except ValueError:
            return "type numbers: hour 0-23, minute 0-59, length 1-600"
        if not (0 <= h <= 23 and 0 <= m <= 59):
            return "the time must be 00:00 .. 23:59"
        if not 1 <= d <= 600:
            return "the length must be 1 .. 600 minutes"
        return h * 60 + m, d

    def preset(self, text):
        h, m = text.split(":")
        self.hh.set(h)
        self.mm.set(m)

    def soon(self):
        tod = self.v._est(time.monotonic())[0] if self.v.room else 0
        at = (int(tod // 60) + 5) % 1440
        self.hh.set(f"{at // 60:02d}")
        self.mm.set(f"{at % 60:02d}")

    # ---- the three commands -----------------------------------------------------
    def save(self):
        got = self.read()
        if isinstance(got, str):
            self.status.config(text=got, fg=BAD)
            return
        at, d = got
        self.v.send(f"clean {hhmm(at)} {d}", "save", {"at": at, "clean": d})
        self.mine = self.v.sent

    def now(self):
        self.v.send("clean now", "now")
        self.mine = self.v.sent

    def off(self):
        self.v.send("clean off", "off", {"at": -1})
        self.mine = self.v.sent

    def close(self):
        if self.alive():
            self.t.destroy()
        self.v._dlg = None
        try:
            self.v.c.focus_set()                      # keys go to the board again
        except tk.TclError:
            pass

    # ---- four times a second: the clock, the plan, the answer ---------------------
    def tick(self):
        if not self.alive():
            return
        v = self.v
        if v.room:
            tod, _ = v._est(time.monotonic())
            speed = max(1, int(v.room["speed"]))
            self.now_lbl.config(text=f"room clock now {hhmm(tod // 60)}   (x{speed}: 1 real s = {speed / 60:g} room min)")
        else:
            tod, speed = None, 60
            self.now_lbl.config(text="no data from the board yet - start the simulation")
        at = v._cfg("at", -1)
        if at is None or at < 0:
            self.cur_lbl.config(text="now: no schedule - the robot only cleans when asked")
        else:
            self.cur_lbl.config(text=f"now: every day at {hhmm(at)} for {v._cfg('clean', 20)} min")

        got = self.read()
        if isinstance(got, str):
            self.preview.config(text=got, fg=BAD)
        elif tod is None:
            self.preview.config(text=f"new plan: every day at {hhmm(got[0])} for {got[1]} min", fg=FG)
        else:
            new_at, d = got
            wait = (new_at * 60 - tod) % 86400            # room seconds until the next start
            when = "today" if new_at * 60 > tod else "tomorrow"
            self.preview.config(fg=FG, text=(f"next run {when} at {hhmm(new_at)} for {d} min  -  in "
                                             f"{wait / 60:.0f} room min = {wait / speed:.0f} real s"))

        st = v.sent_state() if self.mine is not None and self.mine is v.sent else ""
        s = v.sent
        if st == "":
            self.status.config(text="pick a time, then SAVE SCHEDULE  (Enter saves, Esc closes)", fg=DIM)
        elif st == "wait":
            self.status.config(text=f"sent \"{s['line']}\" - waiting for the board ...", fg=WARN)
        elif st == "ok":
            done = {"save": "board confirmed: the new schedule is set",
                    "now": "board confirmed: the robot waits for an empty room, then cleans",
                    "off": "board confirmed: no schedule"}[s["kind"]]
            self.status.config(text=f"{done}  (\"{s['line']}\")", fg=GOOD)
        elif st == "lost":
            self.status.config(text=f"\"{s['line']}\": no answer from the board - is the simulation running?", fg=BAD)
        self.t.after(250, self.tick)
