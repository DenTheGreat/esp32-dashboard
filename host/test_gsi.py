#!/usr/bin/python3
"""Off-device tests of the CS2 bomb timer's host side (esp32dash.py: Gsi), no game and no panel needed.

    /usr/bin/python3 host/test_gsi.py          a few seconds; exit status 0 = all checks passed

1. Replays of game state integration payload sequences against the bomb state machine, with made-up times:
   warmup, menu, plant -> defuse, plant -> explode, plant then the game quits, round restart, all CTs dead,
   back to the menu mid-plant, a stranger's post, a panel joining mid-countdown.
2. The real HTTP listener on a free port: 200 / 403 / 400, the wake-up pipe, bound to 127.0.0.1 only.
3. gamestate_integration_esp32dash.cfg agrees with GSI_PORT, GSI_TOKEN and GSI_HEARTBEAT.
4. The journal lines: cs2 connected / gone / bad token, one per B line with phase_countdowns.
Nothing here can reach the live daemon (and so its journal): any connect to its port aborts the test (exit 98).
Payload shapes follow round {phase: freezetime|live|over, bomb: planted|defused|exploded, win_team} and
map {mode, name, phase: warmup|live|intermission|gameover, round}; "map" is absent outside a match.
"""
import importlib.util
import json
import os
import re
import select
import socket
import sys
import tempfile
import time
import urllib.error
import urllib.request

HERE = os.path.dirname(os.path.abspath(__file__))
spec = importlib.util.spec_from_file_location("esp32dash", os.path.join(HERE, "esp32dash.py"))
dash = importlib.util.module_from_spec(spec)
spec.loader.exec_module(dash)
LIVE_GSI_PORT = dash.GSI_PORT  # the live service's listener (3911): never used here
dash.GSI_PORT = 0
dash.C4AUDIO = None  # never the beep listener (CS2 audio capture) in a test; test_c4audio.py has it
import serial  # noqa: E402


def _no_serial(self):
    print("FATAL: the GSI test opened a serial port (%s); aborting" % self.port, flush=True)
    os._exit(97)


serial.Serial.open = _no_serial
_real_connect, _real_connect_ex = socket.socket.connect, socket.socket.connect_ex


def _no_live_port(addr):
    if isinstance(addr, tuple) and len(addr) >= 2 and addr[1] == LIVE_GSI_PORT:
        print("FATAL: the GSI test tried to reach the live daemon's port %d; aborting" % LIVE_GSI_PORT, flush=True)
        os._exit(98)


socket.socket.connect = lambda self, addr: (_no_live_port(addr), _real_connect(self, addr))[1]
socket.socket.connect_ex = lambda self, addr: (_no_live_port(addr), _real_connect_ex(self, addr))[1]
TMP = tempfile.mkdtemp(prefix="gsi-test-")
dash.BOMB_CAL_FILE = os.path.join(TMP, "none.json")  # never the real calibration
dash.LAST_MATCH_FILE = os.path.join(TMP, "last_match.json")  # never the real last match
events = []
dash.event = lambda msg: events.append(msg)
dash.log = lambda key, msg: events.append(msg)
fails = []


def check(name, ok, detail=""):
    print(("  ok    " if ok else "  FAIL  ") + name + (" (%s)" % detail if detail else ""), flush=True)
    if not ok:
        fails.append(name)


def state(map_phase="live", rnd_phase="live", bomb=None, rnd=5, mode="competitive", token=dash.GSI_TOKEN,
          in_match=True, game_left=None):
    p = {"provider": {"name": "Counter-Strike: Global Offensive", "appid": 730, "version": 14000,
                      "steamid": "76561190000000000", "timestamp": 1794580000},
         "auth": {"token": token}}
    if in_match:
        p["map"] = {"mode": mode, "name": "de_mirage", "phase": map_phase, "round": rnd,
                    "team_ct": {"score": 2}, "team_t": {"score": 3}}
        p["round"] = {"phase": rnd_phase}
        if bomb:
            p["round"]["bomb"] = bomb
        if game_left is not None:  # what a spectator gets; a player should not
            p["phase_countdowns"] = {"phase": "bomb", "phase_ends_in": "%.1f" % game_left}
    return p


def run(steps, cal=None):
    """steps: (time, payload) posts or (time, "tick"); returns [(time, B line), ...]."""
    g = dash.Gsi(port=0, cal_file=cal or os.path.join(TMP, "run-%d.json" % time.monotonic_ns()))
    out = []
    for t, what in steps:
        if what == "tick":
            g.tick(t)
        else:
            g.post(what, t)
        out += [(t, line) for line in g.take(t)]
    return g, out


def lines(out):
    return [line for _, line in out]


print("1. payload sequences")
_, out = run([(0, state(in_match=False)), (1, state(map_phase="warmup", rnd_phase="live")),
              (2, state(map_phase="warmup", rnd_phase="freezetime")), (40, "tick")])
check("menu and warmup: nothing", out == [], out)

_, out = run([(0, state(rnd_phase="freezetime")), (15, state()), (40.0, state(bomb="planted")),
              (50.0, state(bomb="planted")), (55.3, state(rnd_phase="over", bomb="defused")),
              (60, state(rnd_phase="over", bomb="defused")), (62, state(rnd_phase="freezetime", rnd=6))])
check("plant -> defuse", lines(out) == ["B planted 0 40000 1050 0", "B clear defused"], out)

events.clear()
_, out = run([(-1, state()), (0, state(bomb="planted")), (39.7, state(rnd_phase="over", bomb="exploded"))])
check("plant -> explode", lines(out) == ["B planted 0 40000 1050 0", "B clear exploded"], out)
check("the journal notes how late the plant arrived", any("+0.30 s late" in e for e in events), events)

_, out = run([(-1, state()), (0, state(bomb="planted")), (10, state(bomb="planted")), (39.9, "tick"), (40.1, "tick")])
check("plant, then the game quits: cleared 30 s after its last post", lines(out) == ["B planted 0 40000 1050 0", "B clear gone"]
      and out[-1][0] == 40.1, out)

_, out = run([(-1, state()), (0, state(bomb="planted")), (10, state(bomb="planted")), (20, state(bomb="planted")),
              (30, state(bomb="planted")), (38, "tick")])
check("heartbeats keep a plant alive", lines(out) == ["B planted 0 40000 1050 0"], out)

_, out = run([(-1, state()), (0, state(bomb="planted")), (8, state(rnd_phase="freezetime", rnd=0, map_phase="warmup"))])
check("round restart (mp_restartgame) mid-plant", lines(out) == ["B planted 0 40000 1050 0", "B clear over"], out)

_, out = run([(-1, state()), (0, state(bomb="planted")), (6, state(rnd_phase="over", bomb="planted", rnd=6))])
check("all CTs dead after the plant: round over", lines(out) == ["B planted 0 40000 1050 0", "B clear over"], out)

_, out = run([(-1, state()), (0, state(bomb="planted")), (6, state(in_match=False))])
check("back to the menu mid-plant", lines(out) == ["B planted 0 40000 1050 0", "B clear gone"], out)

g = dash.Gsi(port=0)
check("a post with the wrong token is refused", g.post(state(bomb="planted", token="nope"), 0) is False
      and g.take(0) == [])
check("a post with no auth at all is refused", g.post({"round": {"bomb": "planted"}}, 0) is False)

g, out = run([(-1, state()), (0, state(bomb="planted"))])
check("the elapsed time is taken when the line is sent", g.resync(12.345) == "B planted 12345 40000 1050 0")
g = dash.Gsi(port=0, cal_file=os.path.join(TMP, "x.json"))
g.post(state(), 99.0)
g.post(state(bomb="planted"), 100.0)
check("a line sent 4 ms after the post says 4", g.take(100.004) == ["B planted 4 40000 1050 0"])
check("resync with nothing ticking: no line", dash.Gsi(port=0).resync(5) is None)

_, out = run([(0, state(bomb="planted")), (5, state(bomb="planted")), (30, state(rnd_phase="over", bomb="exploded")),
              (35, state(rnd_phase="freezetime", rnd=6)), (50, state(rnd=6)), (60, state(bomb="planted", rnd=6))])
check("already planted when the host first hears of it: no timer (start unknown); the next plant counts",
      lines(out) == ["B planted 0 40000 1050 0"] and out[0][0] == 60, out)

print("1b. calibration from explosions")
cal = os.path.join(TMP, "cal.json")
g = dash.Gsi(port=0, cal_file=cal)
t = 0.0
for interval in (39.70, 39.75, 39.65):
    g.post(state(), t)
    g.post(state(bomb="planted"), t + 1)
    g.post(state(rnd_phase="over", bomb="exploded"), t + 1 + interval)
    g.take(t + 50)
    t += 100
check("three explosions: offsets 0.30 0.25 0.35 kept", [round(o, 2) for o in g.offsets] == [0.30, 0.25, 0.35])
check("correction = the median 0.30 s", abs(g.correction() - 0.30) < 1e-9)
check("hints early by max(0.1, spread 0.05) + 0.05 panel path = 0.15 s", abs(g.margin() - 0.15) < 1e-9, g.margin())
g.post(state(), t)
g.post(state(bomb="planted"), t + 1)
check("the next plant: the countdown starts 0.30 s in, measured ±0.15", g.take(t + 1) == ["B planted 300 40000 150 1"],
      g.planted_line(t + 1))
check("calibration survives a restart", [round(o, 2) for o in dash.Gsi(port=0, cal_file=cal).offsets] == [0.30, 0.25, 0.35])
gn = dash.Gsi.__new__(dash.Gsi)  # only planted_line's inputs
gn.planted_at, gn.total_ms, gn.margin, gn.measured = 100.107, 40000, (lambda: 0.98), (lambda: 1)
check("a plant calibrated 0.107 s into the future: ms 0 and the extra time in the fuse (panels reject ms < 0)",
      gn.planted_line(100.0) == "B planted 0 40107 980 1" and gn.planted_line(100.5) == "B planted 393 40000 980 1",
      "%s | %s" % (gn.planted_line(100.0), gn.planted_line(100.5)))
g2 = dash.Gsi(port=0, cal_file=cal)
g2.post(state(), 0)
g2.post(state(bomb="planted"), 1)
g2.post(state(rnd_phase="over", bomb="exploded"), 20)  # 19 s: an event went missing somewhere
check("an offset beyond 5 s is rejected", len(g2.offsets) == 3)
g3 = dash.Gsi(port=0, cal_file=os.path.join(TMP, "one.json"))
g3.post(state(), 0)
g3.post(state(bomb="planted"), 1)
g3.post(state(rnd_phase="over", bomb="exploded"), 40.9)
check("one explosion corrects the start but keeps the default margin", g3.measured() is False
      and abs(g3.margin() - 1.05) < 1e-9 and abs(g3.correction() - 0.1) < 1e-9)

print("1c. the game's own countdown (phase_countdowns), if it ever comes")
g = dash.Gsi(port=0, cal_file=os.path.join(TMP, "pc.json"))
g.post(state(bomb="planted", game_left=31.2), 10.0)  # even without a bomb-less post first: the game says
check("phase_countdowns sets the start: 7.8 s in (its 0 is 1 s before the detonation), error 0.15 measured",
      g.take(10.0) == ["B planted 7800 40000 150 1"])
g.post(state(bomb="planted", game_left=30.2), 11.0)
check("an update that agrees sends nothing", g.take(11.0) == [])
g.post(state(bomb="planted", game_left=29.0), 11.5)
check("an update that moves it re-syncs the panel", g.take(11.5) == ["B planted 10000 40000 150 1"])
g.post(state(rnd_phase="over", bomb="exploded"), 40.0)
check("no calibration from a game-timed bomb", g.offsets == [] and g.take(40.0) == ["B clear exploded"])

print("2. the HTTP listener")
dash.GSI_REQUEST_TIMEOUT = 0.4  # the listener's per-request timeout, short for the stalled-client check
g = dash.Gsi(port=0)
g.start()
if g.port in (0, LIVE_GSI_PORT):
    print("FATAL: the test listener is on port %d; aborting" % g.port, flush=True)
    os._exit(98)
url = "http://127.0.0.1:%d/" % g.port


def post(body):
    req = urllib.request.Request(url, data=body if isinstance(body, bytes) else json.dumps(body).encode(),
                                 headers={"Content-Type": "application/json"})
    try:
        return urllib.request.urlopen(req, timeout=2).status
    except urllib.error.HTTPError as e:
        return e.code


t0 = time.monotonic()
post(state())
status = post(state(bomb="planted"))
woke = select.select([g.rfd], [], [], 1)[0]
took = (time.monotonic() - t0) * 1000
check("a plant post: 200, the session wakes", status == 200 and bool(woke), "%d, %.1f ms" % (status, took))
check("its B line", g.take(time.monotonic())[0].startswith("B planted "))
check("wrong token: 403", post(state(token="x")) == 403)
n_before = len(events)
check("not JSON: 400", post(b"{nope") == 400)
check("... the client's fault: nothing journalled", len(events) == n_before)
real_post = g.post


def broken_post(p, now):
    raise KeyError("round")  # a bug in the state machine, not bad input


g.post = broken_post
check("a bug while handling a post: still 400", post(state()) == 400)
post(state())
post(state())
errs = [e for e in events[n_before:] if e.startswith("gsi: error handling a post")]
check("... journalled once, with the traceback, not once per post", len(errs) == 1 and "KeyError" in errs[0]
      and "broken_post" in errs[0], len(errs))
g.post = real_post
check("the listener keeps serving afterwards", post(state(token="x")) == 403)
stalled = socket.create_connection(("127.0.0.1", g.port), timeout=2)  # connects, then sends nothing
stalled.sendall(b"POST / HTTP/1.1\r\nContent-Length: 100\r\n\r\n{")  # and a body that never completes
t0 = time.monotonic()
status = post(state(token="x"))
took = time.monotonic() - t0
stalled.close()
check("a stalled client does not block the next post for long (request timeout)", status == 403 and took < 1.5,
      "%d, %.2f s" % (status, took))
lan = None
try:
    s = socket.socket(socket.AF_INET, socket.SOCK_DGRAM)
    s.connect(("192.0.2.1", 9))  # no packet is sent; it only picks the outgoing interface's address
    lan = s.getsockname()[0]
    s.close()
except OSError:
    pass
if lan and not lan.startswith("127."):
    try:
        socket.create_connection((lan, g.port), timeout=1).close()
        reachable = True
    except OSError:
        reachable = False
    check("not reachable from the LAN address %s" % lan, not reachable)

print("3. the cfg file")
cfg = open(os.path.join(HERE, "gamestate_integration_esp32dash.cfg")).read()
kv = dict(re.findall(r'^\s*"(\w+)"\s+"([^"]*)"', cfg, re.M))
check("uri port = GSI_PORT", kv.get("uri") == "http://127.0.0.1:%d/" % LIVE_GSI_PORT, kv.get("uri"))
check("token = GSI_TOKEN", kv.get("token") == dash.GSI_TOKEN)
check("heartbeat = GSI_HEARTBEAT", float(kv.get("heartbeat", 0)) == dash.GSI_HEARTBEAT)
check("buffer 0, throttle 0.05", kv.get("buffer") == "0.0" and kv.get("throttle") == "0.05")
check("only provider, map, round, phase_countdowns, and the own player's id/state/match stats",
      [k for k in ("provider", "map", "round", "phase_countdowns", "player_id", "player_match_stats", "player_state",
                   "bomb", "allplayers_id") if kv.get(k) == "1"] ==
      ["provider", "map", "round", "phase_countdowns", "player_id", "player_match_stats", "player_state"])

print("4. journal lines")
events.clear()
g = dash.Gsi(port=0, cal_file=os.path.join(TMP, "journal.json"))
g.post(state(in_match=False), 0)
g.post(state(), 5)
g.post(state(), 15)
check("cs2 connected once, on the first post", [e for e in events if e.startswith("cs2")] == ["cs2 connected (map none: menu)"],
      events)
g.tick(44)
check("heartbeats 10 s apart: still connected at 44 s", not any(e == "cs2 gone" for e in events))
g.tick(45.5)
check("cs2 gone 30 s after the last post", events[-1] == "cs2 gone", events)
g.tick(50)
g.post(state(), 60)
check("back: cs2 connected (map de_mirage), once", [e for e in events if e.startswith("cs2")] ==
      ["cs2 connected (map none: menu)", "cs2 gone", "cs2 connected (map de_mirage)"], events)
g.post(state(), 95)  # 35 s of silence with no tick in between
check("a post after 30 s+ of silence: gone, then connected", events[-2:] == ["cs2 gone", "cs2 connected (map de_mirage)"],
      events[-2:])
events.clear()
for t in (100, 101, 130, 159.9):
    g.post(state(token="nope"), t)
g.post({"round": {}}, 159.95)
check("cs2 bad token once in a minute", events == ["cs2 bad token"], events)
g.post(state(token="nope"), 160)
check("... and again after a minute", events == ["cs2 bad token"] * 2, events)
events.clear()
g.post(state(), 170)
g.post(state(bomb="planted"), 171)
g.take(171.004)
g.post(state(rnd_phase="over", bomb="defused"), 190)
g.take(190.002)
check("one line per B line: its fields and phase_countdowns", [e for e in events if e.startswith("cs2 B")] == [
    "cs2 B planted ms=4 total=40000 margin=1050 measured=0 phase_countdowns=absent",
    "cs2 B clear defused phase_countdowns=absent"], events)
events.clear()
g.post(state(rnd=6), 200)
g.post(state(bomb="planted", rnd=6, game_left=39.5), 201)
check("phase_countdowns, if the game sends it, in the line: phase/ends_in",
      g.take(201) == ["B planted 0 40500 150 1"] and events[-1].endswith("phase_countdowns=bomb/39.5"), events)
check("the line a joining panel gets is journalled too",
      g.resync(202) == "B planted 500 40000 150 1" and events[-1].startswith("cs2 B planted ms=500 "), events[-1])
events.clear()
g.tick(240)
check("a plant the heartbeat abandoned: B clear gone, no post behind it",
      g.take(240) == ["B clear gone"] and events[-1] == "cs2 B clear gone phase_countdowns=n/a"
      and "cs2 gone" in events, events)
events.clear()
g2 = dash.Gsi(port=0, cal_file=os.path.join(TMP, "j2.json"))
g2.post(state(rnd=1), 0)
g2.post(state(bomb="planted", rnd=1), 1)
g2.post(state(rnd_phase="over", bomb="exploded", rnd=1), 40)
check("news a panel's READY drops is not journalled as sent",
      g2.resync(41) is None and not any(e.startswith("cs2 B") for e in events), events)

print("\n%s: %d failed" % ("FAILED" if fails else "all checks passed", len(fails)))
sys.exit(1 if fails else 0)
