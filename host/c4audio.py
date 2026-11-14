#!/usr/bin/python3
"""Hears the CS2 bomb's beeps for esp32dash's bomb timer. Optional: it needs numpy and scipy.

esp32dash.py starts it when a bomb is planted and stops it when the bomb is over. It captures CS2's own audio stream,
read-only (`parec --monitor-stream`: what the game plays, before the speakers; nothing is played, changed or recorded
to disk), finds the C4's beeps by normalised cross-correlation with the game's own beep sound, and prints one line
per event on stdout. Times are on CLOCK_MONOTONIC, the clock of the daemon's time.monotonic():

    beep <t> <ncc>      a C4 beep started at <t>; esp32dash fits these to the C4's beep schedule
    boom <t> <dB>       a loud, sustained sound started at <t>: the explosion, when it lands near the predicted one
    info <text>         for the journal
    off <reason>        it cannot run now (no numpy/scipy, no CS2 audio stream, no beep sound); the process ends

The beep template comes from the user's own CS2 install (pak01_dir.vpk, opened read-only) on first use and is cached
in ~/.cache/esp32dash/. Valve's audio is never part of the repository.
"""
import json
import os
import signal
import struct
import subprocess
import sys
import time

RATE = 44100
CACHE_DIR = os.path.expanduser("~/.cache/esp32dash")
BEEP_SOUND = "sounds/weapons/c4/c4_beep2.vsnd_c"
CS2_VPK = os.path.expanduser("~/.local/share/Steam/steamapps/common/Counter-Strike Global Offensive/game/csgo/"
                             "pak01_dir.vpk")
BEEP_NCC = 0.6       # a beep near the bomb matches at 0.8-0.93; other game sounds stay under 0.5
BEEP_HALF = 0.075    # s: a beep is the best match within this either side (the beeps come at least 0.15 s apart)
QUIET_DB = -80.0     # dBFS: a window quieter than this is not searched (digital silence would divide by ~0)
BLOCK = 2048         # samples gathered before each correlation step (46 ms)
NFFT = 16384         # FFT length: the template (6676 samples) plus at least one block
FRAME = 441          # 10 ms: the explosion detector's level frames
BOOM_PRE = 20        # frames before a candidate onset: it must rise above all of them (beeps included)...
BOOM_ATTACK = 3      # ... but the last few, which may hold the start of the explosion's own attack, ...
BOOM_RISE = 10.0     # ... by this many dB
BOOM_SUS = 30        # frames after it (300 ms) whose median must stay this loud:
BOOM_SUS_RISE = 8.0  # dB above the frames before, and
BOOM_MIN_DB = -45.0  # dBFS at least: a C4 explosion is the loudest thing in a round
BOOM_FROM = 12.0     # dB: the onset is the first millisecond within this of the sustained level
CLOCK_WINDOW = 1.0   # s of chunk arrivals behind each sample-time estimate (the least delayed one wins)
MAX_RUN = 90.0       # s: a failsafe; esp32dash stops it after one fuse (40 s), and it ends if esp32dash goes away


# ---- the beep template, from the user's CS2 install ----
def vpk_read(dir_path, wanted):
    """The bytes of entry `wanted` (e.g. sounds/weapons/c4/c4_beep2.vsnd_c) of a VPK v1/v2, read-only."""
    with open(dir_path, "rb") as f:
        sig, ver, tree_size = struct.unpack("<III", f.read(12))
        if sig != 0x55AA1234:
            raise ValueError("%s is not a VPK" % dir_path)
        hdr = 12 + (16 if ver == 2 else 0)
        f.seek(hdr)
        tree = f.read(tree_size)
    path_want, _, rest = wanted.rpartition("/")
    name_want, _, ext_want = rest.rpartition(".")
    i = 0

    def cstr():
        nonlocal i
        j = tree.index(b"\0", i)
        s, i = tree[i:j], j + 1
        return s

    while True:
        ext = cstr()
        if not ext:
            break
        while True:
            path = cstr()
            if not path:
                break
            while True:
                name = cstr()
                if not name:
                    break
                _crc, pre, arc, off, ln, _term = struct.unpack_from("<IHHIIH", tree, i)
                i += 18
                predata = tree[i:i + pre]
                i += pre
                if (ext.decode() == ext_want and name.decode() == name_want
                        and (path.decode() if path != b" " else "") == path_want):
                    if ln == 0:
                        return predata
                    if arc == 0x7FFF:
                        src, at = dir_path, hdr + tree_size + off
                    else:
                        src, at = "%s_%03d.vpk" % (dir_path[:-len("_dir.vpk")], arc), off
                    with open(src, "rb") as f:
                        f.seek(at)
                        return predata + f.read(ln)
    raise KeyError("%s not in %s" % (wanted, dir_path))


def vsnd_decode(data):
    """A Source 2 vsnd_c resource (DATA block v4: u16 rate, u8 format, u8 channels) as float32 mono at RATE.
    Formats 0 (PCM16) and 1 (PCM8) only; the C4 beep is PCM16."""
    import numpy as np
    size, _hv, _ver, boff, bcnt = struct.unpack("<IHHII", data[:16])
    blk = None
    for k in range(bcnt):
        o = 8 + boff + 12 * k
        if data[o:o + 4] == b"DATA":
            rel, ln = struct.unpack("<II", data[o + 4:o + 12])
            blk = data[o + 4 + rel:o + 4 + rel + ln]
    if not blk or len(blk) < 4:
        raise ValueError("no DATA block")
    rate, fmt, ch = struct.unpack("<HBB", blk[:4])
    pcm = data[size:]
    if fmt == 0:
        x = np.frombuffer(pcm[:len(pcm) // 2 * 2], "<i2").astype(np.float32) / 32768
    elif fmt == 1:
        x = (np.frombuffer(pcm, np.uint8).astype(np.float32) - 128) / 128
    else:
        raise ValueError("sound format %d (not PCM)" % fmt)
    if ch > 1:
        x = x[:len(x) // ch * ch].reshape(-1, ch).mean(axis=1)
    if rate != RATE:
        from scipy.signal import resample_poly
        x = resample_poly(x, RATE, rate).astype(np.float32)
    return x


def find_vpk(pid=None):
    """CS2's pak01_dir.vpk: next to the running game's binary (any Steam library), else the default library."""
    if pid:
        try:
            d = os.path.dirname(os.path.realpath("/proc/%s/exe" % pid))
            while d not in ("", "/"):
                p = os.path.join(d, "csgo", "pak01_dir.vpk")
                if os.path.exists(p):
                    return p
                d = os.path.dirname(d)
        except OSError:
            pass
    return CS2_VPK


def beep_template(vpk, cache_dir=CACHE_DIR):
    """The C4 beep as float32 mono at RATE, cached in cache_dir until the VPK changes (a CS2 update)."""
    import numpy as np
    st = os.stat(vpk)
    stamp = {"vpk": vpk, "size": st.st_size, "mtime": st.st_mtime_ns, "sound": BEEP_SOUND}
    npy, meta = os.path.join(cache_dir, "c4_beep2.npy"), os.path.join(cache_dir, "c4_beep2.json")
    try:
        with open(meta) as f:
            if json.load(f) == stamp:
                return np.load(npy, allow_pickle=False)
    except (OSError, ValueError):
        pass
    x = vsnd_decode(vpk_read(vpk, BEEP_SOUND))
    os.makedirs(cache_dir, exist_ok=True)
    np.save(npy, x, allow_pickle=False)
    with open(meta, "w") as f:
        json.dump(stamp, f)
    return x


# ---- detection ----
class Detector:
    """Streaming detection on mono float32 at RATE. feed() takes any number of samples and returns the events that
    are final: ("beep", sample index, ncc) and ("boom", sample index, dBFS). Sample indexes count from the first
    sample fed."""

    def __init__(self, tpl, ncc=BEEP_NCC):
        import numpy as np
        self.np = np
        self.L = len(tpl)
        assert self.L + BLOCK <= NFFT
        self.tf = np.fft.rfft(np.asarray(tpl, np.float64)[::-1], NFFT)
        self.tnorm = float(np.linalg.norm(tpl))
        self.thr = ncc
        self.half = int(BEEP_HALF * RATE)
        self.quiet = 10 ** (QUIET_DB / 10) * self.L
        self.buf = np.zeros(0, np.float32)
        self.pos = 0          # sample index of buf[0]
        self.end = 0          # samples fed so far
        self.cand = None      # [index, ncc]: the best match so far, not yet BEEP_HALF behind us
        self.hist = np.zeros(0, np.float32)  # the last second, for the explosion's onset
        self.frames = []      # 10 ms levels (dBFS) of frames [frame0, ...]
        self.frame0 = 0
        self.boom_quiet_until = 0

    def feed(self, x):
        np = self.np
        x = np.asarray(x, np.float32)
        out = []
        self.end += len(x)
        self.buf = np.concatenate([self.buf, x])
        while len(self.buf) - self.L + 1 >= BLOCK:
            m = min(len(self.buf), NFFT)
            self._correlate(self.buf[:m], out)
            keep = m - self.L + 1
            self.buf, self.pos = self.buf[keep:], self.pos + keep
        if self.cand and self.pos - self.cand[0] > self.half:
            out.append(("beep", self.cand[0], self.cand[1]))
            self.cand = None
        self._boom(x, out)
        return out

    def _correlate(self, seg, out):
        np = self.np
        n = len(seg) - self.L + 1
        corr = np.fft.irfft(np.fft.rfft(seg, NFFT) * self.tf, NFFT)[self.L - 1:self.L - 1 + n]
        e = np.concatenate([[0.0], np.cumsum(seg.astype(np.float64) ** 2)])
        energy = e[self.L:] - e[:-self.L]
        c = corr / (np.sqrt(np.maximum(energy, 1e-20)) * self.tnorm)
        c[energy < self.quiet] = 0
        for k in np.flatnonzero(c >= self.thr):
            p, v = self.pos + int(k), float(c[k])
            if self.cand is None or p - self.cand[0] > self.half:
                if self.cand:
                    out.append(("beep", self.cand[0], self.cand[1]))
                self.cand = [p, v]
            elif v > self.cand[1]:
                self.cand = [p, v]

    def _boom(self, x, out):
        np = self.np
        self.hist = np.concatenate([self.hist, x])[-RATE:]
        start = self.end - len(self.hist)  # sample index of hist[0]
        while (self.frame0 + len(self.frames) + 1) * FRAME <= self.end:
            j = self.frame0 + len(self.frames)
            a = j * FRAME - start
            if a < 0:  # older than the history (a huge first chunk): unknown, not loud
                self.frames.append(-200.0)
                continue
            seg = self.hist[a:a + FRAME].astype(np.float64)
            self.frames.append(10 * np.log10(float(np.mean(seg * seg)) + 1e-20))
            i = j - BOOM_SUS + 1  # the candidate onset frame: BOOM_SUS frames of it are in
            k = i - self.frame0
            if k < BOOM_PRE or i < self.boom_quiet_until:
                continue
            pre = max(self.frames[k - BOOM_PRE:k - BOOM_ATTACK])
            sus = float(np.median(self.frames[k:k + BOOM_SUS]))
            if self.frames[k] >= pre + BOOM_RISE and sus >= pre + BOOM_SUS_RISE and sus >= BOOM_MIN_DB:
                a = max(0, (i - BOOM_ATTACK) * FRAME - start)  # its first loud millisecond, from the attack on
                ms = self.hist[a:a + (BOOM_ATTACK + 2) * FRAME].astype(np.float64)
                ms = ms[:len(ms) // 44 * 44].reshape(-1, 44)
                loud = np.flatnonzero(10 * np.log10(np.mean(ms * ms, axis=1) + 1e-20) >= sus - BOOM_FROM)
                out.append(("boom", start + a + int(loud[0]) * 44 if len(loud) else i * FRAME, sus))
                self.boom_quiet_until = i + 200  # 2 s
        drop = len(self.frames) - (BOOM_PRE + BOOM_SUS + 2)
        if drop > 0:
            del self.frames[:drop]
            self.frame0 += drop


class Clock:
    """Sample index -> CLOCK_MONOTONIC. Each chunk's arrival bounds when its last sample was captured; the least
    delayed arrival in the last CLOCK_WINDOW seconds wins (scheduling jitter only ever adds delay), and a stream that
    paused and resumed is re-learned within that window."""

    def __init__(self):
        self.seen = []  # (arrival, arrival - end / RATE)

    def chunk(self, arrival, end):
        self.seen.append((arrival, arrival - end / RATE))
        while self.seen[0][0] < arrival - CLOCK_WINDOW:
            self.seen.pop(0)

    def at(self, index):
        return min(o for _, o in self.seen) + index / RATE


# ---- the process esp32dash runs ----
def say(*words):
    sys.stdout.write(" ".join(str(w) for w in words) + "\n")
    sys.stdout.flush()


def cs2_stream():
    """(sink-input index, process id, media name) of CS2's audio stream, or None."""
    r = subprocess.run(["pactl", "-f", "json", "list", "sink-inputs"], capture_output=True, text=True, timeout=3,
                       env=dict(os.environ, LC_ALL="C"))
    for s in json.loads(r.stdout or "[]") if r.returncode == 0 else []:
        p = s.get("properties") or {}
        if p.get("application.process.binary") == "cs2" and isinstance(s.get("index"), int):
            return s["index"], p.get("application.process.id"), p.get("media.name")
    return None


def main():
    signal.signal(signal.SIGTERM, lambda *_: sys.exit(0))
    try:
        import numpy as np
        import scipy  # noqa: F401 (scipy.signal resamples a beep sound that is not at 44.1 kHz; imported only then)
    except ImportError as e:
        say("off", "numpy/scipy not installed (%s)" % e)
        return 3
    stream, waited = None, 0.0
    while stream is None:
        try:
            stream = cs2_stream()
        except (OSError, subprocess.SubprocessError, ValueError) as e:
            say("off", "pactl failed: %s" % e)
            return 4
        if stream is None:
            if waited >= 10:
                say("off", "no CS2 audio stream")
                return 4
            time.sleep(1)
            waited += 1
    idx, pid, media = stream
    try:
        tpl = beep_template(find_vpk(pid))
    except (OSError, ValueError, KeyError, struct.error) as e:
        say("off", "no C4 beep sound from CS2's VPK: %s" % e)
        return 5
    proc = subprocess.Popen(["parec", "--monitor-stream=%d" % idx, "--raw", "--format=float32le", "--rate=%d" % RATE,
                             "--channels=1", "--latency-msec=10"],
                            stdout=subprocess.PIPE, stderr=subprocess.DEVNULL, stdin=subprocess.DEVNULL)
    say("info", "listening to CS2 stream %d (%s)" % (idx, media))
    det, clock, rest = Detector(tpl), Clock(), b""
    parent, started = os.getppid(), time.monotonic()
    try:
        fd = proc.stdout.fileno()
        while True:
            data = os.read(fd, 65536)
            now = time.monotonic()
            if not data:
                say("off", "the CS2 stream ended")
                return 0
            if os.getppid() != parent or now - started > MAX_RUN:
                return 0
            data = rest + data
            n = len(data) // 4 * 4
            rest = data[n:]
            x = np.frombuffer(data[:n], "<f4")
            clock.chunk(now, det.end + len(x))
            for kind, index, val in det.feed(x):
                say(kind, "%.4f" % clock.at(index), ("%.2f" if kind == "beep" else "%.1f") % val)
    finally:
        proc.kill()
        proc.wait()


if __name__ == "__main__":
    sys.exit(main())
