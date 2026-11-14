#!/usr/bin/python3
"""Feed the ESP32 dashboard panel over USB serial with this PC's sensors and time.

Protocol: ../PROTOCOL.md. Sensor sources mirror ~/.config/waybar/scripts/*.sh.
Stdlib + pyserial (+ jeepney for MPRIS media state) only; one process, one
thread, no subprocesses.
"""
import argparse
import base64
import collections
import datetime
import glob
import hashlib
import io
import json
import os
import queue
import atexit
import re
import select
import signal
import statistics
import struct
import subprocess
import sys
import threading
import time
import urllib.parse
import urllib.request
import zlib

# Which board is on which port is learned, not configured: the owner moves one USB cable between the desk
# panel and the bedside clock, and both have CH340s with no serial number. Every USB serial port is a
# candidate; only a board that says `READY dash` is fed.
SCAN_GLOB = "/dev/serial/by-path/*-port0"
CH340 = "1a86:7523"  # both panels; not the CH343 (55d3) of a bare ESP32-S3 dev board
SCAN_EVERY = 2.0      # seconds between scans while no panel is being fed
SETTLE = 1.0          # a new device node is left alone this long (enumeration, udev permissions)
ID_WAIT = 5.0         # listen this long for a banner after opening (0.3.2+ says READY again every 3 s)
RESET_WAIT = 6.0      # then, after the one reset pulse (boot to READY takes about 2 s)
RETRY_MIN = 5.0       # backoff between two opens of the same device, doubling
RETRY_MAX = 60.0
LONG_SESSION = 30.0   # a session this long resets the backoff
READY_RE = re.compile(rb"READY ([A-Za-z0-9_.-]+)")
TIME_RESYNC = 3600.0  # resend T hourly
MAX_S = 1023          # bytes allowed after the leading 'S'
DISK_RE = re.compile(r"^(nvme\d+n\d+|sd[a-z])$")

_last_log = {}


def log(key, msg):
    """State-change logging: print only when the message for `key` differs."""
    if _last_log.get(key) != msg:
        _last_log[key] = msg
        print(msg, file=sys.stderr, flush=True)


def rd(path):
    try:
        with open(path) as f:
            return f.read().strip()
    except OSError:
        return None


def rd_int(path):
    v = rd(path)
    try:
        return int(v)
    except (TypeError, ValueError):
        return None


class Sensors:
    def __init__(self):
        self.paths = {}      # cached hwmon dirs by key
        self.cpu_prev = None
        self.disk_prev = {}  # dev -> (r_sectors, w_sectors)
        self.disk_t = {}     # dev -> cached temp path
        self.disk_usb = {}   # dev -> True if attached over USB (external drive)
        self.disk_rot = {}   # dev -> True for spinning disks (queue/rotational)
        self.disk_sata = {}  # dev -> (last temp °C or None, monotonic time of last read)
        self.disk_io = {}    # dev -> monotonic time of the last observed read/write
        self.t_prev = None
        self.net_prev = None  # (time, iface, rx, tx)
        self.dimm = None

    @staticmethod
    def hwmons(name, need=None):
        out = []
        for h in sorted(glob.glob("/sys/class/hwmon/hwmon*")):
            if rd(h + "/name") == name and (need is None or os.path.exists(h + "/" + need)):
                out.append(h)
        return out

    def hw(self, key, name, need=None):
        """Cached hwmon dir by name; caller clears self.paths[key] on a failed read."""
        p = self.paths.get(key)
        if p is None:
            found = self.hwmons(name, need)
            p = self.paths[key] = found[0] if found else None
        return p

    def hw_read(self, key, name, file, need=None):
        h = self.hw(key, name, need)
        if h is None:
            return None
        v = rd_int(h + "/" + file)
        if v is None:
            self.paths[key] = None  # re-resolve next time
        return v

    def cpu_load(self):
        """Busy % since the last call, from /proc/stat: (whole CPU, [cpu0, cpu1, ...]). None the first time."""
        text = rd("/proc/stat")
        if not text:
            return None, None
        now = {}
        for line in text.split("\n"):
            if not line.startswith("cpu"):
                break  # the cpu lines come first
            name, *f = line.split()
            f = [int(x) for x in f]
            now[name] = (sum(f[:8]), f[3] + (f[4] if len(f) > 4 else 0))  # (total, idle + iowait)
        prev, self.cpu_prev = self.cpu_prev, now

        def busy(name):
            if prev is None or name not in prev or name not in now or now[name][0] <= prev[name][0]:
                return None
            (t1, i1), (t0, i0) = now[name], prev[name]
            return min(100, max(0, round(100 * (1 - (i1 - i0) / (t1 - t0)))))
        threads = [busy("cpu%d" % i) for i in range(len(now) - 1)]
        return busy("cpu"), threads if prev is not None else None

    def cpu(self):
        t = self.hw_read("k10", "k10temp", "temp1_input")
        p = self.hw_read("nct", "nct6799", "pwm2")
        load, threads = self.cpu_load()
        out = {"load": load,
               "temp": None if t is None else t // 1000,
               "fan": None if p is None else p * 100 // 255}
        if threads:
            out["th"] = threads
        return out

    def gpu(self):
        def temp(n):
            v = self.hw_read("gpu", "amdgpu", "temp%d_input" % n, "pwm1")
            return None if v is None else v // 1000
        h = self.hw("gpu", "amdgpu", "pwm1")
        load = rd_int(h + "/device/gpu_busy_percent") if h else None
        pw = self.hw_read("gpu", "amdgpu", "pwm1", "pwm1")
        pm = rd_int(h + "/pwm1_max") if h else None
        if not pm or pm <= 0:
            pm = 255
        def scaled(f, div):
            v = rd_int(h + "/" + f) if h else None
            return None if v is None else v // div
        vu = rd_int(h + "/device/mem_info_vram_used") if h else None
        vt = rd_int(h + "/device/mem_info_vram_total") if h else None
        return {"load": load, "edge": temp(1), "hot": temp(2), "mem": temp(3),
                "fan": None if pw is None else pw * 100 // pm,
                "pw": scaled("power1_average", 1000000), "pcap": scaled("power1_cap", 1000000),
                "sclk": scaled("freq1_input", 1000000), "mclk": scaled("freq2_input", 1000000),
                "vram": None if vu is None else round(vu / 1073741824, 1),
                "vramt": None if vt is None else round(vt / 1073741824)}

    def net(self, now):
        iface = None
        try:
            with open("/proc/net/route") as f:
                next(f)
                for ln in f:
                    p = ln.split()
                    if len(p) > 1 and p[1] == "00000000":
                        iface = p[0]
                        break
            counters = {}
            with open("/proc/net/dev") as f:
                for ln in list(f)[2:]:
                    name, _, rest = ln.partition(":")
                    p = rest.split()
                    counters[name.strip()] = (int(p[0]), int(p[8]))
        except (OSError, ValueError, IndexError, StopIteration):
            return {"rx": None, "tx": None}
        if iface in counters:
            rx, tx = counters[iface]
        else:
            iface = None  # fall back to every non-lo interface
            rx = sum(v[0] for k, v in counters.items() if k != "lo")
            tx = sum(v[1] for k, v in counters.items() if k != "lo")
        prev, self.net_prev = self.net_prev, (now, iface, rx, tx)
        if prev is None or prev[1] != iface or now <= prev[0]:
            return {"rx": 0, "tx": 0}
        dt = now - prev[0]
        return {"rx": max(0, int((rx - prev[2]) / dt)), "tx": max(0, int((tx - prev[3]) / dt))}

    def ram(self):
        tot = av = None
        try:
            with open("/proc/meminfo") as f:
                for ln in f:
                    if ln.startswith("MemTotal:"):
                        tot = int(ln.split()[1])
                    elif ln.startswith("MemAvailable:"):
                        av = int(ln.split()[1])
                        break
        except (OSError, ValueError):
            pass
        if not tot or av is None:
            return {"used": None, "total": None, "pct": None, "dimm": []}
        if self.dimm is None or (int(time.monotonic()) % 60 == 0):
            self.dimm = [h + "/temp1_input" for h in self.hwmons("spd5118")]
        dimm = []
        for p in self.dimm:
            v = rd_int(p)
            dimm.append(None if v is None else v // 1000)
        used = tot - av
        return {"used": round(used / 1048576, 1), "total": round(tot / 1048576),
                "pct": used * 100 // tot, "dimm": dimm}

    @staticmethod
    def nvme_temp_path(dev):
        for hd in glob.glob("/sys/block/%s/device/hwmon*" % dev):
            if not os.path.exists(hd + "/temp1_input"):
                continue
            for lab in sorted(glob.glob(hd + "/temp*_label")):
                if rd(lab) == "Composite":
                    return lab[:-6] + "_input"
            return hd + "/temp1_input"
        return None

    @staticmethod
    def sata_temp_path(dev):
        # The drivetemp kernel module exposes SATA SMART temperatures as hwmon under the disk's
        # SCSI device. Without the module there is no path and the temperature stays null.
        for t in glob.glob("/sys/block/%s/device/hwmon/hwmon*/temp1_input" % dev):
            return t
        return None

    def sata_temp(self, dev, now, active):
        """SATA temperature in °C via drivetemp. Reading SMART can reset an HDD's spin-down timer,
        so spinning disks are read only while they had I/O within SATA_HDD_ACTIVE seconds (they are
        awake anyway), plus once when first seen; SSDs are read every SATA_TEMP_EVERY seconds."""
        rot = self.disk_rot.get(dev)
        if rot is None:
            rot = self.disk_rot[dev] = rd("/sys/block/%s/queue/rotational" % dev) == "1"
        last_t, last_read = self.disk_sata.get(dev, (None, None))
        due = last_read is None or now - last_read >= SATA_TEMP_EVERY
        if due and (not rot or last_read is None or now - self.disk_io.get(dev, -1e9) <= SATA_HDD_ACTIVE):
            path = self.disk_t.get(dev) or self.sata_temp_path(dev)
            self.disk_t[dev] = path
            v = rd_int(path) if path else None
            if v is None:
                self.disk_t[dev] = None
            last_t = None if v is None else v // 1000
            self.disk_sata[dev] = (last_t, now)
        return last_t

    def disks(self, now):
        cur = {}
        try:
            with open("/proc/diskstats") as f:
                for ln in f:
                    p = ln.split()
                    if len(p) > 9 and DISK_RE.match(p[2]):
                        cur[p[2]] = (int(p[5]), int(p[9]))
        except (OSError, ValueError):
            return []
        dt = (now - self.t_prev) if self.t_prev else 0
        self.t_prev = now
        # Forget unplugged drives, so a hot-plugged one that comes back under the
        # same name (e.g. sdd) starts from a fresh baseline instead of old counters.
        for gone in self.disk_prev.keys() - cur.keys():
            del self.disk_prev[gone]
            self.disk_t.pop(gone, None)
            self.disk_usb.pop(gone, None)
            self.disk_rot.pop(gone, None)
            self.disk_sata.pop(gone, None)
            self.disk_io.pop(gone, None)
        out = []
        for dev in sorted(cur):
            r, w = cur[dev]
            pr, pw = self.disk_prev.get(dev, (r, w))
            self.disk_prev[dev] = (r, w)
            rate_r = max(0, int((r - pr) * 512 / dt)) if dt > 0 else 0
            rate_w = max(0, int((w - pw) * 512 / dt)) if dt > 0 else 0
            if r != pr or w != pw:
                self.disk_io[dev] = now
            t = None
            if dev.startswith("nvme"):
                if not self.disk_t.get(dev):
                    self.disk_t[dev] = self.nvme_temp_path(dev)
                if self.disk_t[dev]:
                    v = rd_int(self.disk_t[dev])
                    if v is None:
                        self.disk_t[dev] = None
                    else:
                        t = v // 1000
            elif dev.startswith("sd"):
                t = self.sata_temp(dev, now, None)
            if dev not in self.disk_usb:
                self.disk_usb[dev] = "/usb" in os.path.realpath("/sys/block/" + dev)
            m = re.match(r"nvme(\d+)n\d+$", dev)
            entry = {"n": "n" + m.group(1) if m else dev, "t": t, "r": rate_r, "w": rate_w}
            if self.disk_usb[dev]:
                entry["u"] = 1
            out.append(entry)
        return out

    def snapshot(self):
        now = time.monotonic()
        return {"cpu": self.cpu(), "gpu": self.gpu(), "ram": self.ram(), "net": self.net(now),
                "disk": self.disks(now)}


def s_line(snap):
    """Encode `S<json>\n`, shrinking if over the protocol limit."""
    def enc(o):
        return json.dumps(o, separators=(",", ":"))
    body = enc(snap)
    while len(body) > MAX_S and snap["disk"]:
        snap["disk"].pop()
        body = enc(snap)
    return "S" + body


MPRIS = "org.mpris.MediaPlayer2."
PLAYER_IF = MPRIS + "Player"
PROPS_IF = "org.freedesktop.DBus.Properties"
MEDIA_RETRY = 10.0    # seconds between session-bus reconnect attempts
MEDIA_RESYNC = 5.0    # resend M this often while playing
# Audio controls (X line, CMD out / CMD mic): (substring of the sink name, label, icon).
AUDIO_OUTPUTS = [("FiiO_K5_Pro", "FiiO K5 Pro", "headphones"),
                 ("pci-0000_0f_00.6.analog-stereo", "Onboard", "speaker")]
AUDIO_MIC = "HyperX_SoloCast"  # hardware source (NOT the default easyeffects_source)
AUDIO_DEBOUNCE = 0.2           # seconds to coalesce pactl events

# Weather (W line), open-meteo.
WEATHER_LAT, WEATHER_LON, WEATHER_TZ = 52.2297, 21.0122, "Europe/Warsaw"
WEATHER_EVERY = 900.0   # seconds between fetches
WEATHER_RETRY = 120.0   # after a failed fetch
WEEKDAYS = ("Mon", "Tue", "Wed", "Thu", "Fri", "Sat", "Sun")

ART_SIZE = 96         # cover art is sent as ART_SIZE x ART_SIZE RGB565-LE
ART_CAP = 2 * 1024 * 1024   # max bytes fetched per image
ART_CACHE = 8         # converted images kept in memory
ART_RETRY = 30.0      # seconds before retrying a failed image
# Serial link speed. Firmware 0.2.x runs at 115200; 0.3.0+ switches UART0 to 460800 after boot.
# Change this together with the firmware flash (see PROTOCOL.md).
LINK_BAUD = 460800
SATA_TEMP_EVERY = 10.0   # s between SATA temperature reads (temps change slowly)
SATA_HDD_ACTIVE = 60.0   # s: read a spinning disk's temp only if it had I/O this recently
# AD lines (~1 KB each) per 1 s tick. Scaled with the baud so a burst stays well under one tick:
# 8 lines at 115200 (~0.7 s), 32 at 460800 (a whole 25-line cover in ~0.55 s).
ART_LINES_PER_TICK = 8 * (LINK_BAUD // 115200)
CMDS = {"prev": "Previous", "toggle": "PlayPause", "next": "Next"}


def cut(text, n=120):
    """Truncate to at most n UTF-8 bytes on a character boundary."""
    return text.encode()[:n].decode("utf-8", "ignore")


class Art:
    """Fetches and converts cover art in a worker thread; keeps the last ART_CACHE results."""

    def __init__(self):
        self.cache = collections.OrderedDict()  # id -> RGB565-LE bytes
        self.failed = {}                        # id -> monotonic time of failure
        self.pending = set()
        self.lock = threading.Lock()
        self.q = queue.Queue()
        self.thread = None

    def get(self, aid):
        with self.lock:
            return self.cache.get(aid)

    def busy(self):
        with self.lock:
            return bool(self.pending)

    def request(self, url, aid):
        with self.lock:
            if aid in self.cache or aid in self.pending:
                return
            if time.monotonic() - self.failed.get(aid, -1e9) < ART_RETRY:
                return
            self.pending.add(aid)
            if self.thread is None:
                self.thread = threading.Thread(target=self._run, daemon=True)
                self.thread.start()
        self.q.put((url, aid))

    def _run(self):
        while True:
            url, aid = self.q.get()
            while not self.q.empty():  # latest request wins
                with self.lock:
                    self.pending.discard(aid)
                url, aid = self.q.get()
            try:
                data = convert_art(fetch_art(url))
                with self.lock:
                    self.cache[aid] = data
                    while len(self.cache) > ART_CACHE:
                        self.cache.popitem(last=False)
            except Exception as e:
                log("art", "cover art failed (%s): %s" % (url[:80], e))
                with self.lock:
                    self.failed[aid] = time.monotonic()
            finally:
                with self.lock:
                    self.pending.discard(aid)


def fetch_art(url):
    u = urllib.parse.urlparse(url)
    if u.scheme == "file":
        with open(urllib.parse.unquote(u.path), "rb") as f:
            data = f.read(ART_CAP + 1)
    elif u.scheme in ("http", "https"):
        req = urllib.request.Request(url, headers={"User-Agent": "esp32dash"})
        with urllib.request.urlopen(req, timeout=3) as r:
            data = r.read(ART_CAP + 1)
    else:
        raise ValueError("unsupported scheme %r" % u.scheme)
    if len(data) > ART_CAP:
        raise ValueError("image over %d bytes" % ART_CAP)
    return data


def convert_art(data):
    """Image bytes -> centre-cropped square, ART_SIZE^2, RGB565 little-endian."""
    from PIL import Image
    im = Image.open(io.BytesIO(data)).convert("RGB")
    w, h = im.size
    side = min(w, h)
    left, top = (w - side) // 2, (h - side) // 2
    im = im.crop((left, top, left + side, top + side)).resize((ART_SIZE, ART_SIZE), Image.LANCZOS)
    px = im.tobytes()
    vals = [((px[i] >> 3) << 11) | ((px[i + 1] >> 2) << 5) | (px[i + 2] >> 3) for i in range(0, len(px), 3)]
    return struct.pack("<%dH" % len(vals), *vals)


def art_lines(aid, raw):
    """AB / AD... / AE lines (no newlines) for one image."""
    lines = ["AB%s %d %d %d" % (aid, ART_SIZE, ART_SIZE, len(raw))]
    for i in range(0, len(raw), 750):
        lines.append("AD" + base64.b64encode(raw[i:i + 750]).decode())
    lines.append("AE%s %08x" % (aid, zlib.crc32(raw)))
    return lines


class Media:
    """Now-playing state over the session bus (jeepney, blocking, polled)."""

    def __init__(self):
        self.conn = None
        self.next_try = 0.0
        self.target = None   # bus name that commands go to

    def _call(self, name, path, iface, method, sig="", args=()):
        from jeepney import DBusAddress, MessageFlag, new_method_call
        from jeepney.wrappers import unwrap_msg
        msg = new_method_call(DBusAddress(path, name, iface), method, sig, args)
        msg.header.flags |= MessageFlag.no_auto_start  # never spawn playerctld
        # jeepney returns error replies (e.g. ServiceUnknown when playerctld isn't running) as
        # ordinary messages whose body is the error text; unwrap_msg raises DBusErrorResponse.
        return unwrap_msg(self.conn.send_and_get_reply(msg, timeout=0.5))

    def _props(self, name):
        body = self._call(name, "/org/mpris/MediaPlayer2", PROPS_IF, "GetAll", "s", (PLAYER_IF,))
        return {k: v[1] for k, v in body[0].items()}

    def _connect(self, now):
        if self.conn is not None:
            return True
        if now < self.next_try:
            return False
        self.next_try = now + MEDIA_RETRY
        try:
            from jeepney.io.blocking import open_dbus_connection
            self.conn = open_dbus_connection(bus="SESSION")
            log("media", "session bus connected")
            return True
        except Exception as e:
            log("media", "media disabled (session bus unavailable: %s)" % e)
            return False

    def _drop(self, e):
        log("media", "session bus error: %s" % e)
        try:
            self.conn.close()
        except Exception:
            pass
        self.conn = None

    def _find(self):
        from jeepney import DBusErrorResponse
        """Return (bus name for commands, real player bus name, props) or None."""
        try:
            props = self._props(MPRIS + "playerctld")
            names = self._call(MPRIS + "playerctld", "/org/mpris/MediaPlayer2", PROPS_IF, "Get", "ss",
                               ("com.github.altdesktop.playerctld", "PlayerNames"))[0][1]
            return MPRIS + "playerctld", (names[0] if names else MPRIS + "playerctld"), props
        except DBusErrorResponse:
            pass  # playerctld not running (or no players): scan for players ourselves
        # No playerctld: first Playing player, else first Paused one.
        names = self._call("org.freedesktop.DBus", "/org/freedesktop/DBus", "org.freedesktop.DBus", "ListNames")[0]
        best = None
        for n in sorted(x for x in names if x.startswith(MPRIS) and x != MPRIS + "playerctld"):
            try:
                props = self._props(n)
            except Exception:
                continue
            st = props.get("PlaybackStatus")
            if st == "Playing":
                return n, n, props
            if st == "Paused" and best is None:
                best = (n, n, props)
        return best

    def poll(self, now):
        """Return the M payload dict ({} when there is no player), or None if media is unavailable."""
        if not self._connect(now):
            self.target = None
            return {}
        try:
            found = self._find()
        except Exception as e:
            self._drop(e)
            self.target = None
            return {}
        if found is None:
            self.target = None
            return {}
        self.target, real, p = found
        st = str(p.get("PlaybackStatus", "Stopped")).lower()
        md = p.get("Metadata", ("a{sv}", {}))[1] if isinstance(p.get("Metadata"), tuple) else (p.get("Metadata") or {})
        md = {k: v[1] for k, v in md.items()}
        art = md.get("xesam:artist")
        artist = art[0] if isinstance(art, list) and art else (art if isinstance(art, str) else "")
        artist = artist or md.get("xesam:album") or ""

        def secs(v):
            try:
                v = int(v)
            except (TypeError, ValueError):
                return None
            return v // 1000000 if v >= 0 else None
        pl = re.sub(r"\.instance.*$", "", real[len(MPRIS):] if real.startswith(MPRIS) else real)
        return {"st": st if st in ("playing", "paused") else "stopped",
                "ti": cut(str(md.get("xesam:title", ""))), "ar": cut(str(artist)),
                "pos": secs(p.get("Position")), "len": secs(md.get("mpris:length")), "pl": pl,
                "_url": md.get("mpris:artUrl") if isinstance(md.get("mpris:artUrl"), str) else None}

    def command(self, cmd):
        method = CMDS.get(cmd)
        if method is None or self.conn is None or self.target is None:
            return
        try:
            self._call(self.target, "/org/mpris/MediaPlayer2", PLAYER_IF, method)
        except Exception as e:
            log("media", "CMD %s failed: %s" % (cmd, e))


class MediaSync:
    """Decides when an M line needs sending (change, seek, force, or 5 s while playing),
    and queues cover-art transfer lines to follow the M that announces a new `art` id."""

    def __init__(self, media):
        self.media = media
        self.art = Art()
        self.key = None
        self.at = 0.0
        self.pos = None
        self.force = True
        self.art_sent = None   # art id announced in the last M that triggered a transfer
        self.art_force = True
        self.xfer = collections.deque()

    def resync(self):
        """Panel (re)booted or asked for art again: resend M and restart the art transfer."""
        self.force = self.art_force = True
        self.xfer.clear()

    def line(self, now):
        m = self.media.poll(now)
        url = m.pop("_url", None)
        if url:
            aid = hashlib.sha1(url.encode()).hexdigest()[:8]
            self.art.request(url, aid)
            raw = self.art.get(aid)
            if raw is not None:
                m["art"] = aid
        else:
            raw = None
        key = (m.get("st"), m.get("ti"), m.get("ar"), m.get("pl"), m.get("art"))
        send = self.force or key != self.key
        if not send and m.get("st") == "playing":
            expect = None if self.pos is None else self.pos + (now - self.at)
            seeked = (m["pos"] is not None and expect is not None and abs(m["pos"] - expect) > 2)
            send = now - self.at >= MEDIA_RESYNC or seeked
        if not send:
            return None
        self.force, self.key, self.at, self.pos = False, key, now, m.get("pos")
        if m.get("art") != self.art_sent or self.art_force:
            self.xfer.clear()  # art changed mid-transfer: abort, restart with a fresh AB
            if raw is not None:
                self.xfer.extend(art_lines(m["art"], raw))
            self.art_sent, self.art_force = m.get("art"), False
        return "M" + json.dumps(m, separators=(",", ":"), ensure_ascii=False)

    def pump(self, n=ART_LINES_PER_TICK):
        """Up to n pending art-transfer lines for this tick."""
        return [self.xfer.popleft() for _ in range(min(n, len(self.xfer)))]


class Audio:
    """Default output / SoloCast mute via pactl: one long-lived `pactl subscribe` child
    (read inside the select loop) plus short queries on debounced events."""

    def __init__(self):
        self.proc = None
        self.fdn = None
        self.buf = b""
        self.next_start = 0.0
        self.backoff = 2.0
        self.dirty_at = None
        self.force = True
        self.last = None
        self.mic = None  # cached full SoloCast source name; cleared on new/remove events

    @staticmethod
    def _pactl(*args):
        """stdout of a pactl call, or None on failure."""
        try:
            r = subprocess.run(["pactl", *args], capture_output=True, text=True, timeout=2,
                               env=dict(os.environ, LC_ALL="C"))
        except (OSError, subprocess.SubprocessError) as e:
            log("audio", "pactl unavailable: %s" % e)
            return None
        return r.stdout.strip() if r.returncode == 0 else None

    def fd(self, now):
        """Subscribe child's stdout fd (starting/restarting it when due), or None."""
        if self.proc is None and now >= self.next_start:
            try:
                self.proc = subprocess.Popen(["pactl", "subscribe"], stdout=subprocess.PIPE,
                                             stderr=subprocess.DEVNULL, stdin=subprocess.DEVNULL,
                                             env=dict(os.environ, LC_ALL="C"))
                self.fdn = self.proc.stdout.fileno()
                atexit.register(self.proc.kill)
                self.buf = b""
                self.dirty_at = now  # events may have been missed: requery
            except OSError as e:
                self.proc = self.fdn = None
                self._restart_later(now, e)
        return self.fdn

    def _restart_later(self, now, why):
        log("audio", "pactl subscribe unavailable (%s), retrying" % why)
        self.next_start = now + self.backoff
        self.backoff = min(self.backoff * 2, 30.0)

    def readable(self, now):
        try:
            data = os.read(self.fdn, 4096)
        except OSError:
            data = b""
        if not data:
            try:
                self.proc.stdout.close()
                self.proc.wait(timeout=1)
            except Exception:
                pass
            self.proc = self.fdn = None
            self._restart_later(now, "child exited")
            return
        self.backoff = 2.0
        self.buf += data
        *lines, self.buf = self.buf.split(b"\n")
        if len(self.buf) > 4096:
            self.buf = b""
        for ln in lines:
            if re.search(rb" on (sink|source|server)\b", ln):
                if b"'change'" not in ln:
                    self.mic = None  # device added/removed: re-resolve names (they contain serials)
                if self.dirty_at is None:
                    self.dirty_at = now

    def deadline(self):
        return None if self.dirty_at is None else self.dirty_at + AUDIO_DEBOUNCE

    def _names(self, kind):
        out = self._pactl("list", "short", kind)
        return [ln.split("\t")[1] for ln in out.splitlines() if "\t" in ln] if out else []

    def _mic(self):
        if self.mic is None:
            self.mic = next((n for n in self._names("sources")
                             if AUDIO_MIC in n and not n.endswith(".monitor")), None)
        return self.mic

    def _state(self):
        default = self._pactl("get-default-sink")
        out = next((i for i, o in enumerate(AUDIO_OUTPUTS) if default and o[0] in default), None)
        mic = self._mic()
        muted = self._pactl("get-source-mute", mic) if mic else None
        if mic and muted is None:
            self.mic = None  # stale name: re-resolve on the next query
        return {"out": out, "outs": [o[1] for o in AUDIO_OUTPUTS], "icons": [o[2] for o in AUDIO_OUTPUTS],
                "mic": None if muted is None else int("yes" in muted)}

    def poll(self, now):
        """X line when the state changed (or was forced), else None."""
        if not self.force and (self.dirty_at is None or now < self.dirty_at + AUDIO_DEBOUNCE):
            return None
        self.dirty_at = None
        x = self._state()
        if not self.force and x == self.last:
            return None
        self.force, self.last = False, x
        return "X" + json.dumps(x, separators=(",", ":"))

    def command(self, cmd):
        if cmd == "mic":
            mic = self._mic()
            if mic:
                self._pactl("set-source-mute", mic, "toggle")
        elif cmd == "out":
            sinks = self._names("sinks")
            avail = [next((n for n in sinks if o[0] in n), None) for o in AUDIO_OUTPUTS]
            avail = [n for n in avail if n]
            if not avail:
                return
            cur = self._pactl("get-default-sink")
            target = avail[(avail.index(cur) + 1) % len(avail)] if cur in avail else avail[0]
            self._pactl("set-default-sink", target)
        self.force = True


# CS2 bomb timer (B line). The game posts its state to this listener (game state integration, cfg file:
# gamestate_integration_esp32dash.cfg next to this script, installed into CS2's game/csgo/cfg/).
# A player gets no countdown from the game, only round.bomb = planted / defused / exploded; phase_countdowns
# (phase "bomb", phase_ends_in) is spectator data per the community GSI libraries. So the plant time is the arrival
# of "planted", corrected by what past explosions measured, and the panel counts down mp_c4timer on its own clock.
# If phase_countdowns ever does arrive, it is authoritative and every update re-syncs the panel.
GSI_PORT = 3911             # 127.0.0.1 only; must match the cfg's uri
GSI_TOKEN = "esp32dash-c4"  # must match the cfg's auth token; posts without it are refused
GSI_HEARTBEAT = 10.0        # the cfg's heartbeat: CS2 posts at least this often while running
GSI_GONE = 3 * GSI_HEARTBEAT  # no post for this long during a plant: the game went away
C4_MS = 40000               # mp_c4timer default; no gamemode cfg in the installed CS2 overrides it
C4_MS_BY_MODE = {}          # map.mode -> ms, for a mode found to differ
# Calibration: every explosion measures offset = C4 - (exploded arrival - planted arrival). Both events take the same
# road, so a steady delivery delay cancels out; what is left is how late "planted" came compared with "exploded".
# The countdown starts earlier by the median offset; the hints switch early by the spread around it.
BOMB_CAL_FILE = os.path.expanduser("~/.local/state/esp32dash/bomb-calibration.json")
BOMB_CAL_KEEP = 50          # explosions remembered
BOMB_CAL_MIN = 3            # explosions before the error counts as measured
BOMB_CAL_REJECT = 5.0       # s: an offset beyond this is a missed event, not a measurement
BOMB_MARGIN_DEFAULT = 1.0   # s: how early the hints switch until BOMB_CAL_MIN explosions are measured
BOMB_MARGIN_FLOOR = 0.1     # s: never less, however tight the measurements
BOMB_PANEL_PATH = 0.05      # s: USB, the panel's <= 20 ms read and a frame, which the panel cannot correct for
BOMB_GAME_ERROR = 0.1       # s: the error shown while the game itself sends the countdown (phase_countdowns)


def bomb_cal_load(path):
    try:
        with open(path) as f:
            offsets = json.load(f).get("offsets", [])
        return [float(o) for o in offsets if abs(float(o)) <= BOMB_CAL_REJECT][-BOMB_CAL_KEEP:]
    except (OSError, ValueError, TypeError, AttributeError):
        return []


class Gsi:
    """CS2 game state integration: a small HTTP server on 127.0.0.1 (its own thread) and the bomb state derived from
    round.bomb. The serial session reads `rfd` (a pipe that becomes readable on news) and calls take() for B lines."""

    def __init__(self, port=None, cal_file=None):
        self.port = GSI_PORT if port is None else port
        self.cal_file = cal_file or BOMB_CAL_FILE
        self.lock = threading.Lock()
        self.rfd, self.wfd = os.pipe()
        os.set_blocking(self.rfd, False)
        os.set_blocking(self.wfd, False)
        self.planted_at = None   # best estimate of the real plant time (monotonic); None = no bomb ticking
        self.arrival = None      # when "planted" arrived (for the calibration)
        self.from_game = False   # the game sent the countdown (phase_countdowns): no estimate involved
        self.armed = False       # this match was seen without a bomb, so a "planted" is a fresh plant
        self.plant_key = None    # (map phase, map round) at the plant: a change means the round is gone
        self.total_ms = C4_MS
        self.last_post = None
        self.alive = False       # posts are coming (journal: "cs2 connected" / "cs2 gone")
        self.bad_token_at = None # last "cs2 bad token" line (at most one a minute)
        self.pc_note = "absent"  # phase_countdowns in the last post, for the journal
        self.pending = []        # events not yet sent: ("planted", None, pc_note) or ("clear", result, pc_note)
        self.offsets = bomb_cal_load(self.cal_file)

    def start(self):
        import http.server
        gsi = self

        class Handler(http.server.BaseHTTPRequestHandler):
            def do_POST(self):
                try:
                    body = self.rfile.read(int(self.headers.get("Content-Length", 0)))
                    ok = gsi.post(json.loads(body), time.monotonic())
                except (ValueError, TypeError, AttributeError):
                    ok = None
                self.send_response(200 if ok else 403 if ok is False else 400)
                self.send_header("Content-Length", "0")
                self.end_headers()

            def log_message(self, *args):
                pass

        class Server(http.server.HTTPServer):
            def service_actions(self):  # every 0.5 s: "cs2 gone" (and a plant's timeout) with no panel fed, too
                gsi.tick(time.monotonic())

        try:
            server = Server(("127.0.0.1", self.port), Handler)
        except OSError as e:
            log("gsi", "CS2 listener off: 127.0.0.1:%d %s" % (self.port, e))
            return
        self.port = server.server_address[1]
        threading.Thread(target=server.serve_forever, name="gsi", daemon=True).start()
        log("gsi", "CS2 listener on 127.0.0.1:%d" % self.port)

    # ---- calibration ----
    def correction(self):
        return statistics.median(self.offsets) if self.offsets else 0.0

    def measured(self):
        return self.from_game or len(self.offsets) >= BOMB_CAL_MIN

    def margin(self):
        """How early the hints switch (s): the worst error seen around the correction, plus the panel's path."""
        if self.from_game:
            return BOMB_GAME_ERROR + BOMB_PANEL_PATH
        if len(self.offsets) < BOMB_CAL_MIN:
            return BOMB_MARGIN_DEFAULT + BOMB_PANEL_PATH
        c = self.correction()
        return max(BOMB_MARGIN_FLOOR, max(abs(o - c) for o in self.offsets)) + BOMB_PANEL_PATH

    def _calibrate(self, now):
        offset = self.total_ms / 1000 - (now - self.arrival)
        if abs(offset) > BOMB_CAL_REJECT:
            event("bomb calibration: offset %+.2f s rejected (a missed event?)" % offset)
            return
        self.offsets = (self.offsets + [offset])[-BOMB_CAL_KEEP:]
        try:
            os.makedirs(os.path.dirname(self.cal_file), exist_ok=True)
            tmp = self.cal_file + ".tmp"
            with open(tmp, "w") as f:
                json.dump({"offsets": [round(o, 4) for o in self.offsets]}, f)
            os.replace(tmp, self.cal_file)
        except OSError as e:
            log("gsi", "bomb calibration not saved: %s" % e)
        event("bomb calibration: plant arrived %+.2f s late vs the explosion; %d explosions: correction %.2f s, "
              "hints %.2f s early%s" % (offset, len(self.offsets), self.correction(), self.margin(),
                                         "" if self.measured() else " (default until %d)" % BOMB_CAL_MIN))

    # ---- events ----
    def _event(self, ev, arg=None):
        self.pending.append((ev, arg, self.pc_note))
        try:
            os.write(self.wfd, b"!")
        except BlockingIOError:
            pass  # already signalled

    def _clear(self, result, now):
        took = now - self.arrival
        event("bomb %s %.2f s after the plant arrived" % (result, took))
        if result == "exploded" and not self.from_game:
            self._calibrate(now)
        self.planted_at = None
        self.armed = False  # until a round without a bomb is seen again
        self._event("clear", result)

    def post(self, p, now):
        """One state post from the game. Returns False if it is not ours (wrong or no token)."""
        if not isinstance(p, dict) or not isinstance(p.get("auth"), dict) or p["auth"].get("token") != GSI_TOKEN:
            with self.lock:
                if self.bad_token_at is None or now - self.bad_token_at >= 60:
                    self.bad_token_at = now
                    event("cs2 bad token")
            return False
        with self.lock:
            mp = p.get("map") if isinstance(p.get("map"), dict) else None  # absent outside a match
            if self.alive and now - self.last_post > GSI_GONE:
                self.alive = False
                event("cs2 gone")  # the heartbeat stopped, and no tick noticed it yet
            if not self.alive:
                self.alive = True
                event("cs2 connected (map %s)" % ((mp.get("name") or "?") if mp else "none: menu"))
            self.last_post = now
            pc_raw = p.get("phase_countdowns")
            self.pc_note = ("absent" if pc_raw is None else "%s/%s" % (pc_raw.get("phase"), pc_raw.get("phase_ends_in"))
                            if isinstance(pc_raw, dict) else "present")
            rnd = p.get("round") if isinstance(p.get("round"), dict) else {}
            bomb = rnd.get("bomb")
            key = (mp or {}).get("phase"), (mp or {}).get("round")
            pc = p.get("phase_countdowns") if isinstance(p.get("phase_countdowns"), dict) else {}
            game_left = None
            if pc.get("phase") == "bomb":
                try:
                    game_left = float(pc.get("phase_ends_in"))
                except (TypeError, ValueError):
                    pass
            if self.planted_at is None:
                if mp is None:
                    self.armed = False
                elif bomb is None:
                    self.armed = True  # a round without a bomb (yet): the next "planted" is a fresh plant
                elif bomb == "planted" and (self.armed or game_left is not None):
                    self.total_ms = C4_MS_BY_MODE.get(mp.get("mode"), C4_MS)
                    self.arrival, self.plant_key, self.from_game = now, key, game_left is not None
                    if self.from_game:
                        self.planted_at = now - (self.total_ms / 1000 - game_left)
                    else:
                        self.planted_at = now - self.correction()
                    event("bomb planted (%s, C4 %d s, %s, hints %.2f s early)" % (
                        mp.get("mode"), self.total_ms // 1000,
                        "countdown from the game" if self.from_game else "plant time from its arrival",
                        self.margin()))
                    self._event("planted")
                elif bomb == "planted" and self.armed is not None:
                    event("bomb already planted when first seen: no timer (its plant time is unknown)")
                    self.armed = None  # said once
                return True
            if game_left is not None:  # the game's own countdown: authoritative, re-sync on every update
                at = now - (self.total_ms / 1000 - game_left)
                if not self.from_game or abs(at - self.planted_at) > 0.02:
                    self.planted_at, self.from_game = at, True
                    self._event("planted")
            if bomb in ("defused", "exploded"):
                self._clear(bomb, now)
            elif mp is None:
                self._clear("gone", now)  # back in the menu
            elif bomb != "planted" or rnd.get("phase") in ("over", "freezetime") or key != self.plant_key:
                self._clear("over", now)  # round ended (e.g. all CTs dead), restart, warmup, map change
        return True

    def tick(self, now):
        with self.lock:
            if self.alive and now - self.last_post > GSI_GONE:
                self.alive = False
                event("cs2 gone")
            if self.planted_at is not None and now - max(self.last_post, self.arrival) > GSI_GONE:
                self.pc_note = "n/a"  # no post behind this one
                self._clear("gone", now)

    def planted_line(self, now):
        """B planted <ms since the plant> <C4 ms> <hint margin ms> <1 = the error is measured>"""
        return "B planted %d %d %d %d" % (round((now - self.planted_at) * 1000), self.total_ms,
                                          round(self.margin() * 1000), self.measured())

    def _drain(self, now):
        """[(B line, phase_countdowns note)] for the news since the last call (and clears the wake-up pipe)."""
        try:
            while os.read(self.rfd, 64):
                pass
        except BlockingIOError:
            pass
        with self.lock:
            events, self.pending = self.pending, []
            out = []
            for ev, arg, pc in events:
                if ev == "planted":
                    if self.planted_at is not None:
                        out.append((self.planted_line(now), pc))
                else:
                    out.append(("B clear %s" % arg, pc))
            return out

    @staticmethod
    def _journal(line, pc):
        """One journal line per B line handed to the panel: its fields, and phase_countdowns in the post behind it
        (does a player ever get the game's countdown?)."""
        f = line.split()
        if f[1] == "planted":
            event("cs2 B planted ms=%s total=%s margin=%s measured=%s phase_countdowns=%s" % (*f[2:6], pc))
        else:
            event("cs2 B clear %s phase_countdowns=%s" % (f[2], pc))

    def take(self, now):
        """The B lines to send now (and clears the wake-up pipe)."""
        out = self._drain(now)
        for line, pc in out:
            self._journal(line, pc)
        return [line for line, _ in out]

    def resync(self, now):
        """After a panel (re)announces itself: drop older news, return the line for a bomb that is ticking, if any."""
        self._drain(now)
        with self.lock:
            if self.planted_at is None:
                return None
            line, pc = self.planted_line(now), self.pc_note
        self._journal(line, pc)
        return line


class Weather:
    """open-meteo forecast fetched in a worker thread; `line` is the latest good W line."""

    def __init__(self):
        self.line = None
        self.ver = 0
        self.thread = None

    def start(self):
        if self.thread is None:
            self.thread = threading.Thread(target=self._run, daemon=True)
            self.thread.start()

    def _run(self):
        while True:
            try:
                self.line = build_weather(fetch_weather())
                self.ver += 1
                log("weather", "weather updated")
                delay = WEATHER_EVERY
            except Exception as e:
                log("weather", "weather fetch failed: %s" % e)
                delay = WEATHER_RETRY
            time.sleep(delay)

    def pending(self, sent_ver):
        """(line, ver) if there is a W line newer than sent_ver, else None."""
        return (self.line, self.ver) if self.line and self.ver != sent_ver else None


def fetch_weather():
    q = urllib.parse.urlencode({
        "latitude": WEATHER_LAT, "longitude": WEATHER_LON, "timezone": WEATHER_TZ, "forecast_days": 5,
        "current": "temperature_2m,apparent_temperature,weather_code,is_day,relative_humidity_2m,"
                   "wind_speed_10m,precipitation",
        "hourly": "temperature_2m,weather_code,precipitation_probability",
        "daily": "weather_code,temperature_2m_max,temperature_2m_min,precipitation_probability_max,"
                 "sunrise,sunset"}, safe=",")
    with urllib.request.urlopen("https://api.open-meteo.com/v1/forecast?" + q, timeout=10) as r:
        return json.load(r)


def build_weather(d):
    def n(v):
        return None if v is None else round(v)
    c, h, dy = d["current"], d["hourly"], d["daily"]
    # Next 24 h as 6 slots of 4 h, starting on a round 4-h mark (14:20 -> 16, 20, 00, 04, 08, 12).
    # Each slot summarises its whole window: temperature at the slot hour, the most significant
    # weather (WMO codes rise with severity) and the highest rain chance, so a mid-window shower shows.
    first = next(i for i, t in enumerate(h["time"]) if t > c["time"] and int(t[11:13]) % 4 == 0)

    def slot(i):
        win = range(i, min(i + 4, len(h["time"])))
        codes = [h["weather_code"][j] for j in win if h["weather_code"][j] is not None]
        rain = [h["precipitation_probability"][j] for j in win if h["precipitation_probability"][j] is not None]
        return [int(h["time"][i][11:13]), n(h["temperature_2m"][i]), max(codes) if codes else None,
                max(rain) if rain else None]
    hr = [slot(i) for i in range(first, first + 24, 4)]
    days = [[WEEKDAYS[datetime.date.fromisoformat(dy["time"][i]).weekday()], dy["weather_code"][i],
             n(dy["temperature_2m_max"][i]), n(dy["temperature_2m_min"][i]),
             dy["precipitation_probability_max"][i]] for i in range(5)]
    w = {"t": n(c["temperature_2m"]), "fl": n(c["apparent_temperature"]), "c": c["weather_code"],
         "d": c["is_day"], "h": n(c["relative_humidity_2m"]), "w": n(c["wind_speed_10m"]),
         "p": c["precipitation"], "sr": dy["sunrise"][0][11:16], "ss": dy["sunset"][0][11:16],
         "hr": hr, "dy": days, "at": time.strftime("%H:%M")}
    line = "W" + json.dumps(w, separators=(",", ":"))
    if len(line) > MAX_S + 1:
        raise ValueError("W line too long (%d)" % len(line))
    return line


def t_line():
    now = time.time()
    return "T%d" % int(now + time.localtime(now).tm_gmtoff)


def run_dry(sensors, once, audio, weather):
    sensors.snapshot()  # baseline for deltas
    media = MediaSync(Media())
    wver = 0
    time.sleep(1)
    while True:
        t0 = time.monotonic()
        print(s_line(sensors.snapshot()), flush=True)
        m = media.line(t0)
        if once and media.art.busy():  # let the worker finish, then re-announce with art
            while media.art.busy() and time.monotonic() - t0 < 5:
                time.sleep(0.05)
            m = media.line(time.monotonic()) or m
        if m:
            print(m, flush=True)
        xf = media.pump(10 ** 6)
        if xf:
            print(xf[0], "AD x%d" % (len(xf) - 2), xf[-1], sep="\n", flush=True)
        if once:
            x = audio.poll(t0)
            if x:
                print(x, flush=True)
            while weather.pending(wver) is None and time.monotonic() - t0 < 8:
                time.sleep(0.1)
        w = weather.pending(wver)
        if w:
            print(w[0], flush=True)
            wver = w[1]
        if once:
            return
        # Sleep out the tick, still servicing pactl events.
        while True:
            now = time.monotonic()
            afd = audio.fd(now)
            wake = min([t0 + 1] + ([audio.deadline()] if audio.deadline() else []))
            r = select.select([afd] if afd is not None else [], [], [], max(0, wake - now))[0]
            now = time.monotonic()
            if r:
                audio.readable(now)
            x = audio.poll(now)
            if x:
                print(x, flush=True)
            if now >= t0 + 1:
                break
            if afd is None:
                time.sleep(max(0, min(0.2, t0 + 1 - now)))


class Foreign(Exception):
    """The board on the port is not a dash panel (its banner, or why we gave up on one)."""


def event(msg):
    """One-off device events (opened, banner, left alone, reset); unlike log(), never deduplicated."""
    print(msg, file=sys.stderr, flush=True)


def device_id(path):
    """(identity, USB "vendor:product") of the board behind `path`, or (None, None) if the node is gone.
    The identity changes on every plug-in, even when the node name comes back the same: it holds the
    device node's inode and, for USB, the bus device number, which the kernel bumps on each enumeration."""
    try:
        st = os.stat(path)
    except OSError:
        return None, None
    real = os.path.realpath(path)
    vid, usb = "", ""
    d = "/sys/class/tty/%s/device" % os.path.basename(real)
    d = os.path.realpath(d) if os.path.exists(d) else ""
    while d.startswith("/sys/devices/"):
        if os.path.exists(os.path.join(d, "idVendor")):
            vid = "%s:%s" % (rd(os.path.join(d, "idVendor")), rd(os.path.join(d, "idProduct")))
            usb = "%s-%s" % (rd(os.path.join(d, "busnum")), rd(os.path.join(d, "devnum")))
            break
        d = os.path.dirname(d)
    return (real, st.st_rdev, st.st_ino, usb), vid


def open_port(serial, port):
    """Opens without the reset pulse. Linux raises DTR and RTS together when the port opens (one
    ch341 control transfer), which the board's T1/T2 auto-reset ignores. pyserial then re-applies
    ser.dtr and ser.rts one at a time; with both left at True that changes nothing. (Up to 0.3.1 they
    were set to False: clearing DTR first left RTS asserted alone, which pulls EN low through T1, so
    every open reset the board.) Closing drops both together (HUPCL): no reset either."""
    ser = serial.Serial()
    ser.port = port
    ser.baudrate = LINK_BAUD
    ser.timeout = 0
    ser.write_timeout = 2
    ser.dtr = True
    ser.rts = True
    ser.open()
    return ser


def pulse_reset(ser):
    """esptool's hard reset: RTS asserted alone pulls EN low (T1), DTR off keeps IO0 high, so the board
    boots its app. Only for a board that stayed silent: a dash panel up to 0.3.1 says READY only at boot."""
    ser.dtr = False
    ser.rts = True
    time.sleep(0.1)
    ser.rts = False


def read_some(ser, path):
    """Whatever is waiting on the port; b"" if nothing. A select() wake-up with no data (seen with a
    board talking at another baud rate) is not a disconnect unless the device node is gone too."""
    data = ser.read(4096)
    if not data:
        if not os.path.exists(path):
            raise OSError("device gone")
        time.sleep(0.02)
    return data


def wait_banner(ser, path, seconds, buf=b""):
    """Listens for `READY <who>` (anywhere in a line: the ROM log at 115200 is garbage at LINK_BAUD) and
    never writes. Returns (who, banner line, the input after it), or (None, None, buf) on timeout."""
    end = time.monotonic() + seconds
    while True:
        *lines, buf = buf.split(b"\n")
        for i, ln in enumerate(lines):
            m = READY_RE.search(ln)
            if m:
                rest = b"\n".join(lines[i + 1:] + [buf])
                return m.group(1).decode("ascii", "replace"), ln[m.start():].strip().decode("ascii", "replace"), rest
        left = end - time.monotonic()
        if left <= 0:
            return None, None, buf
        if select.select([ser.fileno()], [], [], min(left, 0.5))[0]:
            buf += read_some(ser, path)
            if len(buf) > 8192:
                buf = buf[-1024:]


def probe(serial, path, reset_silent):
    """Opens `path` and finds out what is on it, without writing a byte. Returns (ser, banner, rest) for a
    dash panel; raises Foreign (port closed) for anything else."""
    ser = open_port(serial, path)
    try:
        who, banner, rest = wait_banner(ser, path, ID_WAIT)
        if who is None and reset_silent:
            event("%s: silent for %ds, one reset pulse" % (path, ID_WAIT))
            try:
                pulse_reset(ser)
            except OSError as e:
                event("%s: no reset pulse possible (%s)" % (path, e))
            who, banner, rest = wait_banner(ser, path, RESET_WAIT, rest)
        if who != "dash":
            raise Foreign(banner or "no banner")
        return ser, banner, rest
    except BaseException:
        ser.close()
        raise


# The PC going down: on SIGTERM the panel is told `PWR off` (it goes dark; PROTOCOL.md) for a shutdown or logout, but not
# for `systemctl --user restart/stop esp32dash`. Told apart by systemd's own Manager.SystemState on both buses: either
# manager `stopping` is a shutdown (system) or a logout (user). A check that fails or does not answer in time also
# counts as one (a bus already gone); a restart or stop has both running (or degraded). Read-only Get calls, no
# subprocesses. The panel's own failsafe (60 s without a line) covers the rest: suspend, a crash, SIGKILL.
STOP_CHECK_S = 0.5    # both buses together; each read runs in its own thread (jeepney's Hello has no timeout)
FED = [None]          # the serial port of the panel being fed, for the SIGTERM handler


def systemd_state(bus):
    """org.freedesktop.systemd1.Manager.SystemState on bus "SYSTEM" (the system manager) or "SESSION" (the user's)."""
    from jeepney import DBusAddress, MessageFlag, new_method_call
    from jeepney.io.blocking import open_dbus_connection
    from jeepney.wrappers import unwrap_msg
    conn = open_dbus_connection(bus=bus, auth_timeout=STOP_CHECK_S)
    try:
        msg = new_method_call(DBusAddress("/org/freedesktop/systemd1", "org.freedesktop.systemd1", PROPS_IF), "Get",
                              "ss", ("org.freedesktop.systemd1.Manager", "SystemState"))
        msg.header.flags |= MessageFlag.no_auto_start
        # unwrap_msg: jeepney returns an error reply as a plain message; this raises DBusErrorResponse instead.
        sig, value = unwrap_msg(conn.send_and_get_reply(msg, timeout=STOP_CHECK_S))[0]
    finally:
        conn.close()
    if sig != "s" or not isinstance(value, str):
        raise ValueError("SystemState is %r" % (value,))
    return value


def stop_is_shutdown():
    """(True if this SIGTERM is a shutdown or logout, "system <state>, user <state>")."""
    states = {}

    def read(bus):
        try:
            states[bus] = systemd_state(bus)
        except Exception as e:
            states[bus] = "check failed: %s" % type(e).__name__

    threads = [threading.Thread(target=read, args=(bus,), daemon=True) for bus in ("SYSTEM", "SESSION")]
    for t in threads:
        t.start()
    end = time.monotonic() + STOP_CHECK_S
    for t in threads:
        t.join(max(0.0, end - time.monotonic()))
    got = [states.get(bus, "check failed: no answer in %.1f s" % STOP_CHECK_S) for bus in ("SYSTEM", "SESSION")]
    return any(v == "stopping" or v.startswith("check failed") for v in got), "system %s, user %s" % tuple(got)


def pwr_off_if_shutdown():
    """For SIGTERM: `PWR off` to the panel being fed, if the PC is going down."""
    ser = FED[0]
    if ser is None:
        return
    down, why = stop_is_shutdown()
    if not down:
        event("stopping (%s): restart or stop, panel left on" % why)
        return
    try:
        ser.write(b"\nPWR off\n")  # the newline ends a line this signal may have cut short
        ser.flush()
        event("stopping (%s): PWR off sent" % why)
    except Exception as e:
        event("stopping (%s): PWR off not sent: %s" % (why, e))


def on_sigterm(*_):
    pwr_off_if_shutdown()
    sys.exit(0)  # run atexit: reap the pactl child


def run_serial(sensors, ports, reset_silent=True, gsi=None):
    """Scans for boards and feeds the first dash panel found, until it goes away; then scans again.
    A board that is not a dash panel is opened once, never written to, and left alone until its device
    node goes away (unplugged, or the cable moved). Opens of the same board back off from RETRY_MIN."""
    import serial
    media = MediaSync(Media())
    audio, weather = Audio(), Weather()
    weather.start()
    if gsi is None:
        gsi = Gsi()
        gsi.start()
    seen, left, next_try, fails = {}, {}, {}, {}
    log("link", "scanning %s" % ports())
    while True:
        now = time.monotonic()
        present = {}
        for path in sorted(glob.glob(ports())):
            ident, vid = device_id(path)
            if ident is not None and vid in ("", CH340):  # "": not USB (the test's ptys)
                present.setdefault(ident, path)  # udev makes two by-path links (usb-, usbv2-) per port
        for ident in [i for i in seen if i not in present]:
            if ident in left:
                event("%s: gone (was left alone: %s)" % (ident[0], left[ident]))
            for d in (seen, left, next_try, fails):
                d.pop(ident, None)
        for ident, path in present.items():
            seen.setdefault(ident, now)
            if ident in left or now < next_try.get(ident, 0) or now - seen[ident] < SETTLE:
                continue
            started = time.monotonic()
            try:
                event("%s: opening (%s)" % (path, ident[0]))
                ser, banner, rest = probe(serial, path, reset_silent)
                try:
                    log("link", "connected %s" % path)
                    FED[0] = ser
                    session(sensors, ser, path, banner, rest, media, audio, weather, gsi)
                finally:
                    FED[0] = None
                    ser.close()
            except Foreign as e:
                event("%s: not a dash panel (%s): left alone until it is unplugged" % (path, e))
                left[ident] = str(e)
                log("link", "idle")
                break
            except (serial.SerialException, OSError) as e:
                log("link", "disconnected: %s" % e)
            if time.monotonic() - started >= LONG_SESSION:
                fails[ident] = 0
            fails[ident] = fails.get(ident, 0) + 1
            next_try[ident] = time.monotonic() + min(RETRY_MAX, RETRY_MIN * 2 ** (fails[ident] - 1))
            break  # rescan: the session may have lasted hours
        wake = SCAN_EVERY  # sooner if a board is due (settled, or its backoff over)
        for ident in present:
            if ident in seen and ident not in left:
                due = max(seen[ident] + SETTLE, next_try.get(ident, 0))
                wake = min(wake, max(0.1, due - time.monotonic()))
        time.sleep(wake)


def session(sensors, ser, path, banner, buf, media, audio, weather, gsi):
    """Feeds a dash panel that has just said `banner` (READY dash ...) until the link fails."""
    sensors.cpu_prev = None
    sensors.disk_prev = {}
    sensors.t_prev = None
    sensors.net_prev = None
    sensors.snapshot()  # baseline so the first S has real deltas
    fd = ser.fileno()
    lines = [banner.encode()]  # handled like any later READY: T now, then everything resent
    next_s = time.monotonic()
    while True:
        now = time.monotonic()
        # Drain input without blocking.
        afd = audio.fd(now)
        wake = next_s
        if audio.deadline():
            wake = min(wake, audio.deadline())
        r, _, _ = select.select([fd, gsi.rfd] + ([afd] if afd is not None else []), [], [], max(0, wake - now))
        if gsi.rfd in r:  # CS2 news: out at once, ahead of the 1 s tick
            for b in gsi.take(time.monotonic()):
                ser.write((b + "\n").encode())
        if afd is not None and afd in r:
            audio.readable(now)
        if fd in r:
            buf += read_some(ser, path)
            if len(buf) > 8192:
                buf = buf[-1024:]
        if fd in r or lines:
            *more, buf = buf.split(b"\n")
            lines += more
            for ln in lines:
                # Search, not prefix-match: after a reset the ROM boot log arrives at 115200 while we
                # read at LINK_BAUD, so garbage with no newline is glued to the front of READY.
                m = READY_RE.search(ln)
                if m and m.group(1) != b"dash":
                    raise Foreign(ln[m.start():].strip().decode("ascii", "replace"))
                if m:
                    # Every READY (after a reboot, or 0.3.2+ repeating it after 3 s without host lines)
                    # gets T and a full resend.
                    ln = ln[m.start():]
                    log("panel", "panel READY: " + ln.strip().decode("ascii", "replace"))
                    ser.write(("PWR on\n" + t_line() + "\n").encode())  # the PC is on: wakes a dark panel (0.3.5+)
                    last_t = time.monotonic()
                    next_s = last_t + 1
                    media.resync()
                    audio.force = True
                    wver = 0
                    b = gsi.resync(time.monotonic())  # a bomb already ticking: the panel joins mid-countdown
                    if b:
                        ser.write((b + "\n").encode())
                elif ln.startswith(b"HEAP "):  # the panel's memory every 5 min (0.3.4+): into the journal
                    event("panel " + ln.strip().decode("ascii", "replace"))
                elif ln.startswith(b"CMD "):
                    cmd = ln[4:].strip().decode("ascii", "replace")
                    if cmd in CMDS:
                        media.media.command(cmd)
                        media.force = True
                        next_s = time.monotonic()  # send M (and S) now
                    elif cmd in ("out", "mic"):
                        audio.command(cmd)  # sets audio.force: X goes out below
                    elif cmd == "art":
                        media.resync()
                        next_s = time.monotonic()
            lines = []
        now = time.monotonic()
        gsi.tick(now)
        x = audio.poll(now)
        if x:
            ser.write((x + "\n").encode())
        w = weather.pending(wver)
        if w:
            ser.write((w[0] + "\n").encode())
            wver = w[1]
        if now >= next_s:
            if now - last_t >= TIME_RESYNC:
                ser.write((t_line() + "\n").encode())
                last_t = now
            ser.write((s_line(sensors.snapshot()) + "\n").encode())
            m = media.line(now)
            if m:
                ser.write((m + "\n").encode())
            xf = media.pump()
            if xf:
                ser.write(("\n".join(xf) + "\n").encode())
            next_s += 1
            if next_s < now:
                next_s = now + 1


def main():
    ap = argparse.ArgumentParser(description=__doc__)
    ap.add_argument("--scan", default=SCAN_GLOB, metavar="GLOB",
                    help="device nodes to try (default %(default)s); only a board saying READY dash is fed")
    ap.add_argument("--port", help="try only this device node (still only fed if it says READY dash)")
    ap.add_argument("--no-reset", action="store_true",
                    help="never pulse the reset of a board that stays silent (fine once every desk runs 0.3.2+, "
                         "which repeats READY; a 0.3.1 desk is then never fed)")
    ap.add_argument("--dry-run", action="store_true", help="print S lines to stdout, no serial")
    ap.add_argument("--once", action="store_true", help="with --dry-run: print one snapshot and exit")
    a = ap.parse_args()
    sensors = Sensors()
    signal.signal(signal.SIGTERM, on_sigterm)
    try:
        if a.dry_run:
            weather = Weather()
            weather.start()
            run_dry(sensors, a.once, Audio(), weather)
        else:
            pattern = glob.escape(a.port) if a.port else a.scan
            run_serial(sensors, lambda: pattern, reset_silent=not a.no_reset)
    except KeyboardInterrupt:
        pass


if __name__ == "__main__":
    main()
