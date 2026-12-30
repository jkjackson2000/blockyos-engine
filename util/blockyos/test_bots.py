#!/usr/bin/env python3
"""Drive bridge v4 (BLOCKYOS_BOTS=1) on a Mac, with this script as the host.

Needs a client built with -DBLOCKYOS_TEST_INPUT=ON, which reads input from a file
and never takes the keyboard or mouse from the person at the computer.

    python3 -I util/blockyos/test_bots.py --game ../blockyos/game --out /tmp/bots

Stdlib only. Exit status is non-zero on any failed check.
"""
import argparse
import contextlib
import json
import os
from pathlib import Path
import shutil
import signal
import socket
import statistics
import struct
import subprocess as sp
import tempfile
import threading
import time

ROOT = Path(__file__).resolve().parents[2]
APP, SCOUT, MASON = 1, 2, 3
# USB HID scancodes, which is what the window system reports.
SCAN = {"e": 8, "n": 17, "v": 25, "enter": 40, "esc": 41, "backspace": 42, "tab": 43, "k": 14,
        "c": 6, "a": 4, "b": 5, "w": 26, "shift": 225, "super": 227, "option": 226}
EVDEV = {"a": 30, "b": 48, "v": 47, "backspace": 14, "enter": 28, "shift": 42, "super": 125}
SHIFT, SUPER = 0x1, 0x400


class Failure(Exception):
    pass


def check(cond, what):
    if not cond:
        raise Failure(what)
    print("OK", what, flush=True)


def pixels(path):
    """Width, height and a function that returns (r, g, b) at a pixel."""
    bmp = path.with_suffix(".bmp")
    sp.run(["sips", "-s", "format", "bmp", path, "--out", bmp], check=True, capture_output=True)
    data = bmp.read_bytes()
    bmp.unlink()
    start, = struct.unpack_from("<I", data, 10)
    width, height, _, bits = struct.unpack_from("<iiHH", data, 18)
    step = bits // 8
    stride = (width * step + 3) & ~3

    def at(x, y):
        row = y if height < 0 else height - 1 - y
        b, g, r = data[start + row * stride + x * step:][:3]
        return r, g, b
    return width, abs(height), at


class Engine:
    """One run of the game, and the host's end of the bridge."""

    def __init__(self, args, name, bots=True):
        self.out = args.out
        self.name = name
        self.send_buffer = args.send_buffer
        # A socket path must fit in 104 bytes.
        self.work = Path(tempfile.mkdtemp(prefix="bx-", dir="/tmp"))
        self.runtime = self.work / "run"
        (self.runtime / "blockyos").mkdir(parents=True, mode=0o700)
        self.runtime.chmod(0o700)
        world = self.work / "world"
        shutil.copytree(ROOT / "util/blockyos/bots_fixture", world / "worldmods/bots_fixture")
        (world / "world.mt").write_text("gameid = blockyos\nbackend = sqlite3\n")
        self.command = world / "command"
        self.input = self.work / "input"
        self.input.touch()
        self.log_path = self.out / f"{name}.log"
        self.log_path.unlink(missing_ok=True)
        (self.work / "conf").write_text(
            f"screen_w = {args.width}\nscreen_h = {args.height}\nenable_sound = false\n"
            f"fps_max = 60\nfps_max_unfocused = 60\ncreative_mode = true\n" + args.conf.replace(";", "\n"))
        self.listener = socket.socket(socket.AF_UNIX)
        self.listener.bind(str(self.runtime / "blockyos/bridge-0.sock"))
        self.listener.listen(1)
        self.conn = None
        self.messages = []
        self.taken = 0
        self.serial = 0
        env = dict(os.environ, BLOCKYOS_SESSION="1", XDG_RUNTIME_DIR=str(self.runtime),
                   BLOCKYOS_TEST_INPUT=str(self.input), SDL_MAC_BACKGROUND_APP="1")
        if bots:
            env["BLOCKYOS_BOTS"] = "1"
        if args.normal:
            env["BLOCKYOS_TEST_1X"] = "1"
        games = ROOT / "games/blockyos"
        if not games.exists():
            games.symlink_to(args.game.resolve())
        self.proc = sp.Popen(
            [args.engine, "--go", "--gameid", "blockyos", "--world", world,
             "--config", self.work / "conf", "--logfile", self.log_path, "--info"],
            env=env, stdout=sp.DEVNULL, stderr=open(self.out / f"{name}.err", "w"))
        self.killer = threading.Timer(args.limit, self.proc.kill)
        self.killer.start()

    def close(self):
        self.killer.cancel()
        if self.proc.poll() is None:
            self.proc.send_signal(signal.SIGTERM)
            try:
                self.proc.wait(10)
            except sp.TimeoutExpired:
                self.proc.kill()
        if self.conn:
            self.conn.close()
        self.listener.close()
        shutil.rmtree(self.work)

    def accept(self, version=4, timeout=40):
        self.listener.settimeout(timeout)
        self.conn, _ = self.listener.accept()
        self.conn.settimeout(20)
        if self.send_buffer:
            self.conn.setsockopt(socket.SOL_SOCKET, socket.SO_SNDBUF, self.send_buffer)
        self.closed = threading.Event()
        self.messages, self.taken, self.requests = [], 0, 0
        threading.Thread(target=self.read, args=(self.conn, self.closed, self.messages), daemon=True).start()
        self.send({"type": "hello", "version": 0})
        hello = self.expect("hello")
        check(hello == {"type": "hello", "version": version}, f"{self.name}: engine offers version {version}")

    def read(self, conn, closed, messages):
        stream = conn.makefile("rb")
        with contextlib.suppress(OSError, ValueError):
            while prefix := stream.read(8):
                header, payload = struct.unpack("<II", prefix)
                message = json.loads(stream.read(header))
                assert not payload
                message["at"] = time.monotonic()
                messages.append(message)
        closed.set()

    def send(self, message, payload=b"", raw=None):
        header = raw if raw is not None else json.dumps(message, ensure_ascii=False).encode()
        self.conn.sendall(struct.pack("<II", len(header), len(payload)) + header)
        if payload:
            self.conn.sendall(payload)

    def expect(self, kind, timeout=8, **fields):
        """The next message of this type. Skips others, but never one before the last returned."""
        end = time.monotonic() + timeout
        while time.monotonic() < end:
            for i in range(self.taken, len(self.messages)):
                message = self.messages[i]
                if message["type"] == kind and all(message.get(k) == v for k, v in fields.items()):
                    self.taken = i + 1
                    return {k: v for k, v in message.items() if k != "at"}
            time.sleep(.005)
        raise Failure(f"no {kind} {fields}, got {self.messages[self.taken:][-8:]}")

    def quiet(self, kinds, seconds=.4):
        """Everything of these types that arrives from now on."""
        start = self.taken = len(self.messages)
        time.sleep(seconds)
        return [m for m in self.messages[start:] if m["type"] in kinds]

    def frame(self, surface, width, height, data, **extra):
        self.serial += 1
        self.send({"type": "frame", "surface": surface, "serial": self.serial, "width": width,
                   "height": height, "stride": width * 4, "format": "xrgb8888", **extra}, data)
        self.expect("frame_ack", surface=surface, serial=self.serial)

    def confirm(self, surface):
        focus = self.expect("focus", surface=surface)
        self.send({"type": "focus_changed", "surface": surface, "request": focus["request"]})
        self.wait_log(f"BlockyOS panel open on surface {surface}")

    def do(self, *lines):
        with open(self.input, "a", encoding="utf-8") as file:
            file.write("".join(line + "\n" for line in lines))
        time.sleep(.12)

    def key(self, name, mod=0):
        self.do(f"key {SCAN[name]} 1 {mod}", f"key {SCAN[name]} 0 {mod}")

    def down(self, name, mod=0):
        self.do(f"key {SCAN[name]} 1 {mod}")

    def up(self, name, mod=0):
        self.do(f"key {SCAN[name]} 0 {mod}")

    def right_click(self):
        self.do("button 3 1 0 0", "button 3 0 0 0")

    def shot(self, name):
        path = self.out / f"{self.name}-{name}.png"
        path.unlink(missing_ok=True)
        self.do(f"shot {path}")
        self.wait(path.exists, f"screenshot {name}")
        return path

    def world(self, kind, **fields):
        self.serial += 1
        part = self.command.with_suffix(".part")
        part.write_text(json.dumps({"type": kind, "serial": self.serial, **fields}))
        part.rename(self.command)
        self.wait_log(f"FIXTURE did {self.serial}\n")

    def stand(self, pos, yaw=0, pitch=0):
        self.world("stand", pos=pos, yaw=yaw, pitch=pitch)
        time.sleep(.5)

    def cursor(self):
        lines = (self.out / f"{self.name}.err").read_text(errors="replace").splitlines()
        return [line for line in lines if line.startswith("TEST cursor")][-1].split()[-1]

    def log(self):
        return self.log_path.read_text(errors="replace") if self.log_path.exists() else ""

    def wait(self, ready, what, timeout=15):
        end = time.monotonic() + timeout
        while not ready():
            if time.monotonic() > end or self.proc.poll() is not None:
                raise Failure(f"timed out: {what} (exit {self.proc.poll()})")
            time.sleep(.02)

    def wait_log(self, text, count=1, timeout=30):
        self.wait(lambda: self.log().count(text) >= count, f"log says {text!r}", timeout)

    def greet(self):
        self.send({"type": "hello", "version": 4})
        self.send({"type": "surface_created", "surface": APP, "role": "app"})
        self.size = self.expect("resize", surface=APP)
        for bot in (SCOUT, MASON):
            self.send({"type": "surface_created", "surface": bot, "role": "bot"})
            check(self.expect("resize", surface=bot)["width"] == self.size["width"],
                  f"asks for the size of panel {bot}")
        self.width, self.height, self.scale = (self.size[k] for k in ("width", "height", "scale"))


def world_state(rev=1, jobs=3):
    return {
        "type": "world_state", "rev": rev,
        "settings": {"homes": True, "benches": True, "walk_up": "blocked", "build": "near_home"},
        "bots": [{"surface": SCOUT, "id": "scout", "name": "Scout", "look": "claude", "mood": "working",
                  "at": "job-1", "come": False},
                 {"surface": MASON, "id": "mason", "name": "Mason", "look": "codex", "mood": "idle",
                  "at": None, "come": False}],
        "jobs": [{"id": f"job-{i}", "bot": SCOUT, "project": "p1", "title": "Login rewrite " + "x" * 46,
                  "state": "working", "helpers": 2} for i in range(1, jobs + 1)],
        "projects": [{"id": "p1", "name": "shop", "finished": 14}], "board": 29, "library": 310}


def hud(needs=(), notes=(), **voice):
    return {"type": "hud", "needs": list(needs), "notes": list(notes),
            "voice": {"state": "off", "name": "", "level": 0, "text": "", **voice}}


def solid(width, height, bgr):
    return (bytes(bgr) + b"\xff") * (width * height)


def checker(width, height):
    """One-pixel black and white squares, which any scaling would turn grey."""
    even = (b"\x00\x00\x00\xff\xff\xff\xff\xff" * (width // 2 + 1))[:width * 4]
    odd = (b"\xff\xff\xff\xff\x00\x00\x00\xff" * (width // 2 + 1))[:width * 4]
    return ((even + odd) * (height // 2 + 1))[:width * 4 * height]


def test_world(e):
    e.wait_log("FIXTURE ready")
    e.send(world_state(7, jobs=48))
    e.wait_log("FIXTURE world_state 7 ")
    e.world("send", json='{"type":"ready"}')
    e.wait_log("FIXTURE world_state 7 ", 2)
    check(True, "world_state reaches the game, and again after ready")
    crowd = world_state(8, jobs=48)
    crowd["bots"] = [{**crowd["bots"][0], "surface": 10 + i, "id": f"bot-{i}", "name": "😀" * 24} for i in range(16)]
    crowd["jobs"] = [{**job, "bot": 10, "title": "😀" * 60} for job in crowd["jobs"]]
    crowd["projects"] = [{"id": f"p{i}", "name": "😀" * 40, "finished": 1} for i in range(32)]
    e.send(crowd)
    e.wait_log("FIXTURE world_state 8 ")
    size = int(e.log().split("FIXTURE world_state 8 bytes ")[1].split()[0])
    check(size <= len(json.dumps(crowd, ensure_ascii=False).encode()), "a full world named in emoji grows no larger on the way")
    e.send(world_state(9))
    e.wait_log("FIXTURE world_state 9 ")
    e.send({"type": "agent_request", "surface": SCOUT, "request": 5, "action": "come_here", "args": {}})
    result = e.expect("agent_result", surface=SCOUT, request=5)
    # The fixture leaves out the position, so the engine must not pass it on as valid.
    check(result["status"] == "invalid", "world tools still go through the game, and are checked")


def test_voice(e):
    # Yaw 0 looks along +z.
    e.stand([0, 0, 0])
    e.world("bots", list=[{"surface": SCOUT, "pos": [0, 0, 6]}, {"surface": MASON, "pos": [2, 0, 4]}])
    # The client may still be loading the stage.
    for _ in range(40):
        time.sleep(.25)
        e.key("v")
        if e.expect("voice", state="stop")["surface"]:
            break
    e.shot("bots")

    def hold(expected, what):
        e.down("v")
        check(e.expect("voice", state="start")["surface"] == expected, what)
        e.do(*[f"key {SCAN['v']} 1 0"] * 5)
        e.up("v")
        check(e.expect("voice")["surface"] == expected and e.messages[e.taken - 1]["state"] == "stop",
              "  repeats are ignored and release stops")

    hold(SCOUT, "voice goes to the bot under the crosshair")
    e.stand([0, 0, 0], yaw=-3, pitch=-20)
    hold(MASON, "voice goes to the nearest bot in view")
    e.stand([0, 0, 0], yaw=180)
    hold(None, "voice goes to nobody when no bot is in view")
    e.stand([0, 0, -5])
    hold(MASON, "voice reaches 10 blocks and no further")
    e.stand([0, 0, 0])
    for x in range(-3, 4):
        for y in range(4):
            e.world("node", pos=[x, y, 2], name="blockyos:brick")
    hold(None, "voice does not go through a wall")
    for x in range(-3, 4):
        for y in range(4):
            e.world("node", pos=[x, y, 2], name="air")
    e.down("v")
    e.expect("voice", state="start")
    e.key("esc")
    e.expect("voice", state="cancel", surface=SCOUT)
    e.up("v")
    check(not e.quiet({"voice"}), "Esc cancels, and release then says nothing")
    e.down("v")
    e.expect("voice", state="start")
    e.do("focus 0")
    e.expect("voice", state="cancel")
    e.do("focus 1")
    e.up("v")
    check(True, "losing the window cancels")
    e.send(hud())
    e.down("v")
    e.expect("voice", state="start")
    e.key("e")
    e.expect("voice", state="cancel")
    e.up("v")
    e.key("esc")
    check(True, "opening a menu cancels")


def test_keys(e):
    start = e.taken = len(e.messages)
    e.do(*[f"key {SCAN['n']} 1 0"] * 4, f"key {SCAN['n']} 0 0")
    e.expect("next")
    check(len([m for m in e.messages[start:] if m["type"] == "next"]) == 1, "N asks for the next bot once")
    e.key("tab")
    e.do(f"key {SCAN['super']} 1 0", f"key {SCAN['k']} 1 {SUPER}", f"key {SCAN['k']} 0 {SUPER}",
         f"key {SCAN['super']} 0 0")
    e.shot("after-tab-and-super-k")
    e.taken = len(e.messages)
    e.key("n")
    e.expect("next")
    check(True, "Tab and Command+K open nothing")


def test_forged(e):
    """The game may only open something right after a real click."""
    e.stand([0, 0, 4])
    time.sleep(.6)
    for forged in ('{"type":"talk","surface":2}', '{"type":"place","kind":"board"}',
                   '{"type":"place","kind":"shell","id":"x"}', '{"type":"talk"}', '[]', '{"type":"talk","surface":99}'):
        e.world("send", json=forged)
    check(not e.quiet({"focus", "place"}), "the game cannot open a panel or place without a click")
    e.world("node", pos=[0, 1, 5], name="bots_fixture:board")
    time.sleep(.4)
    e.right_click()
    check(e.expect("place") == {"type": "place", "kind": "bench", "id": "job-1"}, "a click on a bench reaches the host")
    e.world("node", pos=[0, 1, 5], name="air")
    time.sleep(.3)


def test_chest(e):
    e.world("node", pos=[0, 1, 5], name="blockyos:chest")
    time.sleep(.4)
    e.right_click()
    time.sleep(.6)
    e.shot("chest")
    e.taken = len(e.messages)
    e.key("n")
    e.key("esc")
    e.world("node", pos=[0, 1, 5], name="air")
    time.sleep(.4)
    check(not e.messages[e.taken:], "a chest opens over the world and keeps the keys")


def test_panel(e):
    e.right_click()
    focus = e.expect("focus")
    check(focus["surface"] == SCOUT, "a right-click on a bot asks for its panel")
    time.sleep(.2)
    e.shot("opening")
    e.send({"type": "focus_changed", "surface": SCOUT, "request": focus["request"]})
    e.wait_log("BlockyOS panel open on surface 2")
    motion = e.expect("pointer_motion")
    check((motion["x"], motion["y"]) == (e.width // 2, e.height // 2), "the pointer starts in the middle")
    e.frame(SCOUT, e.width, e.height, checker(e.width, e.height))
    check(e.cursor() == "shown", "the normal cursor is visible")

    width, height, at = pixels(e.shot("checker"))
    left, top = (width - e.width) // 2, (height - e.height) // 2
    for x, y in ((0, 0), (e.width - 2, 0), (e.width // 2, e.height // 3), (0, e.height - 2), (e.width - 2, e.height - 2)):
        square = [at(left + x + i, top + y + j) for j in (0, 1) for i in (0, 1)]
        white, black = (255, 255, 255), (0, 0, 0)
        want = [black, white, white, black] if (x + y) % 2 == 0 else [white, black, black, white]
        if square != want:
            raise Failure(f"panel is scaled or shifted at {x},{y}: {square}")
    check(True, f"the panel is drawn pixel for pixel at {e.width}x{e.height}, scale {e.scale}")

    e.frame(SCOUT, e.width, e.height, solid(e.width, e.height, (0, 0, 200)))
    e.frame(SCOUT, e.width, e.height, solid(e.width, e.height, (200, 0, 0)),
            damage={"x": 100, "y": 60, "width": 50, "height": 40})
    _, _, at = pixels(e.shot("damage"))
    inside = [at(left + x, top + y) for x, y in ((100, 60), (149, 99))]
    outside = [at(left + x, top + y) for x, y in ((99, 60), (150, 99), (100, 59), (149, 100))]
    check(inside == [(0, 0, 200)] * 2 and outside == [(200, 0, 0)] * 4, "damage uploads only its rectangle")
    e.frame(SCOUT, e.width, e.height, solid(e.width, e.height, (40, 40, 40)),
            damage={"x": e.width, "y": 0, "width": 50, "height": 40})
    _, _, at = pixels(e.shot("bad-damage"))
    check(at(left, top) == (40, 40, 40), "damage outside the frame means the whole frame")

    part = {"x": 300, "y": 200, "width": 31, "height": 7}
    e.frame(SCOUT, e.width, e.height, solid(31, 7, (0, 200, 0)), damage=part)
    _, _, at = pixels(e.shot("packed"))
    inside = [at(left + x, top + y) for x, y in ((300, 200), (330, 206))]
    outside = [at(left + x, top + y) for x, y in ((299, 200), (331, 206), (300, 199), (330, 207))]
    check(inside == [(0, 200, 0)] * 2 and outside == [(40, 40, 40)] * 4, "a frame may carry only its damage")

    for text in ("h", "é", "日本", "👍🏽"):
        e.do(f"text {text}")
        check(e.expect("text") == {"type": "text", "surface": SCOUT, "text": text}, f"text {text}")
    start = e.taken
    e.do(f"key {SCAN['a']} 1 0", "text a", f"key {SCAN['a']} 0 0")
    time.sleep(.1)
    got = [(m["type"], m.get("text", m.get("keycode"))) for m in e.messages[start:]]
    check(got == [("key", EVDEV["a"]), ("text", "a"), ("key", EVDEV["a"])], "a key press sends its key and its text once")
    e.down("super")
    e.do(f"key {SCAN['v']} 1 {SUPER}", "text v", f"key {SCAN['v']} 0 {SUPER}")
    e.up("super")
    e.expect("key", keycode=EVDEV["super"], state="pressed")
    e.expect("key", keycode=EVDEV["v"], state="pressed")
    e.expect("key", keycode=EVDEV["super"], state="released")
    check(not [m for m in e.messages[start:] if m.get("text") == "v"], "Command+V is a key and not text")
    start = e.taken
    e.do("edit ´", f"key {SCAN['e']} 1 0", "text é", f"key {SCAN['e']} 0 0")
    e.expect("text", text="é")
    check(not [m for m in e.messages[start:] if m["type"] == "key"], "a dead key does not also send the key it changes")
    e.down("backspace")
    e.do(*[f"key {SCAN['backspace']} 1 0"] * 3)
    e.up("backspace")
    presses = [m for m in e.messages if m["type"] == "key" and m["keycode"] == EVDEV["backspace"]]
    check([m["state"] for m in presses] == ["pressed"] * 4 + ["released"], "a held key repeats for the panel")

    # Window events are in points, and the panel is in pixels.
    def point(x, y):
        return f"{round((left + x) / e.scale)} {round((top + y) / e.scale)}"
    e.do(f"move {point(200, 100)} 0 0")
    motion = e.expect("pointer_motion")
    check(abs(motion["x"] - 200) < 2 and abs(motion["y"] - 100) < 2, "pointer position in panel pixels")
    e.do(f"button 1 1 {point(200, 100)}", f"move {point(-60, 100)} 0 0", f"button 1 0 {point(-60, 100)}")
    e.expect("pointer_button", button=0x110, state="pressed")
    check(e.expect("pointer_motion")["x"] < 0, "a drag may leave the panel")
    e.expect("pointer_button", button=0x110, state="released")
    e.do(f"button 1 1 {point(-60, 100)}", f"button 1 0 {point(-60, 100)}", f"move {point(-80, 100)} 0 0")
    check(not e.quiet({"pointer_button", "pointer_motion"}, .2), "clicks outside the panel do nothing")
    e.do(f"move {point(300, 200)} 0 0", "wheel 0 -0.3", "wheel 0.5 0")
    axis = e.expect("pointer_axis")
    if not axis["horizontal"]:
        axis["horizontal"] = e.expect("pointer_axis")["horizontal"]
    check(abs(axis["vertical"] - 3 * e.scale) < .01 and abs(axis["horizontal"] - 5 * e.scale) < .01,
          "a trackpad scrolls smoothly, both ways")
    time.sleep(1.1)
    e.do("wheel 0 1")
    check(e.expect("pointer_axis")["vertical"] == -40 * e.scale, "one click of a wheel scrolls 40 points up")

    e.down("shift")
    e.do("focus 0")
    e.expect("key", keycode=EVDEV["shift"], state="released")
    check(not [m for m in e.messages[e.taken:] if m["type"] == "focus"], "the panel stays when another app is in front")
    e.do("focus 1")

    e.key("esc")
    check(e.expect("focus")["surface"] is None, "Esc closes the panel")
    e.send({"type": "focus_changed", "surface": None})
    time.sleep(.3)
    before = e.shot("closed")
    check(e.cursor() == "hidden", "walking hides the cursor again")
    return before


def test_open(e):
    e.down("v")
    e.expect("voice", state="start")
    e.send({"type": "open", "surface": APP})
    e.confirm(APP)
    e.do(f"key {SCAN['v']} 1 0", "text v", f"key {SCAN['v']} 1 0", "text v")
    e.up("v")
    e.expect("voice", state="stop")
    check(not [m for m in e.messages[e.taken - 8:] if m["type"] == "text"], "a key held since walking does not type")
    e.send({"type": "open", "surface": MASON})
    check(not e.quiet({"focus"}), "open is ignored while a panel is open")
    e.send({"type": "focus_changed", "surface": None})
    time.sleep(.3)
    e.key("n")
    e.expect("next")
    check(True, "the host can close the panel")
    e.key("e")
    time.sleep(.3)
    e.send({"type": "open", "surface": APP})
    check(not e.quiet({"focus"}), "open is ignored while a menu is open")
    e.key("esc")
    time.sleep(.3)
    e.do("focus 0")
    e.send({"type": "open", "surface": APP})
    e.confirm(APP)
    e.do("focus 1")
    check(True, "open works while another app is in front")
    e.send({"type": "surface_destroyed", "surface": APP})
    time.sleep(.2)
    e.key("n")
    e.expect("next")
    check(True, "a destroyed surface closes its panel")
    e.send({"type": "surface_created", "surface": APP, "role": "app"})
    e.expect("resize", surface=APP)


def test_resize(e, args):
    e.taken = len(e.messages)
    e.do(f"size {round(args.width / e.scale) - 100} {round(args.height / e.scale) - 60}")
    sizes = {e.expect("resize")["surface"] for _ in range(3)}
    check(sizes == {APP, SCOUT, MASON}, "a new window size asks every panel to follow")
    time.sleep(.4)
    check(not e.quiet({"resize"}), "  once")
    e.do(f"size {round(args.width / e.scale)} {round(args.height / e.scale)}")
    for _ in range(3):
        e.expect("resize")


def test_hud(e):
    e.stand([0, 0, 0])
    scout = {"surface": SCOUT, "name": "Scout", "text": "Wants to run a command"}
    notes = [{"id": "1", "name": "Mason", "text": "Finished Login rewrite"},
             {"id": "2", "name": "Scout", "text": "Finished the invoice export, and there are two things "
              "in it that you should look at before it goes out to anybody"}]
    e.send(hud([scout, {**scout, "name": "Mason"}], notes))
    time.sleep(.8)
    e.shot("hud-needs")
    e.down("v")
    e.expect("voice", state="start")
    for i in range(45):
        e.send(hud([scout], notes, state="listening", name="Scout", level=abs((i * 7 % 20) / 20 - .3),
                   text="Please look at the login page and tell me why the button is grey. "
                   "It worked on Friday, before we changed the colours, so it may be the theme."[:i * 5]))
        time.sleep(.04)
    e.shot("hud-listening")
    e.up("v")
    e.send(hud([scout], [], state="transcribing", name="Scout", text="Please look at the login page"))
    time.sleep(.3)
    e.shot("hud-transcribing")
    e.send(hud())
    e.key("esc")
    time.sleep(.5)
    e.shot("pause")
    e.key("esc")
    time.sleep(.4)


def test_malformed(e):
    good = {"type": "frame", "surface": APP, "serial": 1, "width": 2, "height": 2, "stride": 8, "format": "xrgb8888"}
    bad = {
        "broken JSON": lambda: e.send(None, raw=b'{"type":'),
        "JSON nested too deeply": lambda: e.send(None, raw=b'{"a":' * 5000 + b"1" + b"}" * 5000),
        "an empty header": lambda: e.conn.sendall(struct.pack("<II", 0, 0)),
        "a huge header": lambda: e.conn.sendall(struct.pack("<II", 1 << 20, 0)),
        "a huge payload": lambda: e.conn.sendall(struct.pack("<II", 20, 1 << 30)),
        "an unknown type": lambda: e.send({"type": "launch"}),
        "a catalog": lambda: e.send({"type": "catalog_sync", "entries": []}),
        "a second hello": lambda: e.send({"type": "hello", "version": 4}),
        "a payload on hud": lambda: e.send(hud(), b"1234"),
        "hud with text for a list": lambda: e.send({"type": "hud", "needs": "all"}),
        "a surface twice": lambda: e.send({"type": "surface_created", "surface": SCOUT, "role": "bot"}),
        "an unknown role": lambda: e.send({"type": "surface_created", "surface": 9, "role": "terminal"}),
        "a frame for no surface": lambda: e.send({**good, "surface": 9}, bytes(16)),
        "a short frame": lambda: e.send(good, bytes(12)),
        "damage without a first frame": lambda: e.send(
            {**good, "damage": {"x": 0, "y": 0, "width": 1, "height": 1}}, bytes(4)),
        "a frame that is too wide": lambda: e.send({**good, "width": 9000, "stride": 36000, "height": 1}, bytes(36000)),
        "world_state without rev": lambda: e.send({"type": "world_state"}),
        "world_state without its lists": lambda: e.send({"type": "world_state", "rev": 1}),
        "17 bots": lambda: e.send({**world_state(), "bots": [{}] * 17}),
        "bots as text": lambda: e.send({**world_state(), "bots": ["x"]}),
        "a request for the app panel": lambda: e.send(
            {"type": "agent_request", "surface": APP, "request": 1, "action": "come_here", "args": {}}),
    }
    for what, act in bad.items():
        act()
        if not e.closed.wait(5):
            raise Failure(f"kept the connection after {what}")
        e.conn.close()
        e.accept_again()
    check(True, f"{len(bad)} malformed messages each end the connection, and it comes back")


def test_cancel(e):
    """The bot must not keep walking for a host that is gone."""
    e.send({"type": "agent_request", "surface": SCOUT, "request": 77, "action": "walk_to", "args": {"x": 1, "y": 60, "z": 1}})
    e.wait_log("FIXTURE request walk_to")
    e.conn.close()
    e.wait_log("FIXTURE cancel 77")
    e.accept_again()
    check(True, "a lost connection cancels what a bot was asked to do")


def greet_quietly(self):
    with contextlib.redirect_stdout(open(os.devnull, "w")):
        self.greet()


def accept_again(self):
    self.listener.settimeout(5)
    self.conn, _ = self.listener.accept()
    self.conn.settimeout(20)
    self.closed, self.messages, self.taken = threading.Event(), [], 0
    threading.Thread(target=self.read, args=(self.conn, self.closed, self.messages), daemon=True).start()
    self.greet_quietly()


Engine.greet_quietly = greet_quietly
Engine.accept_again = accept_again


def frame_times(path):
    values = sorted(float(v) for v in path.read_text().split())
    return (f"{len(values)} frames, median {statistics.median(values):.2f} ms, "
            f"p95 {values[int(len(values) * .95)]:.2f}, p99 {values[int(len(values) * .99)]:.2f}, max {values[-1]:.2f}")


def test_speed(e, seconds=8):
    """A 1600x1200 panel at 60 fps, as an animated conversation would send it."""
    width, height = 1600, 1200
    e.stand([0, 0, 0])
    images = [checker(width, height), solid(width, height, (30, 60, 90))]
    e.send({"type": "open", "surface": SCOUT})
    e.confirm(SCOUT)
    e.frame(SCOUT, width, height, images[1])
    results = {}
    damage = {"x": 400, "y": 400, "width": 800, "height": 400}
    for name, extra in (("no updates", None), ("full frames", {}), ("800x400 damage", {"damage": damage})):
        path = e.out / f"{e.name}-frames.txt"
        e.do(f"frames {path}")
        sent, late = 0, []
        start = time.monotonic()
        while time.monotonic() - start < seconds:
            due = start + sent / 60
            time.sleep(max(0, due - time.monotonic()))
            if extra is not None:
                before = time.monotonic()
                data = images[sent % 2]
                e.frame(SCOUT, width, height, data[:800 * 400 * 4] if extra else data, **extra)
                late.append((time.monotonic() - before) * 1000)
            sent += 1
        e.do("frames")
        time.sleep(.2)
        results[name] = frame_times(path)
        rate = f", {sent / seconds:.0f} panel frames/s, send to ack median {statistics.median(late):.1f} ms" if late else ""
        print(f"MEASURED {e.name} {width}x{height} {name}: {results[name]}{rate}", flush=True)
    e.key("esc")
    e.expect("focus", surface=None)


def test_quit(e):
    e.do("quit")
    e.wait_exit = e.proc.wait(20)
    check(e.wait_exit == 0, "Command+Q quits cleanly")


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--game", type=Path, default=ROOT / "games/blockyos", help="the BlockyOS game folder")
    parser.add_argument("--engine", default=ROOT / "bin/luanti-test-input")
    parser.add_argument("--out", type=Path, required=True, help="logs and screenshots")
    parser.add_argument("--width", type=int, default=2560, help="window size in pixels")
    parser.add_argument("--height", type=int, default=1440)
    parser.add_argument("--normal", action="store_true", help="one pixel per point, as on an ordinary display")
    parser.add_argument("--limit", type=int, default=150, help="seconds before a run is killed")
    parser.add_argument("--conf", default="", help="more client settings, separated by ;")
    parser.add_argument("--send-buffer", type=int, help="bytes, if the host can set it")
    parser.add_argument("--only", choices=("speed", "legacy", "checks"))
    args = parser.parse_args()
    args.out = args.out.resolve()
    args.out.mkdir(parents=True, exist_ok=True)

    if args.only in (None, "checks"):
        with contextlib.closing(Engine(args, "v4")) as e:
            e.accept()
            e.greet()
            print(f"panel {e.size}")
            test_world(e)
            test_voice(e)
            test_keys(e)
            test_forged(e)
            test_chest(e)
            test_panel(e)
            test_open(e)
            test_resize(e, args)
            test_hud(e)
            test_malformed(e)
            test_cancel(e)
            test_quit(e)
            errors = [line for line in e.log().splitlines() if "ERROR" in line and "bridge message refused" not in line]
            check(not errors, f"no errors in the log {errors[:3]}")
    if args.only in (None, "speed"):
        with contextlib.closing(Engine(args, "speed")) as e:
            e.accept()
            e.greet()
            e.wait_log("FIXTURE ready")
            test_speed(e)
    if args.only in (None, "legacy"):
        with contextlib.closing(Engine(args, "v2", bots=False)) as e:
            e.accept(version=2)
            e.send({"type": "hello", "version": 2})
            e.wait_log("FIXTURE ready")
            e.taken = len(e.messages)
            e.key("n")
            e.key("v")
            check(not e.quiet({"next", "voice"}), "older versions send no bot messages")
            e.send({"type": "surface_created", "surface": 1, "app_key": "terminal", "instance_token": "p0:60:0"})
            e.frame(1, 4, 4, bytes(64))
            e.send({"type": "frame", "surface": 1, "serial": 9, "width": 4, "height": 4, "stride": 16,
                    "format": "xrgb8888", "damage": {"x": 0, "y": 0, "width": 2, "height": 2}}, bytes(16))
            check(e.closed.wait(5), "older versions refuse a frame that carries only its damage")
            e.key("tab")
            e.shot("apps")
    print("PASS")


if __name__ == "__main__":
    main()
