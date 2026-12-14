#!/usr/bin/python3
"""Off-device test of esp32dash.py's port handling, with pty fakes instead of panels (no hardware is opened).

    /usr/bin/python3 host/test_esp32dash.py        about 2 minutes; exit status 0 = all checks passed

The daemon runs in this process (media, audio and weather stubbed out: no D-Bus, no pactl, no network)
and scans a temporary directory that plays /dev/serial/by-path: each `*-port0` symlink points at the
slave of a pty whose master is a fake board. A fake notices the daemon opening and closing its port,
answers like the firmware does, and records every byte it is sent:
  dash         says READY dash at boot and again every 3 s while the host is silent (with heap and rst=
               fields, which the daemon must not mind)
  dash, old    says READY dash only at boot, so it is silent until reset
  room         another project's board: READY room at boot (a board with a 115200 console reads as garbage
               at 460800, so the "silent" variant is what such a board looks like)
`reset_on_open` fakes the board rebooting whenever the port opens (what a host that toggles DTR and RTS on open would cause).
A pty has no DTR/RTS, so the daemon's reset pulse is hooked here and reboots the fake instead.
No real D-Bus either: the SIGTERM shutdown check reads faked systemd states (any real bus connection: exit 95), and
nothing can reach the live daemon's CS2 port and so its journal (exit 98), nor 1.1.1.1 (exit 93: the connection health's
probe thread is stubbed with a fixed N line).
Swapping the one USB cable = removing a symlink and pointing it at a new pty.
"""
import glob
import importlib.util
import os
import pty
import re
import select
import signal
import sys
import tempfile
import threading
import time

HERE = os.path.dirname(os.path.abspath(__file__))
spec = importlib.util.spec_from_file_location("esp32dash", os.path.join(HERE, "esp32dash.py"))
dash = importlib.util.module_from_spec(spec)
spec.loader.exec_module(dash)

# ---- hard guards: this test must never touch the real panel or the live daemon ----
LIVE_GSI_PORT = dash.GSI_PORT  # the live service's listener (3911)
TEST_ROOT = os.path.realpath(tempfile.gettempdir())
import serial  # noqa: E402  (the daemon imports it too; the guard below wraps every open)
_real_open = serial.Serial.open


def _guarded_open(self):
    real = os.path.realpath(self.port or "")
    if not (real.startswith("/dev/pts/") or real.startswith(TEST_ROOT + "/")):
        print("FATAL: the test tried to open %s (-> %s), not a pty or a temp file; aborting" % (self.port, real),
              flush=True)
        os._exit(97)
    return _real_open(self)


serial.Serial.open = _guarded_open


import socket  # noqa: E402
_real_connect, _real_connect_ex = socket.socket.connect, socket.socket.connect_ex


def _no_live_port(addr):
    if isinstance(addr, tuple) and len(addr) >= 2 and addr[1] == LIVE_GSI_PORT:
        print("FATAL: the test tried to reach the live daemon's port %d; aborting" % LIVE_GSI_PORT, flush=True)
        os._exit(98)
    if isinstance(addr, tuple) and addr and addr[0] == dash.NET_TARGET:
        print("FATAL: the test tried to reach %s; aborting" % dash.NET_TARGET, flush=True)
        os._exit(93)


socket.socket.connect = lambda self, addr: (_no_live_port(addr), _real_connect(self, addr))[1]
socket.socket.connect_ex = lambda self, addr: (_no_live_port(addr), _real_connect_ex(self, addr))[1]
_real_sendto = socket.socket.sendto
socket.socket.sendto = lambda self, data, *a: (_no_live_port(a[-1]), _real_sendto(self, data, *a))[1]
import jeepney.io.blocking  # noqa: E402  (the daemon imports it lazily, from this module)


def _no_dbus(*args, **kw):
    print("FATAL: the test tried to open a real D-Bus connection; aborting", flush=True)
    os._exit(95)


jeepney.io.blocking.open_dbus_connection = _no_dbus


def _guard_port(port):
    if port == LIVE_GSI_PORT:
        print("FATAL: the test is about to use the live daemon's port %d; aborting" % port, flush=True)
        os._exit(98)
    return port

T0 = time.monotonic()
events = []
fails = []


def say(msg):
    line = "[%6.2f] %s" % (time.monotonic() - T0, msg)
    events.append(line)
    print(line, flush=True)


def check(name, ok, detail=""):
    print(("  ok    " if ok else "  FAIL  ") + name + (" (%s)" % detail if detail else ""), flush=True)
    if not ok:
        fails.append(name)


class Fake:
    all = {}  # pts path -> Fake

    def __init__(self, name, kind, beacon=False, reset_on_open=False, silent=False):
        self.name, self.kind, self.beacon, self.reset_on_open, self.silent = name, kind, beacon, reset_on_open, silent
        self.master, slave = pty.openpty()
        self.pts = os.ttyname(slave)
        os.close(slave)  # from now on only the daemon has the slave open
        self.opens = self.resets = 0
        self.rx = b""
        self.is_open = False
        self.banner_at = None   # monotonic time of the next banner (a boot in progress)
        self.last_banner = self.last_rx = 0.0
        self.alive = True
        Fake.all[self.pts] = self
        threading.Thread(target=self._run, daemon=True).start()

    def banner(self):
        if self.beacon and self.kind == "dash":  # a READY line, heap and rst= fields included
            return (b"READY dash fake heap int=132283/90112 min=100252 psram=6139704 lvgl_stack_free=9648"
                    b" rst=POWERON\n")
        return ("READY %s %s\n" % (self.kind, "fake" if self.beacon else "old-fake")).encode()

    def reboot(self):
        self.resets += 1
        self.banner_at = time.monotonic() + 0.3

    def lines(self):
        return [ln for ln in self.rx.split(b"\n") if ln]

    def _run(self):
        p = select.poll()
        p.register(self.master, select.POLLIN)
        while self.alive:
            ev = dict(p.poll(10)).get(self.master, 0)
            now = time.monotonic()
            opened = not ev & select.POLLHUP
            if opened and not self.is_open:
                self.opens += 1
                say("%s: port opened (%d)" % (self.name, self.opens))
                self.last_rx = now
                if self.reset_on_open:
                    self.reboot()
            elif not opened and self.is_open:
                say("%s: port closed" % self.name)
            self.is_open = opened
            if not opened:
                time.sleep(0.01)
                continue
            if ev & select.POLLIN:
                try:
                    data = os.read(self.master, 65536)
                except OSError:
                    data = b""
                if data:
                    self.rx += data
                    self.last_rx = now
            if self.silent:
                continue
            if self.banner_at is not None and now >= self.banner_at:
                self.banner_at = None
                self._send()
            elif self.beacon and now - self.last_rx >= 3 and now - self.last_banner >= 3:
                self._send()

    def _send(self):
        os.write(self.master, b"\xe0\x00\xf8 rom garbage " + self.banner())
        self.last_banner = time.monotonic()

    def unplug(self):
        self.alive = False
        time.sleep(0.05)
        os.close(self.master)


class Port:
    """One physical USB port in a fake /dev/serial/by-path."""

    def __init__(self, d, name):
        self.link = os.path.join(d, "pci-0000:0c:00.0-usb-0:%s:1.0-port0" % name)
        self.fake = None

    def plug(self, fake):
        self.unplug()
        os.symlink(fake.pts, self.link)
        self.fake = fake
        say("plugged %s into %s" % (fake.name, os.path.basename(self.link)))

    def unplug(self):
        if self.fake is None:
            return
        os.unlink(self.link)
        self.fake.unplug()
        say("unplugged %s" % self.fake.name)
        self.fake = None


# ---- the daemon, in-process, with its PC-side sources stubbed ----
class StubMedia:
    def __init__(self, *_):
        self.media, self.force = self, False

    def resync(self):
        pass

    def line(self, now):
        return None

    def pump(self, n=0):
        return None

    def command(self, cmd):
        pass


class StubAudio:
    force = False

    def fd(self, now):
        return None

    def deadline(self):
        return None

    def readable(self, now):
        pass

    def poll(self, now):
        return None

    def command(self, cmd):
        pass


class StubWeather:
    def start(self):
        pass

    def pending(self, ver):
        return None


class StubNet:
    def __init__(self, target=None):
        pass

    def start(self):
        pass

    def pending(self, ver):
        return ("N 23 0", 1) if ver != 1 else None


pulses = []
real_pulse = dash.pulse_reset


def hooked_pulse(ser):
    try:
        real_pulse(ser)  # on a pty the modem-line ioctls fail: the daemon must carry on regardless
        say("pulse_reset: no error on a pty?")
    except OSError as e:
        say("pulse_reset raised %s on the pty, as expected" % type(e).__name__)
    fake = Fake.all.get(os.path.realpath(ser.port))
    pulses.append(fake.name if fake else ser.port)
    if fake:
        fake.reboot()
    raise OSError("pty: no modem lines")  # what the real one does on a pty


dash.MediaSync, dash.Media, dash.Audio, dash.Weather, dash.NetHealth = (StubMedia, lambda: None, StubAudio, StubWeather,
                                                                          StubNet)
dash.pulse_reset = hooked_pulse
dash.event = lambda msg: say("daemon: " + msg)
real_log = dash.log
dash.log = lambda key, msg: (say("daemon %s: %s" % (key, msg)), real_log(key, msg))


dash.GSI_PORT = 0  # each test daemon's CS2 listener on a free port, never the real one
dash.C4AUDIO = None  # never the beep listener (CS2 audio capture) in a test
dash.BOMB_CAL_FILE = os.path.join(tempfile.mkdtemp(prefix="bomb-cal-"), "cal.json")  # never the real calibration
dash.LAST_MATCH_FILE = os.path.join(tempfile.mkdtemp(prefix="last-match-"), "last_match.json")  # never the real one


def start_daemon(d, reset_silent):
    """Returns the daemon's CS2 listener (on a free port)."""
    pattern = os.path.join(d, "*-port0")
    if not os.path.realpath(d).startswith(TEST_ROOT + "/"):
        print("FATAL: scan directory %s is not a temp dir; aborting" % d, flush=True)
        os._exit(96)
    gsi = dash.Gsi()
    gsi.start()
    _guard_port(gsi.port)
    threading.Thread(target=dash.run_serial, args=(dash.Sensors(), lambda: pattern, reset_silent, gsi),
                     daemon=True).start()
    return gsi


def wait_for(cond, seconds):
    end = time.monotonic() + seconds
    while time.monotonic() < end:
        if cond():
            return True
        time.sleep(0.05)
    return cond()


def fed(fake):
    ls = fake.lines()
    return (len(ls) >= 4 and ls[0] == b"PWR on" and ls[1].startswith(b"T")
            and sum(ln.startswith(b"S{") for ln in ls) >= 2)


def main():
    d = tempfile.mkdtemp(prefix="by-path-")
    d2 = tempfile.mkdtemp(prefix="by-path-noreset-")
    front, back = Port(d, "7"), Port(d, "4")
    gsi = start_daemon(d, reset_silent=True)

    print("\n1. another project's board on the cable (READY room readable): opened once, never written, left alone")
    room = Fake("room", "room", reset_on_open=True)
    front.plug(room)
    check("room said READY and was left alone", wait_for(lambda: any("left alone" in e for e in events), 6))
    time.sleep(10)
    check("room: opened once in 10 s", room.opens == 1, "%d opens" % room.opens)
    check("room: zero bytes written", room.rx == b"", repr(room.rx[:40]))
    check("room: no reset pulse", "room" not in pulses)

    print("\n2. cable to the desk (no reset on open, repeats READY): fed, no reset at all")
    desk = Fake("desk-repeat", "dash", beacon=True)
    front.plug(desk)
    t = time.monotonic()
    check("desk-repeat: fed (T first, then S lines)", wait_for(lambda: fed(desk), 9), "%.1f s" % (time.monotonic() - t))
    check("desk-repeat: opened once, never reset", desk.opens == 1 and desk.resets == 0 and not pulses)
    check("desk-repeat: its READY, rst= field and all, lands in the journal",
          any("panel READY: READY dash fake heap int=132283/90112" in e and e.endswith(" rst=POWERON")
              for e in events))
    n = len(desk.lines())
    time.sleep(3)
    check("desk-repeat: still fed 3 s later", len(desk.lines()) > n)
    check("desk-repeat: the connection health (N) once after its READY, then only on a change",
          desk.lines().count(b"N 23 0") == 1, desk.lines().count(b"N 23 0"))

    print("\n3. cable back to the other board, silent this time (a 115200 console read at 460800): one reset, then left alone")
    room2 = Fake("room-silent", "room", silent=True)
    front.plug(room2)
    check("room-silent: reset pulse after 5 s of silence", wait_for(lambda: "room-silent" in pulses, 12))
    check("room-silent: left alone", wait_for(lambda: sum("left alone" in e for e in events) >= 2, 10))
    time.sleep(10)
    check("room-silent: opened once", room2.opens == 1, "%d opens" % room2.opens)
    check("room-silent: zero bytes written", room2.rx == b"", repr(room2.rx[:40]))
    check("room-silent: one pulse in total", pulses.count("room-silent") == 1)

    print("\n4. a panel that says READY only at boot: silent, one reset pulse, then fed")
    old = Fake("desk-boot-only", "dash")
    front.plug(old)
    check("desk-boot-only: fed after one pulse", wait_for(lambda: fed(old), 16) and pulses.count("desk-boot-only") == 1)
    check("desk-boot-only: nothing written before its READY, then PWR on and T",
          old.lines()[0] == b"PWR on" and old.lines()[1].startswith(b"T"))

    print("\n5. a board that reboots whenever the port opens (if the no-reset open did not work)")
    rr = Fake("desk-reset-on-open", "dash", reset_on_open=True)
    front.plug(rr)
    check("desk-reset-on-open: fed, no pulse", wait_for(lambda: fed(rr), 10) and "desk-reset-on-open" not in pulses)
    check("desk-reset-on-open: one open, one reboot", rr.opens == 1 and rr.resets == 1, "%d/%d" % (rr.opens, rr.resets))

    print("\n6. two boards at once (other board on port 4, desk on port 7): the desk is fed, the other board left alone")
    front.unplug()
    time.sleep(3)
    room3 = Fake("room-port4", "room", reset_on_open=True)
    desk2 = Fake("desk-port7", "dash", beacon=True)
    back.plug(room3)
    front.plug(desk2)
    check("desk-port7: fed", wait_for(lambda: fed(desk2), 15))
    time.sleep(4)
    check("room-port4: at most one open, zero bytes", room3.opens <= 1 and room3.rx == b"", "%d opens" % room3.opens)
    back.unplug()
    front.unplug()

    print("\n7. a node that fails to open (not a tty): retried with backoff 5, 10, 20 s, no thrash")
    bad = os.path.join(d, "pci-0000:0c:00.0-usb-0:9:1.0-port0")
    with open(os.path.join(d, "not-a-tty"), "w") as f:
        f.write("x")
    os.symlink(os.path.join(d, "not-a-tty"), bad)
    t = time.monotonic()
    time.sleep(25)
    tries = [e for e in events if "usb-0:9" in e and "opening" in e]
    check("bad node: 2-3 opens in 25 s", 2 <= len(tries) <= 3, "%d opens" % len(tries))
    os.unlink(bad)

    print("\n8. --no-reset: the silent board gets no pulse either")
    start_daemon(d2, reset_silent=False)
    p2 = Port(d2, "7")
    room4 = Fake("room-noreset", "room", silent=True)
    p2.plug(room4)
    check("room-noreset: left alone without a pulse",
          wait_for(lambda: any(d2 in e and "left alone" in e for e in events), 12) and "room-noreset" not in pulses)
    time.sleep(8)
    check("room-noreset: opened once, zero bytes, no reset", room4.opens == 1 and room4.rx == b"" and room4.resets == 0,
          "%d opens" % room4.opens)
    p2.unplug()

    print("\n9. CS2 bomb timer, end to end: a game state post becomes a B line on the panel's port")
    import json
    import urllib.request

    def gsi_post(bomb, rnd_phase="live"):
        body = {"provider": {"appid": 730}, "auth": {"token": dash.GSI_TOKEN},
                "map": {"mode": "competitive", "phase": "live", "round": 7}, "round": {"phase": rnd_phase}}
        if bomb:
            body["round"]["bomb"] = bomb
        req = urllib.request.Request("http://127.0.0.1:%d/" % _guard_port(gsi.port), data=json.dumps(body).encode())
        return urllib.request.urlopen(req, timeout=2).status

    desk3 = Fake("desk-bomb", "dash", beacon=True)
    front.plug(desk3)
    check("desk-bomb: fed", wait_for(lambda: fed(desk3), 12))
    check("after READY: the last matches (L, none yet in a fresh state file)", b'\nL{"m":[]}\n' in desk3.rx)
    gsi_post(None)
    t = time.monotonic()
    gsi_post("planted")
    got = wait_for(lambda: b"B planted 0 40000" in desk3.rx, 2)
    check("plant -> B planted on the panel's port", got, "%.1f ms after the post" % ((time.monotonic() - t) * 1000))
    gsi_post("planted")
    time.sleep(1.5)
    check("a repeat of the same state sends nothing more", desk3.rx.count(b"B planted") == 1)
    desk4 = Fake("desk-bomb-2", "dash", beacon=True)
    front.plug(desk4)  # the panel reconnects mid-countdown
    check("a panel that joins mid-countdown gets the elapsed time",
          wait_for(lambda: re.search(rb"B planted (\d+) 40000", desk4.rx), 12))
    m = re.search(rb"B planted (\d+) 40000", desk4.rx)
    check("... which is plausible", m and 1500 < int(m.group(1)) < 15000, m.group(1) if m else None)
    gsi_post("defused", "over")
    check("defuse -> B clear defused", wait_for(lambda: b"B clear defused" in desk4.rx, 2))
    check("CS2 posting: G cs2 on the panel's port (no map name in these posts)", b"\nG cs2\n" in desk4.rx)

    def dota_post(clock):  # Dota 2 on the same listener, told apart by provider.appid
        body = {"provider": {"name": "Dota 2", "appid": 570}, "auth": {"token": dash.dota.DOTA_TOKEN},
                "map": {"matchid": "1", "clock_time": clock, "game_time": clock + 90, "daytime": True,
                        "game_state": "DOTA_GAMERULES_STATE_GAME_IN_PROGRESS", "paused": False}}
        req = urllib.request.Request("http://127.0.0.1:%d/" % _guard_port(gsi.port), data=json.dumps(body).encode())
        return urllib.request.urlopen(req, timeout=2).status

    ROSH = dash.dota.load_timers()[0]["roshan"]  # the shipped file's respawn window (Turbo or All Pick)
    dota_post(1500)
    check("a Dota post: G dota, then its D line", wait_for(lambda: re.search(rb"\nG dota\nD\{\"st\":\"game\",\"c\":1500,", desk4.rx), 2))
    os.write(desk4.master, b"CMD rosh\n")
    check("CMD rosh: a D line with the tapped Roshan window",
          wait_for(lambda: re.search(rb"\"ro\":\[4,%d\d,%d\d\]" % ((1500 + ROSH["min"]) // 10, (1500 + ROSH["max"]) // 10),
                                     desk4.rx), 2))
    os.write(desk4.master, b"HEAP int=131000/120000 min=110000 psram=6000000 lvgl_stack_free=5000 up=5min"
                           b" rst=BROWNOUT fr=24/38/52ms iv=33/49/66ms n=812\n")
    check("a HEAP line from the panel lands in the journal unchanged, rst= and the frame times and all",
          wait_for(lambda: any(e.endswith("] daemon: panel HEAP int=131000/120000 min=110000 psram=6000000"
                                          " lvgl_stack_free=5000 up=5min rst=BROWNOUT fr=24/38/52ms iv=33/49/66ms n=812")
                               for e in events), 2))
    os.write(desk4.master, b"ERR bomb\nERR bomb\nERR json\nERR bomb\n")
    check("panel ERR lines in the journal, each kind at most every 10 s",
          wait_for(lambda: any(e.endswith("panel ERR json") for e in events), 2)
          and [e.split("] ", 1)[1] for e in events if "panel ERR" in e] == ["daemon: panel ERR bomb",
                                                                              "daemon: panel ERR json"],
          [e for e in events if "panel ERR" in e])
    front.unplug()

    print("\n10. SIGTERM: PWR off for a shutdown or logout, nothing for a restart/stop (systemd states faked)")
    from jeepney import new_error, new_method_return
    from jeepney.low_level import HeaderFields
    desk5 = Fake("desk-sigterm", "dash", beacon=True)
    front.plug(desk5)
    check("desk-sigterm: fed, PWR on first", wait_for(lambda: fed(desk5), 12))
    real_state = dash.systemd_state

    def sigterm_with(states, wait=1.0):
        def fake(bus):
            v = states[bus]
            if isinstance(v, BaseException):
                raise v
            if v == "hang":
                time.sleep(5)
            return v
        dash.systemd_state = fake
        n = desk5.rx.count(b"PWR off")
        t = time.monotonic()
        try:
            dash.on_sigterm(signal.SIGTERM, None)
            exited = None
        except SystemExit as e:
            exited = e.code
        took = time.monotonic() - t
        dash.systemd_state = real_state
        time.sleep(wait)
        return desk5.rx.count(b"PWR off") - n, exited, took

    sent, code, _ = sigterm_with({"SYSTEM": "running", "SESSION": "running"})
    check("restart/stop (both running): no PWR off, exit 0", sent == 0 and code == 0, repr((sent, code)))
    sent, _, _ = sigterm_with({"SYSTEM": "degraded", "SESSION": "running"})
    check("a failed unit somewhere (degraded): no PWR off", sent == 0)
    sent, _, _ = sigterm_with({"SYSTEM": "stopping", "SESSION": "running"})
    check("shutdown (system stopping): PWR off", sent == 1)
    check("... on a line of its own", b"PWR off" in desk5.lines())
    sent, _, _ = sigterm_with({"SYSTEM": "running", "SESSION": "stopping"})
    check("logout (user manager stopping): PWR off", sent == 1)
    sent, _, _ = sigterm_with({"SYSTEM": "running", "SESSION": OSError("no bus")})
    check("a check that fails: PWR off", sent == 1)
    sent, _, took = sigterm_with({"SYSTEM": "hang", "SESSION": "running"})
    check("a check that hangs: PWR off after the 0.5 s limit", sent == 1 and took < 1.0, "%.2f s" % took)
    check("each decision in the journal", sum("stopping (system " in e for e in events) == 6
          and any("system stopping, user running): PWR off sent" in e for e in events)
          and any("system running, user running): restart or stop, panel left on" in e for e in events))
    front.unplug()

    # systemd_state() itself, against a fake bus connection: one read-only Get, errors raised through unwrap_msg.
    calls = []

    class FakeConn:
        def __init__(self, reply):
            self.reply = reply

        def send_and_get_reply(self, msg, timeout=None):
            calls.append((msg, timeout))
            return self.reply(msg)

        def close(self):
            pass

    def with_bus(reply, bus):
        jeepney.io.blocking.open_dbus_connection = lambda bus="SESSION", **kw: (calls.append(bus), FakeConn(reply))[1]
        try:
            return dash.systemd_state(bus)
        finally:
            jeepney.io.blocking.open_dbus_connection = _no_dbus

    v = with_bus(lambda m: new_method_return(m, "v", (("s", "stopping"),)), "SYSTEM")
    msg, timeout = calls[1]
    f = msg.header.fields
    check("systemd_state: SystemState read from the system bus", v == "stopping" and calls[0] == "SYSTEM")
    check("... a Properties.Get on org.freedesktop.systemd1, no auto-start, 0.5 s",
          f[HeaderFields.destination] == "org.freedesktop.systemd1" and f[HeaderFields.path] == "/org/freedesktop/systemd1"
          and f[HeaderFields.interface] == "org.freedesktop.DBus.Properties" and f[HeaderFields.member] == "Get"
          and msg.body == ("org.freedesktop.systemd1.Manager", "SystemState") and msg.header.flags & 2 and timeout == 0.5,
          repr((f, msg.body)))
    try:
        with_bus(lambda m: new_error(m, "org.freedesktop.DBus.Error.AccessDenied", "s", ("no",)), "SESSION")
        raised = None
    except Exception as e:
        raised = type(e).__name__
    check("an error reply raises (unwrap_msg), so it counts as a failed check", raised == "DBusErrorResponse", raised)

    print("\n11. T is resent when the UTC offset changes (DST), not only hourly")
    CET, CEST = 3600, 7200
    check("same offset, a minute after the last T: nothing due", not dash.t_due(60.0, 0.0, CET, CET))
    check("same offset, an hour after: due", dash.t_due(dash.TIME_RESYNC, 0.0, CET, CET))
    check("the offset changed (spring forward) a minute after the last T: due", dash.t_due(60.0, 0.0, CET, CEST))
    check("the offset changed back (autumn): due", dash.t_due(60.0, 0.0, CEST, CET))
    check("no T sent yet (offset unknown): due", dash.t_due(60.0, 0.0, None, CET))
    real_tz = os.environ.get("TZ")
    os.environ["TZ"] = "Europe/Warsaw"
    time.tzset()
    try:
        winter, summer = 1767225600, 1782864000  # 2026-01-01 and 2026-07-01 00:00 UTC
        check("Europe/Warsaw really changes its offset between winter and summer",
              (time.localtime(winter).tm_gmtoff, time.localtime(summer).tm_gmtoff) == (CET, CEST))
        real_time = time.time
        try:
            time.time = lambda: winter
            w = dash.t_line()
            time.time = lambda: summer
            s = dash.t_line()
        finally:
            time.time = real_time
        check("T bakes the offset in: the same UTC second differs by the offset", (int(s[1:]) - summer) == CEST
              and (int(w[1:]) - winter) == CET, repr((w, s)))
    finally:
        if real_tz is None:
            del os.environ["TZ"]
        else:
            os.environ["TZ"] = real_tz
        time.tzset()

    print("\n%s: %d failed" % ("FAILED" if fails else "all checks passed", len(fails)))
    for f in fails:
        print("  - " + f)
    sys.exit(1 if fails else 0)


if __name__ == "__main__":
    main()
