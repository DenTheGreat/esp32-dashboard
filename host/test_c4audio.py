#!/usr/bin/python3
"""Off-device tests of the bomb timer's beep sync: c4audio.py's detector and esp32dash.py's fit and Gsi. No game, no
panel, no audio device: nothing is captured or played (any parec, pactl or c4audio.py child: exit 94).

    /usr/bin/python3 host/test_c4audio.py      a few seconds (the replay: about a minute); exit 0 = all checks passed

1. The schedule fit, pure Python: synthetic beeps with timing noise, an ambiguous start, outliers, random detections.
2. Gsi: beeps move planted_at and the margin and re-sync the panel; the spectators' +1 s; the journal lines.
3. Replay (needs numpy + scipy and the private recordings of CS2's audio stream: C4REC=<dir>, default
   ~/.local/share/esp32dash/c4rec/, holding the WAVs and rounds.json; never in the repository): every recorded round
   through c4audio.Detector in 20 ms chunks and a Gsi. Every sync's detonation must be within 0.05 s of the explosion's
   onset in the same audio; rounds without beeps must never sync; the detector must cost a few % of a core at most.
   Skipped with a note when the recordings or numpy/scipy are absent.
"""
import datetime
import importlib.util
import json
import os
import random
import socket
import subprocess
import sys
import tempfile
import time

HERE = os.path.dirname(os.path.abspath(__file__))
spec = importlib.util.spec_from_file_location("esp32dash", os.path.join(HERE, "esp32dash.py"))
dash = importlib.util.module_from_spec(spec)
spec.loader.exec_module(dash)
LIVE_GSI_PORT = dash.GSI_PORT
dash.GSI_PORT = 0
import serial  # noqa: E402

serial.Serial.open = lambda self: (print("FATAL: serial port %s opened; aborting" % self.port, flush=True), os._exit(97))
_real_connect = socket.socket.connect


def _connect(self, addr):
    if isinstance(addr, tuple) and len(addr) >= 2 and addr[1] == LIVE_GSI_PORT:
        print("FATAL: tried to reach the live daemon's port; aborting", flush=True)
        os._exit(98)
    return _real_connect(self, addr)


socket.socket.connect = _connect
_real_popen = subprocess.Popen


def _popen(args, *a, **k):
    if any(w in str(args) for w in ("parec", "pactl", "c4audio")):
        print("FATAL: the test started %r (audio capture); aborting" % (args,), flush=True)
        os._exit(94)
    return _real_popen(args, *a, **k)


subprocess.Popen = _popen
TMP = tempfile.mkdtemp(prefix="beep-sync-test-")  # no "c4audio" in it: the Popen guard
dash.BOMB_CAL_FILE = os.path.join(TMP, "none.json")
dash.LAST_MATCH_FILE = os.path.join(TMP, "last_match.json")  # never the real last match
events = []
dash.event = lambda msg: events.append(msg)
dash.log = lambda key, msg: events.append(msg)
fails = []


def check(name, ok, detail=""):
    print(("  ok    " if ok else "  FAIL  ") + name + (" (%s)" % detail if detail else ""), flush=True)
    if not ok:
        fails.append(name)


class FakeListener:
    """BeepListener without the child process: the test hands Gsi.audio() the lines itself."""

    def __init__(self, handle):
        self.handle, self.gen, self.running, self.starts, self.stops = handle, 0, False, 0, 0

    def start(self):
        self.gen, self.running, self.starts = self.gen + 1, True, self.starts + 1

    def stop(self):
        self.stops += self.running
        self.running = False


dash.BeepListener = FakeListener
S = dash.C4_BEEPS
DET = dash.BEEP_TO_BOOM - dash.AUDIO_LATENCY  # first beep (capture clock) to the detonation (GSI clock)


def state(bomb=None, rnd_phase="live", game_left=None, rnd=5):
    p = {"auth": {"token": dash.GSI_TOKEN}, "map": {"mode": "competitive", "name": "de_dust2", "phase": "live",
                                                    "round": rnd}, "round": {"phase": rnd_phase}}
    if bomb:
        p["round"]["bomb"] = bomb
    if game_left is not None:
        p["phase_countdowns"] = {"phase": "bomb", "phase_ends_in": "%.1f" % game_left}
    return p


def beeps_at(fb, slots, sigma=0.007, seed=1):
    rnd = random.Random(seed)
    return [fb + S[n] + rnd.gauss(0, sigma) for n in slots]


def run_sync(beeps, lo, hi):
    """beep_sync after each beep, as the Gsi does: [(beeps so far, sync or None)]."""
    cur, out = None, []
    for k in range(1, len(beeps) + 1):
        cur = dash.beep_sync(sorted(beeps[:k]), lo, hi, cur)
        out.append((k, cur))
    return out


print("1. the schedule fit")
check("schedule: first gap 0.985 s, then shorter, never under 0.15 s, last beep before the explosion",
      abs(S[1] - 0.985) < 0.001 and all(b - a >= 0.15 - 1e-9 for a, b in zip(S, S[1:]))
      and abs(S[-1] - S[-2] - 0.15) < 1e-9 and S[-1] < dash.BEEP_TO_BOOM, "%d beeps" % len(S))
fb = 1000.0
arrival = fb - 0.3  # a player's plant report, 0.3 s before the first beep
lo, hi = arrival + dash.BEEP_PRIOR[0], arrival + dash.BEEP_PRIOR[1]
steps = run_sync(beeps_at(fb, range(1, 70)), lo, hi)  # the first beep missed (the listener was still starting)
first = next(k for k, s in steps if s)
errs = [abs(s[1] - fb) for _, s in steps if s]
check("noisy beeps (7 ms): a sync within the first 5 beeps", first <= 5, "from beep %d" % first)
check("... every sync within 15 ms of the true first beep, the last within 3 ms", max(errs) < 0.015 and errs[-1] < 0.003,
      "max %.1f ms, last %.1f ms" % (max(errs) * 1000, errs[-1] * 1000))
check("... the slots found are the real ones", [k for _, k in steps[-1][1][3]] == list(range(1, 70)))
amb = dash.beep_sync(sorted(beeps_at(fb, [0, 1], sigma=0)), fb - 1.0, fb + 1.0)  # slots 0,1 or 1,2: 22 ms apart
check("two beeps that fit two placements in the prior: no sync yet", amb is None)
two = dash.beep_sync(sorted(beeps_at(fb, [3, 4], sigma=0.005)), fb - 0.5, fb + 0.5)
check("two beeps with one placement in the prior: a sync", two is not None and abs(two[1] - fb) < 0.01,
      two and "%.4f" % (two[1] - fb))
late = run_sync(beeps_at(fb, range(len(S) - 12, len(S))), lo, hi)
check("only the last 2 s (every 0.15 s, so every placement fits): never a sync", all(s is None for _, s in late))

good = steps[9][1]  # 10 beeps
bs = sorted(beeps_at(fb, range(1, 11)))
for false in (fb + 3.3, fb + 6.0, fb + S[12] + 0.06):
    after = dash.beep_sync(sorted(bs + [false]), lo, hi, good)
    check("a false detection %.2f s in (an outlier) does not move a 10-beep sync" % (false - fb),
          after[1] == dash.beep_sync(bs, lo, hi, good)[1] and false not in [t for t, _ in after[3]])
near = dash.beep_sync(sorted(bs + [fb + S[12] + 0.03]), lo, hi, good)
check("one inside the tolerance (30 ms off) moves it by under 2 ms (median)", abs(near[1] - good[1]) < 0.002,
      "%.2f ms" % ((near[1] - good[1]) * 1000))
wrong = dash.beep_sync(sorted(beeps_at(fb, [2, 3], sigma=0)), fb + 0.5, fb + 1.2)  # forced: slots 2,3 read as 1,2
fix = [wrong]
for k in range(4, 12):
    fix.append(dash.beep_sync(sorted(beeps_at(fb, range(2, k + 1), sigma=0)), fb - 1.2, fb + 1.2, fix[-1]))
check("a wrong start is dropped once later beeps contradict it", wrong and abs(wrong[1] - fb - S[2] + S[1]) < 0.02
      and abs(fix[-1][1] - fb) < 0.002, "%s -> %.3f" % (wrong and "%.3f" % (wrong[1] - fb), fix[-1][1] - fb))
rnd = random.Random(7)
false_syncs = 0
t_mc = time.process_time()
for trial in range(100):  # random detections, one per 10 s on average over a fuse (none were seen), no real beeps
    t, det = fb, []
    while t < fb + 45:
        t += rnd.expovariate(0.1)
        det.append(t)
    if any(s for _, s in run_sync(det, lo, hi)):
        false_syncs += 1
check("random detections (0.1/s, 100 fuses, no beeps): at most 2 % sync", false_syncs <= 2,
      "%d of 100, %.1f s" % (false_syncs, time.process_time() - t_mc))
check("slot ranges for the journal", dash.slot_ranges([0, 1, 2, 5, 7, 8]) == "0-2,5,7-8")

print("2. Gsi")
events.clear()
g = dash.Gsi(port=0, cal_file=os.path.join(TMP, "g.json"))
g.post(state(), 99.0)
g.post(state(bomb="planted"), 100.0)
check("plant: the GSI line, and the listener starts", g.take(100.0) == ["B planted 0 40000 1050 0"]
      and g.listener.running and g.listener.starts == 1)
fb = 100.3  # the first beep 0.3 s after the plant report
sent = []
for t in beeps_at(fb, range(1, 7), sigma=0.004):  # the first beep is missed (the listener was starting)
    g.audio(g.listener.gen, ["beep", "%.4f" % t, "0.88"])
    sent.append(g.take(t + 0.12))
k = next((i for i, o in enumerate(sent) if o), None)
check("one beep: nothing; a sync within 5 beeps, sent to the panel", sent[0] == [] and k is not None and k <= 4, sent)
check("beeps: planted_at = first beep + %.2f - 40 s" % DET, abs(g.planted_at - (fb + DET - 40)) < 0.004,
      "%.4f" % (g.planted_at - (fb + DET - 40)))
check("... the margin: the fit's error + 0.02 + the panel's 0.05, about 0.08 s", 0.07 <= g.margin() <= 0.1,
      "%.3f" % g.margin())
line = sent[k] if k is not None else [""]
check("... the panel line: measured, with that margin", len(line) == 1 and line[0].startswith("B planted ")
      and line[0].endswith(" 1") and 70 <= int(line[0].split()[4]) <= 110, line)
check("... one journal line per sync: beeps used, rms, detonation vs the GSI estimate",
      any(e.startswith("bomb beep sync: beeps 1-6 (6 of 6 heard), rms ") and "GSI estimate 40.000 (audio +0.2" in e
          for e in events), [e for e in events if "sync" in e])
g0 = dash.Gsi(port=0, cal_file=os.path.join(TMP, "g0.json"))
g0.post(state(), 99.0)
g0.post(state(bomb="planted"), 100.0)
g0.take(100.0)
out0 = []
for t in beeps_at(100.3, range(1, 9), sigma=0):
    g0.audio(g0.listener.gen, ["beep", "%.4f" % t, "0.9"])
    out0.append(g0.take(t + 0.1))
check("beeps that do not move the sync (5 ms or less) send nothing more", sum(map(len, out0)) == 1, out0)
at = g.planted_at
g.audio(g.listener.gen, ["beep", "%.4f" % (fb + 5.0), "0.7"])
check("a false beep: planted_at stays, nothing sent", g.planted_at == at and g.take(fb + 5.1) == [])
g.audio(g.listener.gen - 1, ["beep", "%.4f" % (fb + S[7]), "0.9"])
check("a line from an old listener is ignored", len(g.beeps) == 7)
g.post(state(bomb="planted", game_left=30.0), 110.0)
check("phase_countdowns does not move a beep sync", g.planted_at == at and g.take(110.0) == [])
events.clear()
pred = g.pred[0]
g.post(state(bomb="exploded", rnd_phase="over"), pred + 0.01)
g.take(pred + 0.01)
check("exploded: journalled against the beep prediction", any(e.startswith("bomb exploded report +0.01") for e in events),
      events)
check("... the listener runs on for the explosion's sound", g.listener.running)
g.audio(g.listener.gen, ["boom", "%.4f" % (pred + dash.AUDIO_LATENCY + 0.02), "-25.0"])
check("the explosion heard: journalled against the prediction",
      any(e.startswith("bomb explosion heard +0.020 s vs the beep prediction") for e in events), events)
g.tick(pred + 0.5)
check("... still listening 0.5 s on", g.listener.running)
g.tick(pred + 1.1)
check("... stopped 1 s after the explosion", not g.listener.running and g.listener.stops == 1)

g = dash.Gsi(port=0, cal_file=os.path.join(TMP, "s.json"))
g.post(state(), 199.0)
g.post(state(bomb="planted", game_left=40.0), 200.0)
check("spectator: the countdown's 0 is 1 s before the detonation, so 41 s", g.take(200.0) == ["B planted 0 41000 150 1"])
check("... the first beep is looked for around +1.07 s only", abs(sum(g.prior) / 2 - (200 + 41 - DET)) < 1e-6
      and abs(g.prior[1] - g.prior[0] - 2 * dash.BEEP_PRIOR_GAME) < 1e-9, repr(g.prior))
for t in beeps_at(201.06, [0, 1], sigma=0.004):
    g.audio(g.listener.gen, ["beep", "%.4f" % t, "0.88"])
check("... two beeps sync it", g.sync is not None and abs(g.planted_at - (201.06 + DET - 40)) < 0.01)
g.post(state(bomb="defused", rnd_phase="over"), 220.0)
check("defused: the listener stops at once", g.take(220.0) == ["B clear defused"] and not g.listener.running)
g = dash.Gsi(port=0, cal_file=os.path.join(TMP, "n.json"))
g.post(state(), 299.0)
g.post(state(bomb="planted"), 300.0)
g.take(300.0)
g.audio(g.listener.gen, ["off", "no", "CS2", "audio", "stream"])
check("the listener's off line goes to the journal", events[-1] == "c4audio: no CS2 audio stream", events[-1])
g.post(state(bomb="exploded", rnd_phase="over"), 340.0)
g.audio(g.listener.gen, ["boom", "%.4f" % 340.06, "-25.0"])
check("no beeps: the explosion is held to the GSI estimate", events[-1].startswith(
    "bomb explosion heard +0.020 s vs the GSI estimate"), events[-1])
check("no beeps, no sync: the GSI timer as before", g.sync is None and g.offsets and abs(g.offsets[-1]) < 1e-9)

print("2b. the listener process (a stand-in child that prints c4audio's lines; no audio)")
fake = os.path.join(TMP, "stand_in.py")
with open(fake, "w") as f:
    f.write("import sys, time\nprint('info listening to a stand-in', flush=True)\nprint('beep 123.4500 0.90', flush=True)\n"
            "time.sleep(30)\n")
got = []
lst = importlib.util.module_from_spec(spec)
spec.loader.exec_module(lst)  # a fresh copy of the module: the real BeepListener, the stand-in as its child
lst.C4AUDIO = fake
bl = lst.BeepListener(lambda gen, words: got.append((gen, words)))
if bl.off:
    print("  skipped: %s" % bl.off)
else:
    t0 = time.monotonic()
    bl.start()
    while len(got) < 2 and time.monotonic() - t0 < 5:
        time.sleep(0.01)
    check("its lines reach the handler at once, with the generation",
          got == [(1, ["info", "listening", "to", "a", "stand-in"]), (1, ["beep", "123.4500", "0.90"])],
          "%s in %.0f ms" % (got, (time.monotonic() - t0) * 1000))
    proc = bl.proc
    bl.start()
    check("a new plant: the old child is stopped, the generation moves on", bl.gen == 2 and proc.wait(3) is not None)
    proc = bl.proc
    bl.stop()
    check("stop: the child ends", proc.wait(3) is not None and bl.proc is None)

print("3. replay of the recordings")
REC = os.environ.get("C4REC") or os.path.expanduser("~/.local/share/esp32dash/c4rec")
sys.path.insert(0, HERE)
try:
    import numpy as np
    import c4audio  # noqa: E402  (next to this file)
    have_np = True
except ImportError as e:
    have_np, why = False, str(e)
if not have_np:
    print("  skipped: numpy/scipy not installed (%s)" % why)
elif not os.path.exists(os.path.join(REC, "rounds.json")):
    print("  skipped: no recordings in %s (set C4REC=<dir with rounds.json>)" % REC)
else:
    meta = json.load(open(os.path.join(REC, "rounds.json")))
    vpk_tpl = os.path.join(TMP, "tpl")
    try:
        tpl = c4audio.beep_template(c4audio.find_vpk(), cache_dir=vpk_tpl)
    except (OSError, KeyError, ValueError) as e:
        tpl = None
        print("  skipped: no CS2 install to take the beep from (%s)" % e)
    cpu = audio_s = 0.0
    fs, chunk = c4audio.RATE, c4audio.RATE // 50  # 20 ms
    ep = lambda iso: datetime.datetime.fromisoformat(iso).timestamp()
    rows = []
    for rec in meta["recordings"] if tpl is not None else []:
        path = os.path.join(REC, rec["wav"])
        head = open(path, "rb").read(4096)
        x = np.memmap(path, dtype=np.float32, mode="r", offset=head.find(b"data") + 8)
        x = x[:len(x) // 2 * 2].reshape(-1, 2)
        for r in rec["rounds"]:
            P, E = ep(r["plant"]), ep(r["exploded"])
            a = int((P + 0.15 - rec["start"]) * fs)  # the helper starts listening ~0.15 s after the plant report
            b = int((E + 1.5 - rec["start"]) * fs)
            seg = np.ascontiguousarray(x[a:b].mean(axis=1), dtype=np.float32)
            det, found = c4audio.Detector(tpl), []
            c0 = time.process_time()
            for k in range(0, len(seg), chunk):
                found += [(kind, rec["start"] + (a + i) / fs, v) for kind, i, v in det.feed(seg[k:k + chunk])]
            cpu += time.process_time() - c0
            audio_s += len(seg) / fs
            onsets = [t for kind, t, _ in found if kind == "boom" and abs(t - E) < 1.0]
            onset = onsets[0] if onsets else None
            g = dash.Gsi(port=0, cal_file=os.path.join(TMP, "r%d.json" % len(rows)))
            g.post(state(), P - 5)
            g.post(state(bomb="planted", game_left=40.0 if r["spectator"] else None), P)
            g.take(P)
            todo = sorted([(t + 0.15, "audio", (kind, t, v)) for kind, t, v in found] + [(E, "post", None)])
            syncs, events_before = [], len(events)
            for when, what, ev in todo:
                if what == "post":
                    g.post(state(bomb="exploded", rnd_phase="over"), when)
                else:
                    g.audio(g.listener.gen, [ev[0], "%.4f" % ev[1], "%.2f" % ev[2]])
                    if ev[0] == "beep" and g.sync is not None and (not syncs or syncs[-1][1] != g.sync[1]):
                        syncs.append((len(g.beeps), g.sync[1], g.pred[0], len(g.sync[3]), when))
            heard = [e for e in events[events_before:] if e.startswith("bomb explosion heard")]
            nb = sum(kind == "beep" for kind, _, _ in found)
            rows.append((rec["wav"], r, nb, syncs, onset, E, P, heard))
    print("  %-8s %-8s %-5s %-6s %-22s %-24s %-14s %s" % ("rec", "plant", "mode", "beeps", "first sync",
                                                           "predicted - onset (ms)", "GSI est. (ms)", "exploded rpt"))
    for wav, r, nb, syncs, onset, E, P, heard in rows:
        mode = "spec" if r["spectator"] else "player"
        if syncs:
            errs = [(d + dash.AUDIO_LATENCY - onset) * 1000 for _, _, d, _, _ in syncs] if onset else []
            last = syncs[-1]
            gsi_est = ((P + 41.0) if r["spectator"] else (P + 40.0)) - E
            print("  %-8s %-8s %-5s %3d/%-2d beep %-2d at +%5.2f s  last %+5.1f, worst %+5.1f  %+8.0f      %+5.0f ms" % (
                wav[:-4], r["plant"][11:19], mode, last[3], nb, syncs[0][0], syncs[0][4] - P,
                errs[-1] if errs else float("nan"), max(errs, key=abs) if errs else float("nan"),
                gsi_est * 1000, (E - last[2]) * 1000))
        else:
            print("  %-8s %-8s %-5s %3d    no sync" % (wav[:-4], r["plant"][11:19], mode, nb))
    with_beeps = [row for row in rows if row[2] >= 2]
    check("%d rounds with 2+ beeps: every one synced" % len(with_beeps), all(row[3] for row in with_beeps))
    check("... every sync's detonation within 0.05 s of the explosion's onset in the same audio",
          all(row[4] is not None and all(abs(d + dash.AUDIO_LATENCY - row[4]) <= 0.05 for _, _, d, _, _ in row[3])
              for row in with_beeps))
    check("... and the explosion heard is journalled against the beep prediction",
          all(row[7] and "beep prediction" in row[7][0] for row in with_beeps), [row[7] for row in with_beeps])
    check("%d rounds without beeps: no sync" % (len(rows) - len(with_beeps)),
          all(not row[3] for row in rows if row[2] < 2))
    check("every explosion found in the audio (%d rounds)" % len(rows), all(row[4] is not None for row in rows))
    check("detector CPU: a few %% of one core at most (%.2f %%)" % (100 * cpu / max(audio_s, 1)),
          cpu / max(audio_s, 1) < 0.03, "%.1f s of audio" % audio_s)

print("\n%s: %d failed" % ("FAILED" if fails else "all checks passed", len(fails)))
sys.exit(1 if fails else 0)
