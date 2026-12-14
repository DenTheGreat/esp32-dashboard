#!/usr/bin/python3
"""Feed the ESP32 dashboard panel over USB serial with this PC's sensors, time, media, weather and game state.

Protocol: ../PROTOCOL.md. Setup and configuration: ../README.md.

The main thread scans the serial ports and runs one session per dash panel: once a second it sends the stats
(`Sensors`: /proc, /sys, NVML), and it forwards media state (`Media`, MPRIS over D-Bus via jeepney) with cover art,
audio controls (`Audio`, via `pactl`), weather (`Weather`, open-meteo) and connection health (`NetHealth`). A
background thread runs the game state listener (`Gsi`, CS2 and Dota 2 on 127.0.0.1) and others do the network
and D-Bus work. Needs pyserial; jeepney (media), numpy and scipy (the bomb's beep sync), and Pillow (cover art)
are optional, and `--setup` writes the config interactively.
"""
import argparse
import base64
import bisect
import collections
import datetime
import glob
import hashlib
import importlib.util
import io
import json
import os
import queue
import atexit
import re
import select
import shutil
import signal
import socket
import statistics
import struct
import subprocess
import sys
import threading
import time
import traceback
import urllib.parse
import urllib.request
import zlib

sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))  # dota.py next to this file, however it is loaded
import dota  # noqa: E402

# Which board is on which port is learned, not configured: CH340s have no serial number, and a cable may move
# between boards. Every USB serial port is a candidate; only a board that says `READY dash` is fed.
SCAN_GLOB = "/dev/serial/by-path/*-port0"
CH340 = "1a86:7523"  # both panels; not the CH343 (55d3) of a bare ESP32-S3 dev board
SCAN_EVERY = 2.0      # seconds between scans while no panel is being fed
SETTLE = 1.0          # a new device node is left alone this long (enumeration, udev permissions)
ID_WAIT = 5.0         # listen this long for a banner after opening (the panel repeats READY every 3 s)
RESET_WAIT = 6.0      # then, after the one reset pulse (boot to READY takes about 2 s)
RETRY_MIN = 5.0       # backoff between two opens of the same device, doubling
RETRY_MAX = 60.0
LONG_SESSION = 30.0   # a session this long resets the backoff
READY_RE = re.compile(rb"READY ([A-Za-z0-9_.-]+)")
TIME_RESYNC = 3600.0  # resend T hourly, and at once when the UTC offset changes (DST)
ERR_EVERY = 10.0      # s: each kind of panel ERR line is journalled at most this often (with a count of the rest)
MAX_S = 1023          # bytes allowed after the leading 'S'
DISK_RE = re.compile(r"^(nvme\d+n\d+|sd[a-z])$")

_last_log = {}
CONFIG_PATH = os.path.expanduser("~/.config/esp32dash/config.toml")
CONFIG = {}  # main() loads it; every key is optional (host/config.example.toml)


def log(key, msg):
    """State-change logging: print only when the message for `key` differs."""
    if _last_log.get(key) != msg:
        _last_log[key] = msg
        print(msg, file=sys.stderr, flush=True)


def load_config(path):
    """The optional TOML config as a dict ({} when there is none, or it is broken: then everything is auto)."""
    import tomllib
    try:
        with open(path, "rb") as f:
            cfg = tomllib.load(f)
    except FileNotFoundError:
        log("config", "no %s: everything auto-detected" % path)
        return {}
    except (OSError, tomllib.TOMLDecodeError) as e:
        log("config", "%s ignored: %s" % (path, e))
        return {}
    log("config", "config: %s (%s)" % (path, ", ".join(sorted(cfg)) or "empty"))
    return cfg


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


# Sensors are found, not configured: hwmon chips by name and label, never by index. Only the CPU fan needs config
# (which header it is depends on the board). See README.md "Other PCs".
CPU_TEMP_HWMON = (("k10temp", ("Tctl", "Tdie")), ("zenpower", ("Tctl", "Tdie")), ("coretemp", ("Package id 0",)))
CPU_TEMP_ZONES = ("x86_pkg_temp", "cpu-thermal", "cpu_thermal", "acpitz")  # thermal_zone types, in this order
DIMM_HWMON = ("spd5118", "jc42")  # DDR5, DDR4
RESOLVE_EVERY = 30.0              # s: a sensor that is not there is looked for again this often


def parse_cpulist(text):
    """"0,8" / "0-1" / "0-3,8-11" -> [ints]; [] for None or junk."""
    out = []
    for part in (text or "").split(","):
        a, _, b = part.strip().partition("-")
        try:
            out += list(range(int(a), int(b or a) + 1))
        except ValueError:
            return []
    return out


def nvml_open():
    """libnvidia-ml (NVIDIA's driver library) through ctypes, or None. Tests replace this."""
    import ctypes
    try:
        return ctypes.CDLL("libnvidia-ml.so.1")
    except OSError:
        return None


class Nvml:
    """An NVIDIA GPU through NVML (ctypes; no subprocess). Every reading that fails is None."""

    def __init__(self, lib, pci=None):
        import ctypes
        self.c, self.lib = ctypes, lib
        if lib.nvmlInit_v2() != 0:
            raise OSError("nvmlInit failed")
        self.dev = ctypes.c_void_p()
        if pci:
            ok = lib.nvmlDeviceGetHandleByPciBusId_v2(pci.encode(), ctypes.byref(self.dev)) == 0
        else:
            n = ctypes.c_uint()
            ok = (lib.nvmlDeviceGetCount_v2(ctypes.byref(n)) == 0 and n.value > 0
                  and lib.nvmlDeviceGetHandleByIndex_v2(0, ctypes.byref(self.dev)) == 0)
        if not ok:
            raise OSError("no NVIDIA GPU")

    def _uint(self, fn, *args):
        v = self.c.c_uint()
        return v.value if getattr(self.lib, fn)(self.dev, *args, self.c.byref(v)) == 0 else None

    def read(self):
        c = self.c

        class Util(c.Structure):
            _fields_ = [("gpu", c.c_uint), ("memory", c.c_uint)]

        class Mem(c.Structure):
            _fields_ = [("total", c.c_ulonglong), ("free", c.c_ulonglong), ("used", c.c_ulonglong)]
        u, m = Util(), Mem()
        load = u.gpu if self.lib.nvmlDeviceGetUtilizationRates(self.dev, c.byref(u)) == 0 else None
        mem = self.lib.nvmlDeviceGetMemoryInfo(self.dev, c.byref(m)) == 0
        pw, cap = self._uint("nvmlDeviceGetPowerUsage"), self._uint("nvmlDeviceGetEnforcedPowerLimit")  # mW
        return {"load": load, "edge": self._uint("nvmlDeviceGetTemperature", 0), "hot": None, "mem": None,
                "fan": self._uint("nvmlDeviceGetFanSpeed"),
                "pw": None if pw is None else pw // 1000, "pcap": None if cap is None else cap // 1000,
                "sclk": self._uint("nvmlDeviceGetClockInfo", 0), "mclk": self._uint("nvmlDeviceGetClockInfo", 2),
                "vram": round(m.used / 1073741824, 1) if mem else None,
                "vramt": round(m.total / 1073741824) if mem else None}


NO_GPU = {"load": None, "edge": None, "hot": None, "mem": None, "fan": None, "pw": None, "pcap": None,
          "sclk": None, "mclk": None, "vram": None, "vramt": None}


class Sensors:
    def __init__(self, sys_root="/sys", proc_root="/proc", config=None):
        self.sys, self.proc = sys_root, proc_root
        self.cfg = CONFIG if config is None else config
        self.paths = {}      # key -> (resolved file or None, monotonic time it was resolved)
        self.cpu_prev = None
        self.th_order = None # logical CPU ids in the order `th` is sent
        self.gpu_src = None  # ("amd" | "intel", hwmon dir) or ("nvml", Nvml); resolved lazily
        self.gpu_at = None
        self.energy_prev = None  # (time, µJ) for an Intel GPU's average power
        self.disk_prev = {}  # dev -> (r_sectors, w_sectors)
        self.disk_t = {}     # dev -> cached temp path
        self.disk_usb = {}   # dev -> True if attached over USB (external drive)
        self.disk_rot = {}   # dev -> True for spinning disks (queue/rotational)
        self.disk_sata = {}  # dev -> (last temp °C or None, monotonic time of last read)
        self.disk_io = {}    # dev -> monotonic time of the last observed read/write
        self.t_prev = None
        self.net_prev = None  # (time, iface, rx, tx)
        self.dimm = None

    def hwmons(self, name):
        return [h for h in sorted(glob.glob(self.sys + "/class/hwmon/hwmon*")) if rd(h + "/name") == name]

    @staticmethod
    def labelled(h, kind, labels):
        """h/<kind>N_input whose <kind>N_label is the first of `labels` present, else None."""
        found = {rd(f): f[:-6] + "_input" for f in glob.glob(h + "/%s*_label" % kind)}
        return next((found[x] for x in labels if x in found), None)

    def read(self, key, resolve):
        """An int from the file resolve() finds, cached; a failed read re-resolves (now, or every RESOLVE_EVERY s
        while there is nothing to find)."""
        path, at = self.paths.get(key, (None, None))
        if path is None and (at is None or time.monotonic() - at >= RESOLVE_EVERY):
            path = resolve()
            self.paths[key] = (path, time.monotonic())
        v = rd_int(path) if path else None
        if path and v is None:
            self.paths[key] = (None, None)
        return v

    def _cpu_temp(self):
        c = self.cfg.get("cpu_temp")
        if isinstance(c, dict):  # chosen in --setup: {chip, sensor (a label or "tempN")} or {zone}
            if c.get("zone"):
                return next((z + "/temp" for z in sorted(glob.glob(self.sys + "/class/thermal/thermal_zone*"))
                             if rd(z + "/type") == c["zone"]), None)
            for h in self.hwmons(str(c.get("chip"))):
                p = self.labelled(h, "temp", (str(c.get("sensor")),)) or h + "/%s_input" % c.get("sensor")
                if os.path.exists(p):
                    return p
            return None
        for name, labels in CPU_TEMP_HWMON:
            for h in self.hwmons(name):
                p = self.labelled(h, "temp", labels) or h + "/temp1_input"
                if os.path.exists(p):
                    return p
        zones = {rd(z + "/type"): z + "/temp" for z in sorted(glob.glob(self.sys + "/class/thermal/thermal_zone*"))}
        return next((zones[t] for t in CPU_TEMP_ZONES if t in zones), None)

    def _cpu_fan(self):
        f = self.cfg.get("cpu_fan")
        if not isinstance(f, dict) or not f.get("chip") or not f.get("pwm"):
            return None  # no config: no reading (which header is the CPU's depends on the board)
        return next((h + "/" + f["pwm"] for h in self.hwmons(f["chip"]) if os.path.exists(h + "/" + f["pwm"])), None)

    def thread_order(self, ids):
        """The first thread of each core, then their SMT siblings (core order kept); plain order without SMT."""
        if self.th_order is None or sorted(self.th_order) != sorted(ids):
            core, rank = {}, {}
            for i in ids:
                sib = parse_cpulist(rd(self.sys + "/devices/system/cpu/cpu%d/topology/thread_siblings_list" % i))
                sib = sorted(sib) if i in sib else [i]
                core[i], rank[i] = sib[0], sib.index(i)
            self.th_order = sorted(ids, key=lambda i: (rank[i], core[i], i))
        return self.th_order

    def cpu_load(self):
        """Busy % since the last call, from /proc/stat: (whole CPU, [per thread, in thread_order()]). None the first
        time."""
        text = rd(self.proc + "/stat")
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
        order = self.thread_order([int(k[3:]) for k in now if k != "cpu"])
        threads = [busy("cpu%d" % i) for i in order]
        return busy("cpu"), threads if prev is not None else None

    def cpu(self):
        t = self.read("cputemp", self._cpu_temp)
        p = self.read("cpufan", self._cpu_fan)
        load, threads = self.cpu_load()
        out = {"load": load,
               "temp": None if t is None else t // 1000,
               "fan": None if p is None else p * 100 // 255}
        if threads:
            out["th"] = threads
        return out

    # ---- GPU ----
    @staticmethod
    def _has_fan(h):
        return os.path.exists(h + "/pwm1") or os.path.exists(h + "/fan1_input")

    def _gpu_resolve(self):
        """Config override (`[gpu] pci` or `hwmon`), else: an amdgpu with a fan (discrete), NVIDIA (NVML), the amdgpu
        with the most VRAM (an APU), Intel i915/xe. None: no GPU."""
        g = self.cfg.get("gpu") if isinstance(self.cfg.get("gpu"), dict) else {}
        amd = self.hwmons("amdgpu")
        intel = self.hwmons("i915") + self.hwmons("xe")
        vram = lambda h: rd_int(h + "/device/mem_info_vram_total") or 0  # noqa: E731
        if g.get("pci"):
            for kind, hs in (("amd", amd), ("intel", intel)):
                for h in hs:
                    if os.path.realpath(h + "/device").endswith("/" + g["pci"]):
                        return kind, h
            return self._nvml(g["pci"])
        if g.get("hwmon"):
            if g["hwmon"] == "none":
                return None
            if g["hwmon"] == "nvidia":
                return self._nvml()
            hs = sorted(self.hwmons(g["hwmon"]), key=lambda h: (not self._has_fan(h), -vram(h)))
            return ("amd" if g["hwmon"] == "amdgpu" else "intel", hs[0]) if hs else None
        fan = [h for h in amd if self._has_fan(h)]
        if fan:
            return "amd", max(fan, key=vram)
        nv = self._nvml()
        if nv:
            return nv
        if amd:
            return "amd", max(amd, key=vram)
        return ("intel", intel[0]) if intel else None

    def _nvml(self, pci=None):
        lib = nvml_open()
        try:
            return ("nvml", Nvml(lib, pci)) if lib else None
        except (OSError, AttributeError) as e:
            log("gpu", "NVIDIA: %s" % e)
            return None

    def gpu(self):
        src = self.gpu_src
        if src and src[0] in ("amd", "intel") and not os.path.isdir(src[1]):
            src = None  # the hwmon went away (driver reload): find it again
        if src is None and (self.gpu_at is None or time.monotonic() - self.gpu_at >= RESOLVE_EVERY):
            self.gpu_at = time.monotonic()
            src = self._gpu_resolve()
            log("gpu", "GPU: %s" % ("none" if src is None else "NVML" if src[0] == "nvml" else src[0] + " " + src[1]))
        self.gpu_src = src
        if src is None:
            return dict(NO_GPU)
        if src[0] == "nvml":
            return src[1].read()
        return self.amd_gpu(src[1]) if src[0] == "amd" else self.intel_gpu(src[1])

    def amd_gpu(self, h):
        def temp(label, fallback=None):
            p = self.labelled(h, "temp", (label,)) or fallback
            v = rd_int(p) if p else None
            return None if v is None else v // 1000

        def scaled(f, div):
            v = rd_int(h + "/" + f) if f else None
            return None if v is None else v // div
        labelled = os.path.exists(h + "/temp1_label")
        pw = rd_int(h + "/pwm1")
        pm = rd_int(h + "/pwm1_max")
        if not pm or pm <= 0:
            pm = 255
        freq = lambda lab, n: os.path.basename(self.labelled(h, "freq", (lab,)) or "freq%d_input" % n)  # noqa: E731
        vu = rd_int(h + "/device/mem_info_vram_used")
        vt = rd_int(h + "/device/mem_info_vram_total")
        return {"load": rd_int(h + "/device/gpu_busy_percent"),
                "edge": temp("edge", None if labelled else h + "/temp1_input"), "hot": temp("junction"),
                "mem": temp("mem"),
                "fan": None if pw is None else pw * 100 // pm,
                "pw": scaled("power1_average" if os.path.exists(h + "/power1_average") else "power1_input", 1000000),
                "pcap": scaled("power1_cap", 1000000),
                "sclk": scaled(freq("sclk", 1), 1000000), "mclk": scaled(freq("mclk", 2), 1000000),
                "vram": None if vu is None else round(vu / 1073741824, 1),
                "vramt": None if vt is None else round(vt / 1073741824)}

    def intel_gpu(self, h):
        """i915/xe hwmon: temperatures, power (average from the energy counter when there is no power reading),
        the power cap and the GT clock where exposed. No busy % or VRAM in sysfs."""
        def temp(*labels, fallback=None):
            p = self.labelled(h, "temp", labels) or fallback
            v = rd_int(p) if p else None
            return None if v is None else v // 1000
        pw = rd_int(h + "/power1_input")
        if pw is None:
            e, now = rd_int(h + "/energy1_input"), time.monotonic()
            prev, self.energy_prev = self.energy_prev, (now, e) if e is not None else None
            if e is not None and prev and now > prev[0] and e >= prev[1]:
                pw = int((e - prev[1]) / (now - prev[0]))  # µJ/s = µW
        cap = rd_int(h + "/power1_max") or rd_int(h + "/power1_crit")
        clk = next((rd_int(f) for f in glob.glob(h + "/device/drm/card*/gt_act_freq_mhz")
                    + glob.glob(h + "/device/tile0/gt0/freq0/act_freq")), None)
        return dict(NO_GPU, edge=temp("pkg", fallback=h + "/temp1_input"), mem=temp("vram"),
                    pw=None if pw is None else pw // 1000000, pcap=None if not cap else cap // 1000000, sclk=clk)

    def net(self, now):
        iface = None
        try:
            with open(self.proc + "/net/route") as f:
                next(f)
                for ln in f:
                    p = ln.split()
                    if len(p) > 1 and p[1] == "00000000":
                        iface = p[0]
                        break
            counters = {}
            with open(self.proc + "/net/dev") as f:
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
        """/proc/meminfo as htop 3.x's memory and swap meters show it (linux/LinuxMachine.c, linux/Platform.c):
        used = total - free - cached - SReclaimable - buffers; cache = cached + SReclaimable - shared; zswap's
        compressed pages move from used to "compressed", and its original size from swap used. GiB, 1 decimal."""
        mi = {}
        try:
            with open(self.proc + "/meminfo") as f:
                for ln in f:
                    k, _, v = ln.partition(":")
                    if v.strip():
                        mi[k] = int(v.split()[0])  # kB
        except (OSError, ValueError, IndexError):
            pass
        tot = mi.get("MemTotal")
        if self.dimm is None or (int(time.monotonic()) % 60 == 0):
            self.dimm = [h + "/temp1_input" for h in sorted(glob.glob(self.sys + "/class/hwmon/hwmon*"))
                         if rd(h + "/name") in DIMM_HWMON]
        dimm = []
        for p in self.dimm:
            v = rd_int(p)
            dimm.append(None if v is None else v // 1000)
        if not tot:
            return {"used": None, "total": None, "pct": None, "dimm": dimm}
        free, buf, cached = mi.get("MemFree", 0), mi.get("Buffers", 0), mi.get("Cached", 0)
        shr, srecl = mi.get("Shmem", 0), mi.get("SReclaimable", 0)
        diff = free + cached + srecl + buf
        used = tot - diff if tot >= diff else tot - free
        avail = min(mi.get("MemAvailable") or free, tot)
        zcomp, zorig = mi.get("Zswap", 0), mi.get("Zswapped", 0)
        swapt = mi.get("SwapTotal", 0)
        swap = swapt - mi.get("SwapFree", 0) - mi.get("SwapCached", 0)
        if zcomp or zorig:
            used -= zcomp
            swap = max(0, swap - zorig)

        def g(kb):
            return round(kb / 1048576, 1)
        out = {"used": g(used), "total": g(tot), "pct": used * 100 // tot, "buf": g(buf), "shr": g(shr),
               "cache": g(cached + srecl - shr), "avail": g(avail), "swap": g(swap), "swapt": g(swapt)}
        if zcomp:
            out["cmp"] = g(zcomp)
        out["dimm"] = dimm
        return out

    def nvme_temp_path(self, dev):
        for hd in glob.glob(self.sys + "/block/%s/device/hwmon*" % dev):
            if not os.path.exists(hd + "/temp1_input"):
                continue
            for lab in sorted(glob.glob(hd + "/temp*_label")):
                if rd(lab) == "Composite":
                    return lab[:-6] + "_input"
            return hd + "/temp1_input"
        return None

    def sata_temp_path(self, dev):
        # The drivetemp kernel module exposes SATA SMART temperatures as hwmon under the disk's
        # SCSI device. Without the module there is no path and the temperature stays null.
        for t in glob.glob(self.sys + "/block/%s/device/hwmon/hwmon*/temp1_input" % dev):
            return t
        return None

    def sata_temp(self, dev, now, active):
        """SATA temperature in °C via drivetemp. Reading SMART can reset an HDD's spin-down timer,
        so spinning disks are read only while they had I/O within SATA_HDD_ACTIVE seconds (they are
        awake anyway), plus once when first seen; SSDs are read every SATA_TEMP_EVERY seconds."""
        rot = self.disk_rot.get(dev)
        if rot is None:
            rot = self.disk_rot[dev] = rd(self.sys + "/block/%s/queue/rotational" % dev) == "1"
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
            with open(self.proc + "/diskstats") as f:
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
                self.disk_usb[dev] = "/usb" in os.path.realpath(self.sys + "/block/" + dev)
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
# Audio controls (X line, CMD out / CMD mic). With `[audio] outputs` / `mic` in the config, those (matched by a
# substring of the sink/source name); without, every hardware sink and the first hardware input.
AUDIO_HW_SINKS = ("alsa_output.", "bluez_output.", "bluez_sink.")      # PipeWire and PulseAudio names
AUDIO_HW_MICS = ("alsa_input.", "bluez_input.", "bluez_source.")        # virtual sources are never the mic
AUDIO_OUTS_MAX = 8   # outputs in X at most (the panel keeps 8, shows 4 chips or the current one and "+N")
AUDIO_LABEL_MAX = 31 # bytes per label: 8 outputs and the mic stay well inside the 1023-byte line
AUDIO_DEBOUNCE = 0.2           # seconds to coalesce pactl events

# Weather (W line), open-meteo, for `[weather]` in the config (name, lat, lon, tz; --setup finds them). Without it
# there is no W line and the weather tile keeps its placeholder.
WEATHER_EVERY = 900.0   # seconds between fetches
WEATHER_RETRY = 120.0   # after a failed fetch
WEEKDAYS = ("Mon", "Tue", "Wed", "Thu", "Fri", "Sat", "Sun")

ART_SIZE = 96         # cover art is sent as ART_SIZE x ART_SIZE RGB565-LE
ART_CAP = 2 * 1024 * 1024   # max bytes fetched per image
ART_CACHE = 8         # converted images kept in memory
ART_RETRY = 30.0      # seconds before retrying a failed image
# Serial link speed: the firmware switches UART0 to 460800 after boot. It must match the firmware's LINK_BAUD
# (see PROTOCOL.md).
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
    """Default output / mic mute via pactl: one long-lived `pactl subscribe` child
    (read inside the select loop) plus short queries on debounced events."""

    def __init__(self, config=None):
        a = (CONFIG if config is None else config).get("audio")
        a = a if isinstance(a, dict) else {}
        self.outputs = [(o["match"], o.get("label") or o["match"], o.get("icon", "speaker")) for o in
                        a.get("outputs", []) if isinstance(o, dict) and o.get("match")] or None  # None: auto
        m = a.get("mic")
        self.mic_cfg = (m["match"], m.get("label") or m["match"]) if isinstance(m, dict) and m.get("match") else None
        self.no_mic = m is False  # `mic = false`: no mic card state at all
        self.proc = None
        self.fdn = None
        self.buf = b""
        self.next_start = 0.0
        self.backoff = 2.0
        self.dirty_at = None
        self.force = True
        self.last = None
        self.mic = None  # cached (full source name, label) of the mic; cleared on new/remove events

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

    def _devices(self, kind):
        """[{name, description, properties}] of the sinks or sources: `pactl -f json list` (pactl 16+, PipeWire or
        PulseAudio), else the plain `pactl list` text (LC_ALL=C)."""
        try:
            d = json.loads(self._pactl("-f", "json", "list", kind) or "")
            return [x for x in d if isinstance(x, dict) and isinstance(x.get("name"), str)]
        except ValueError:
            pass
        out, cur, props = [], None, None
        for ln in (self._pactl("list", kind) or "").splitlines():
            if re.match(r"^(Sink|Source) #", ln):
                cur, props = {"name": None, "description": "", "properties": {}}, False
                out.append(cur)
            elif cur is not None and ln.startswith("\t") and not ln.startswith("\t\t"):
                k, _, v = ln.strip().partition(": ")
                props = k == "Properties:"
                if k in ("Name", "Description"):
                    cur[k.lower()] = v
            elif cur is not None and props and " = " in ln:
                k, _, v = ln.strip().partition(" = ")
                cur["properties"][k] = v.strip('"')
        return [x for x in out if x["name"]]

    @staticmethod
    def cut(text):
        """A label at most AUDIO_LABEL_MAX bytes, cut on a character boundary."""
        return text.encode()[:AUDIO_LABEL_MAX].decode("utf-8", "ignore")

    @staticmethod
    def icon_for(d):
        """headphones / speaker / hdmi / bluetooth for a hardware sink."""
        name, desc = d["name"].lower(), (d.get("description") or "").lower()
        if name.startswith("bluez"):
            return "bluetooth"
        if "hdmi" in name or "hdmi" in desc or "displayport" in desc:
            return "hdmi"
        props = d.get("properties") or {}
        return "headphones" if props.get("device.form_factor") in ("headphone", "headset") else "speaker"

    def _outputs(self):
        """[(sink name, label, icon)] of the outputs present now, in tap order: the config's (filtered, ordered,
        renamed by it) or every hardware sink (monitors, EasyEffects and other virtual sinks are never hardware)."""
        devs = self._devices("sinks")
        if self.outputs:
            out = [(n, label, icon) for match, label, icon in self.outputs
                   for n in [next((d["name"] for d in devs if match in d["name"]), None)] if n]
        else:
            out = [(d["name"], d.get("description") or d["name"], self.icon_for(d)) for d in devs
                   if d["name"].startswith(AUDIO_HW_SINKS)]
        return [(n, self.cut(label), icon) for n, label, icon in out[:AUDIO_OUTS_MAX]]

    def _mic(self):
        """(full source name, label) of the mic, or None."""
        if self.mic is None and not self.no_mic:
            srcs = [d for d in self._devices("sources") if not d["name"].endswith(".monitor")]
            if self.mic_cfg:
                self.mic = next(((d["name"], self.mic_cfg[1]) for d in srcs if self.mic_cfg[0] in d["name"]), None)
            else:  # wired first: picking a Bluetooth headset's mic would switch it to the headset profile
                d = next((d for prefix in AUDIO_HW_MICS for d in srcs if d["name"].startswith(prefix)), None)
                self.mic = (d["name"], d.get("description") or d["name"]) if d else None
        return self.mic

    def _state(self):
        default = self._pactl("get-default-sink")
        outs = self._outputs()
        out = next((i for i, o in enumerate(outs) if default and o[0] in default), None)
        mic = self._mic()
        muted = self._pactl("get-source-mute", mic[0]) if mic else None
        if mic and muted is None:
            self.mic = None  # stale name: re-resolve on the next query
        x = {"out": out, "outs": [o[1] for o in outs], "icons": [o[2] for o in outs],
             "mic": None if muted is None else int("yes" in muted)}
        label = self.mic_cfg[1] if self.mic_cfg else mic[1] if mic else None
        if label:
            x["micname"] = self.cut(label)
        return x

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
                self._pactl("set-source-mute", mic[0], "toggle")
        elif cmd == "out" or cmd.startswith("out "):  # the next output, or `out <i>`: that one (a chip on the panel)
            avail = [o[0] for o in self._outputs()]
            if not avail:
                return
            cur = self._pactl("get-default-sink")
            pick = cmd[4:].strip()
            if pick.isdigit():
                if int(pick) >= len(avail):
                    return
                target = avail[int(pick)]
            else:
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
GSI_REQUEST_TIMEOUT = 5.0   # s: a client that stalls mid-request is dropped (the listener serves one at a time)
GSI_HEARTBEAT = 10.0        # the cfg's heartbeat: CS2 posts at least this often while running
GSI_GONE = 3 * GSI_HEARTBEAT  # no post for this long during a plant: the game went away
C4_MS = 40000               # mp_c4timer default; no gamemode cfg in the installed CS2 overrides it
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
GAME_ZERO_EARLY = 1.0       # s: phase_countdowns reaches 0 this long before the detonation (measured, spectators)
# Beep sync (optional: numpy + scipy). The C4 beeps on a fixed schedule from the real plant: t(n+1) = t(n) +
# max(0.1 + 0.9 * (40 - t(n)) / 40, 0.15), the first beep at t = 0.667 s. c4audio.py (a child process while a bomb
# ticks) hears them in CS2's own audio stream; fitted to the schedule, they put the detonation within ~10 ms, where
# the plant report alone is off by up to 0.75 s. The constants below were measured from CS2's stream (PROTOCOL.md).
C4AUDIO = os.path.join(os.path.dirname(os.path.abspath(__file__)), "c4audio.py")  # None: beep sync off
BEEP_FIRST = 0.667          # s: the first beep's time in the schedule
BEEP_TO_BOOM = 39.97        # s: first beep to the explosion sound's onset (4 rounds: 39.966-39.980)
AUDIO_LATENCY = 0.04        # s: the explosion sound reaches the capture this long after the "exploded" report
                            # (12 explosions: 0.032-0.048); beep times are moved back by it onto the GSI clock
AUDIO_ERROR = 0.02          # s: how far those two constants may be off, together
BEEP_TOL = 0.035            # s: a beep farther than this from its slot is an outlier
BEEP_NOISE = 0.008          # s: a beep's own timing error (fits: 7-9 ms rms); a fit's rms is taken as at least this
BEEP_MIN = 2                # beeps on consecutive slots of the schedule before a first sync, ...
BEEP_SHARE = 0.6            # ... which places at least this share of the beeps heard (a real C4 beeps in every slot)
BEEP_RMS_MAX = 0.02         # s: a looser fit is no sync
BEEP_AMBIG = 1e-3           # s^2: the best fit must beat every other placement by this cost (about one beep)
BEEP_FIRM = 8               # beeps: from here the sync is only refined, no longer searched
BEEP_SEARCH = 12            # the search places the latest this many beeps (it costs ~beeps^2)
BEEP_PRIOR = (-1.0, 1.05)   # s: the first beep around the plant report (players: -0.7 to +0.75 measured)
BEEP_PRIOR_GAME = 0.2       # s: ... either side of where the game's countdown puts it (spectators)
BEEP_RESEND = 0.005         # s: a re-sync that moves the detonation less than this is not sent to the panel
BOOM_GRACE = 1.0            # s: listen on after "exploded", for the explosion's onset in the journal
BOOM_NEAR = 1.0             # s: a loud onset this close to the prediction is the explosion


def c4_beeps():
    """The C4's beep schedule: each beep's time after the first one (s), up to the explosion."""
    t, out = BEEP_FIRST, []
    while t < BEEP_FIRST + BEEP_TO_BOOM:
        out.append(t - BEEP_FIRST)
        t += max(0.1 + 0.9 * (40 - t) / 40, 0.15)
    return out


C4_BEEPS = c4_beeps()


def beep_slot(r):
    """The schedule slot nearest to r seconds after the first beep."""
    j = bisect.bisect_left(C4_BEEPS, r)
    if j == len(C4_BEEPS) or (j > 0 and r - C4_BEEPS[j - 1] < C4_BEEPS[j] - r):
        j -= 1
    return j


def beep_eval(beeps, fb):
    """The placement "first beep at fb", refined: (cost, fb, rms, [(beep, slot) of the inliers]), or None.
    fb is the median over the inliers (one stray inlier barely moves it); the cost counts each outlier as BEEP_TOL."""
    inl = []
    for _ in range(4):
        inl = [(t, k) for t in beeps for k in (beep_slot(t - fb),) if abs(t - fb - C4_BEEPS[k]) <= BEEP_TOL]
        if not inl:
            return None
        new = statistics.median(t - C4_BEEPS[k] for t, k in inl)
        if abs(new - fb) < 1e-6:
            break
        fb = new
    inl = [(t, k) for t in beeps for k in (beep_slot(t - fb),) if abs(t - fb - C4_BEEPS[k]) <= BEEP_TOL]
    if not inl:
        return None
    cost = sum(min((t - fb - C4_BEEPS[beep_slot(t - fb)]) ** 2, BEEP_TOL ** 2) for t in beeps)
    rms = (sum((t - fb - C4_BEEPS[k]) ** 2 for t, k in inl) / len(inl)) ** 0.5
    return cost, fb, rms, inl


def beep_fits(beeps, lo, hi):
    """Every distinct placement of the beeps on the schedule with the first beep in [lo, hi], best first."""
    out = []
    for b in beeps:
        for n in range(bisect.bisect_left(C4_BEEPS, b - hi), bisect.bisect_right(C4_BEEPS, b - lo)):
            f = beep_eval(beeps, b - C4_BEEPS[n])
            if f and lo <= f[1] <= hi and all(abs(f[1] - g[1]) >= 0.02 for g in out):
                out.append(f)
    return sorted(out, key=lambda f: f[0])


def beep_sync(beeps, lo, hi, cur=None):
    """The sync after a new beep, as beep_eval's tuple, or None. A first sync needs BEEP_MIN beeps that fit within
    BEEP_RMS_MAX, and no other placement within BEEP_AMBIG of its cost. The sync so far (`cur`) stays unless another
    placement beats it by BEEP_AMBIG, so a false detection (an outlier of `cur`) never moves it; from BEEP_FIRM beeps
    on it is only refined."""
    if cur is not None and len(cur[3]) >= BEEP_FIRM:
        f = beep_eval(beeps, cur[1])
        return f if f is not None and abs(f[1] - cur[1]) < BEEP_TOL else cur
    recent = beeps[-BEEP_SEARCH:]
    fits = beep_fits(recent, lo, hi)

    def good(f):
        return len(f[3]) >= BEEP_MIN and f[2] <= BEEP_RMS_MAX

    def first(f):  # a first sync: a run of BEEP_MIN consecutive slots, and most of what was heard
        slots = sorted(k for _, k in f[3])
        run = best_run = 1
        for a, b in zip(slots, slots[1:]):
            run = run + 1 if b == a + 1 else 1
            best_run = max(best_run, run)
        return good(f) and best_run >= BEEP_MIN and len(f[3]) >= BEEP_SHARE * len(recent)

    def full(f):  # a placement found on the latest beeps, held to all of them
        return beep_eval(beeps, f[1]) or f

    if cur is not None:
        mine = min(fits, key=lambda f: abs(f[1] - cur[1]), default=None)
        if mine is None or abs(mine[1] - cur[1]) >= BEEP_TOL:
            mine = beep_eval(recent, cur[1]) or cur
        best = fits[0] if fits else mine
        if best is not mine and first(best) and mine[0] - best[0] >= BEEP_AMBIG:
            return full(best)
        mine = full(mine)
        return mine if good(mine) else cur
    if fits and first(fits[0]) and (len(fits) == 1 or fits[1][0] - fits[0][0] >= BEEP_AMBIG):
        return full(fits[0])
    return None


def slot_ranges(slots):
    """[0, 1, 2, 5, 7, 8] -> "0-2,5,7-8"."""
    out, run = [], []
    for k in sorted(slots):
        if run and k != run[-1] + 1:
            out.append(run)
            run = []
        run.append(k)
    if run:
        out.append(run)
    return ",".join("%d-%d" % (r[0], r[-1]) if len(r) > 1 else "%d" % r[0] for r in out)


class BeepListener:
    """c4audio.py as a child process while a bomb ticks. Its stdout lines go to handle(generation, words) from a reader
    thread; the generation tells a stopped child's last lines from the current one's."""

    def __init__(self, handle):
        self.handle = handle
        self.proc = None
        self.gen = 0
        missing = [m for m in ("numpy", "scipy") if importlib.util.find_spec(m) is None]
        missing += [c for c in ("pactl", "parec") if shutil.which(c) is None]
        self.off = None if C4AUDIO is None else ("%s not installed" % "/".join(missing) if missing else
                                                 None if os.path.exists(C4AUDIO) else "%s missing" % C4AUDIO)

    def start(self):
        self.stop()
        if C4AUDIO is None:
            return
        if self.off:
            log("c4audio", "bomb beep sync off: %s" % self.off)
            return
        self.gen += 1
        try:
            self.proc = proc = subprocess.Popen([sys.executable, C4AUDIO], stdout=subprocess.PIPE,
                                                stdin=subprocess.DEVNULL, text=True)
        except OSError as e:
            log("c4audio", "bomb beep sync off: %s" % e)
            return
        atexit.register(proc.kill)
        threading.Thread(target=self._read, args=(proc, self.gen), name="c4audio", daemon=True).start()

    def _read(self, proc, gen):
        try:
            for line in proc.stdout:
                self.handle(gen, line.split())
        except (OSError, ValueError):
            pass
        finally:
            proc.stdout.close()
            try:
                proc.wait(2)
            except subprocess.TimeoutExpired:
                proc.kill()
                proc.wait()
            atexit.unregister(proc.kill)

    def stop(self):
        if self.proc is not None:
            try:
                self.proc.terminate()
            except OSError:
                pass
            self.proc = None


def bomb_cal_load(path):
    try:
        with open(path) as f:
            offsets = json.load(f).get("offsets", [])
        return [float(o) for o in offsets if abs(float(o)) <= BOMB_CAL_REJECT][-BOMB_CAL_KEEP:]
    except (OSError, ValueError, TypeError, AttributeError):
        return []


# The last finished match per game: the gaming tab shows it while no game runs. Kept across restarts.
LAST_MATCH_FILE = os.path.expanduser("~/.local/state/esp32dash/last_match.json")
# Loss bonus per mode, from the installed CS2's own gamemode_*.cfg: cash_team_loser_bonus and
# cash_team_loser_bonus_consecutive_rounds. The cap, mp_consecutive_loss_max, is in none of them: the engine default 4
# (1400 + 4 * 500 = 3400, as widely documented). Next loss = base + step * min(consecutive_round_losses, CS2_LOSS_MAX),
# taking map.team_*.consecutive_round_losses as the game's own loss counter (a win lowers it; assumed, not verified).
CS2_LOSS = {"competitive": (1400, 500), "scrimcomp2v2": (2000, 300), "casual": (2400, 0)}
CS2_LOSS_MAX = 4
CS2_MODES = {"scrimcomp2v2": "Wingman", "gungameprogressive": "Arms Race", "competitive": "Competitive",
             "casual": "Casual", "deathmatch": "Deathmatch", "skirmish": "Skirmish", "custom": "Custom",
             "cooperative": "Co-op", "training": "Training"}


class Matches:
    """The last finished match of each game ({"cs2": summary, "dota": summary}, as the L line's entries plus "t", the
    end's epoch for the order), in LAST_MATCH_FILE. put() runs in the listener's thread, line() in the session's."""

    def __init__(self, path=None):
        self.path = path or LAST_MATCH_FILE
        self.lock = threading.Lock()
        try:
            with open(self.path) as f:
                last = json.load(f)
            self.last = {g: m for g, m in last.items() if g in ("cs2", "dota") and isinstance(m, dict)}
        except (OSError, ValueError, AttributeError):
            self.last = {}

    def put(self, game, summary):
        with self.lock:
            self.last.pop(game, None)  # the latest put last: the order's tie-break
            self.last[game] = summary
            data = dict(self.last)
        try:
            os.makedirs(os.path.dirname(self.path), exist_ok=True)
            tmp = self.path + ".tmp"
            with open(tmp, "w") as f:
                json.dump(data, f)
            os.replace(tmp, self.path)
        except OSError as e:
            log("matches", "last match not saved: %s" % e)

    def line(self, since=None):
        """L{"m":[...]}: the last matches, newest first (`L{"m":[]}`: none). `since` {game: wall-clock time}: only a
        match that ended after its game's client session began (None there: every match of that game; a game left out:
        none of it)."""
        with self.lock:
            ms = [m for _, m in sorted(enumerate(self.last.values()), key=lambda im: (im[1].get("t", 0), im[0]),
                                       reverse=True)
                  if since is None or (m.get("g") in since and (since[m["g"]] is None or m.get("t", 0) >= since[m["g"]]))]
        return "L" + json.dumps({"m": [{k: v for k, v in m.items() if k != "t"} for m in ms]}, separators=(",", ":"))


def session_start(now, started):
    """A game client's session start (wall clock) when it connects at monotonic `now`; None when it was already posting
    as the daemon started (its first post within a heartbeat): the session began earlier, unknown when."""
    return None if now - started <= GSI_HEARTBEAT + 1 else time.time()


def map_label(name):
    """A CS2 map name for the G line: the last path component (workshop maps), [A-Za-z0-9_.-], at most 31 bytes."""
    return re.sub(r"[^A-Za-z0-9_.-]", "", str(name).split("/")[-1])[:31] if name else ""


class Gsi:
    """Game state integration: a small HTTP server on 127.0.0.1 (its own thread). CS2's posts (provider.appid 730, or
    none) drive the bomb state derived from round.bomb; Dota 2's (appid 570) go to `dota` (dota.py). The serial
    session reads `rfd` (a pipe that becomes readable on news), calls take() for B lines, game_line() for the G line
    and dota.line() for D lines."""

    def __init__(self, port=None, cal_file=None, match_file=None):
        self.port = GSI_PORT if port is None else port
        self.cal_file = cal_file or BOMB_CAL_FILE
        self.lock = threading.Lock()
        self.rfd, self.wfd = os.pipe()
        os.set_blocking(self.rfd, False)
        os.set_blocking(self.wfd, False)
        self.planted_at = None   # best estimate of the real plant time (monotonic); None = no bomb ticking
        self.arrival = None      # when "planted" arrived (for the calibration)
        self.from_game = False   # the game sent the countdown (phase_countdowns): no estimate involved
        self.errors_seen = set()  # kinds of unexpected post() errors already journalled
        self.armed = False       # this match was seen without a bomb, so a "planted" is a fresh plant
        self.said_unseen = False  # "bomb already planted when first seen" is journalled once per such plant
        self.plant_key = None    # (map phase, map round) at the plant: a change means the round is gone
        self.total_ms = C4_MS
        self.last_post = None
        self.alive = False       # posts are coming (journal: "cs2 connected" / "cs2 gone")
        self.bad_token_at = None # last "cs2 bad token" line (at most one a minute)
        self.pc_note = "absent"  # phase_countdowns in the last post, for the journal
        self.pending = []        # events not yet sent: ("planted", None, pc_note) or ("clear", result, pc_note)
        self.offsets = bomb_cal_load(self.cal_file)
        self.listener = BeepListener(self.audio)
        self.beeps = []          # beep times heard during this plant (monotonic, capture clock)
        self.sync = None         # beep_sync()'s fit, while it holds
        self.prior = None        # (lo, hi): where the first beep can be, from the plant report
        self.gsi_det = None      # the detonation as the game state alone puts it (monotonic)
        self.pred = None         # (detonation, "beep prediction" / "GSI estimate"): what a heard explosion is held to
        self.sent_det = None     # the beep-synced detonation the panel was last sent
        self.boom_heard = False
        self.listen_until = None # stop the listener then (it hears the explosion out after "exploded")
        self.cs2_since = None    # when CS2 connected (G: the game connected last is the one shown)
        self.map_name = ""       # CS2's map ("" in the menu), for the G line
        self.matches = Matches(match_file)
        self.dota = dota.Dota(wake=self._wake, event=lambda msg: event(msg), ended=self._ended)
        self.cs2_match = None    # the CS2 match being played, for its summary and the C line: see _cs2_track()
        self.last_wall = None    # wall-clock time of CS2's last post
        self.cs2_rated = dota.Rated("t")  # what was sent to the panel (C lines)
        self.cs2_force = False
        self.started = time.monotonic()  # a client already posting when the daemon started: its session began earlier
        self.cs2_session = None  # wall-clock start of CS2's session (None: before the daemon started)

    def _ended(self, game, summary):
        self.matches.put(game, summary)
        self._wake()  # the L line

    def report_error(self, e):
        """Journals an unexpected exception from post(), once per kind (type and raising line): a bug shows up
        in the journal without a flood."""
        tb = traceback.extract_tb(e.__traceback__)[-1]
        key = (type(e).__name__, tb.filename, tb.lineno)
        if key not in self.errors_seen and len(self.errors_seen) < 50:
            self.errors_seen.add(key)
            event("gsi: error handling a post, answered 400 (each kind is journalled once)\n"
                  + "".join(traceback.format_exception(e)).rstrip())

    def _wake(self):
        try:
            os.write(self.wfd, b"!")
        except BlockingIOError:
            pass  # already signalled

    def start(self):
        import http.server
        gsi = self

        class Handler(http.server.BaseHTTPRequestHandler):
            timeout = GSI_REQUEST_TIMEOUT  # a stalled client is dropped instead of blocking every other post

            def do_POST(self):
                try:
                    p = json.loads(self.rfile.read(int(self.headers.get("Content-Length", 0))))
                except ValueError:  # not JSON, or a bad Content-Length
                    p = None
                except OSError:  # timed out or reset mid-request: no reply
                    self.close_connection = True
                    return
                ok = None
                if p is not None:
                    try:
                        ok = gsi.post(p, time.monotonic())
                    except Exception as e:  # a bug in the state machine: journalled (once per kind), answered 400
                        gsi.report_error(e)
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
            log("gsi", "game state listener (CS2, Dota 2) off: 127.0.0.1:%d %s" % (self.port, e))
            return
        self.port = server.server_address[1]
        threading.Thread(target=server.serve_forever, name="gsi", daemon=True).start()
        log("gsi", "game state listener (CS2, Dota 2) on 127.0.0.1:%d" % self.port)

    # ---- calibration ----
    def correction(self):
        return statistics.median(self.offsets) if self.offsets else 0.0

    def measured(self):
        return self.sync is not None or self.from_game or len(self.offsets) >= BOMB_CAL_MIN

    def margin(self):
        """How early the hints switch (s): the worst error seen around the correction, plus the panel's path."""
        if self.sync is not None:  # the fit's error (3 sigma of its median) and the constants', plus the panel's path
            return 3 * 1.25 * max(self.sync[2], BEEP_NOISE) / len(self.sync[3]) ** 0.5 + AUDIO_ERROR + BOMB_PANEL_PATH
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
        self._wake()

    def _clear(self, result, now):
        took = now - self.arrival
        event("bomb %s %.2f s after the plant arrived" % (result, took))
        if self.sync is not None:
            if result == "exploded":
                event("bomb exploded report %+.3f s vs the beep prediction (%d beeps)"
                      % (now - self.pred[0], len(self.sync[3])))
            self.sync = None
        if result == "exploded" and not self.from_game:
            self._calibrate(now)
        self.planted_at = None
        self.armed = self.said_unseen = False  # until a round without a bomb is seen again
        if result == "exploded":
            self.listen_until = now + BOOM_GRACE  # tick() stops it
        else:
            self.listener.stop()
        self._event("clear", result)

    # ---- beep sync ----
    def _listen(self, now):
        """A plant: start listening for its beeps."""
        self.beeps, self.sync, self.sent_det, self.boom_heard, self.listen_until = [], None, None, False, None
        self.gsi_det = self.planted_at + self.total_ms / 1000
        self.pred = (self.gsi_det, "GSI estimate")
        if self.from_game:
            fb = self.gsi_det + AUDIO_LATENCY - BEEP_TO_BOOM
            self.prior = (fb - BEEP_PRIOR_GAME, fb + BEEP_PRIOR_GAME)
        else:
            self.prior = (now + BEEP_PRIOR[0], now + BEEP_PRIOR[1])
        self.listener.start()

    def audio(self, gen, words):
        """A line from c4audio.py (BeepListener's reader thread)."""
        try:
            kind, t = words[0], float(words[1]) if len(words) > 1 and words[0] in ("beep", "boom") else None
        except (IndexError, ValueError):
            return
        with self.lock:
            if gen != self.listener.gen:
                return
            if kind == "beep" and self.planted_at is not None:
                self._beep(t)
            elif kind == "boom":
                self._boom(t)
            elif kind in ("info", "off"):
                log("c4audio", "c4audio: %s" % " ".join(words[1:]))

    def _beep(self, t):
        self.beeps.append(t)
        self.beeps.sort()
        new = beep_sync(self.beeps, *self.prior, cur=self.sync)
        if new is None:
            return
        self.sync = new
        det = new[1] + BEEP_TO_BOOM - AUDIO_LATENCY
        self.pred = (det, "beep prediction")
        self.planted_at = det - self.total_ms / 1000
        event("bomb beep sync: beeps %s (%d of %d heard), rms %.1f ms: detonation %.3f s after the plant report, "
              "GSI estimate %.3f (audio %+.3f s), hints %.2f s early"
              % (slot_ranges(k for _, k in new[3]), len(new[3]), len(self.beeps), new[2] * 1000,
                 det - self.arrival, self.gsi_det - self.arrival, det - self.gsi_det, self.margin()))
        if self.sent_det is None or abs(det - self.sent_det) >= BEEP_RESEND:
            self.sent_det = det
            self._event("planted")

    def _boom(self, t):
        """A loud onset at t: the explosion, if it is near the prediction (journal only)."""
        heard = t - AUDIO_LATENCY  # on the GSI clock, like the prediction
        if self.boom_heard or self.pred is None or abs(heard - self.pred[0]) > BOOM_NEAR:
            return
        self.boom_heard = True
        event("bomb explosion heard %+.3f s vs the %s (%.3f s after the plant report)"
              % (heard - self.pred[0], self.pred[1], heard - self.arrival))

    def post(self, p, now):
        """One state post from the game. Returns False if it is not ours (wrong or no token)."""
        if isinstance(p, dict) and isinstance(p.get("provider"), dict) and p["provider"].get("appid") == dota.DOTA_APPID:
            return self.dota.post(p, now)  # Dota 2; anything else is CS2's
        if not isinstance(p, dict) or not isinstance(p.get("auth"), dict) or p["auth"].get("token") != GSI_TOKEN:
            with self.lock:
                if self.bad_token_at is None or now - self.bad_token_at >= 60:
                    self.bad_token_at = now
                    event("cs2 bad token")
            return False
        with self.lock:
            mp = p.get("map") if isinstance(p.get("map"), dict) else None  # absent outside a match
            if self.alive and now - self.last_post > GSI_GONE:
                self._cs2_finish("left", self.last_post)
                self.cs2_match = None
                self.alive = False
                event("cs2 gone")  # the heartbeat stopped, and no tick noticed it yet
            if not self.alive:
                self.alive, self.cs2_since = True, now
                self.cs2_session = session_start(now, self.started)
                event("cs2 connected (map %s)" % ((mp.get("name") or "?") if mp else "none: menu"))
                self._wake()  # the G line
            if map_label(mp.get("name") if mp else "") != self.map_name:
                self.map_name = map_label(mp.get("name") if mp else "")
                self._wake()
            self.last_post, self.last_wall = now, time.time()
            self._cs2_track(p, mp, now)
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
                    self.armed = self.said_unseen = False
                elif bomb is None:
                    self.armed = True  # a round without a bomb (yet): the next "planted" is a fresh plant
                    self.said_unseen = False
                elif bomb == "planted" and (self.armed or game_left is not None):
                    self.total_ms = C4_MS
                    self.arrival, self.plant_key, self.from_game = now, key, game_left is not None
                    if self.from_game:  # its 0 comes GAME_ZERO_EARLY before the detonation
                        self.planted_at = now - (self.total_ms / 1000 - game_left) + GAME_ZERO_EARLY
                    else:
                        self.planted_at = now - self.correction()
                    self.sync = None
                    event("bomb planted (%s, C4 %d s, %s, hints %.2f s early)" % (
                        mp.get("mode"), self.total_ms // 1000,
                        "countdown from the game" if self.from_game else "plant time from its arrival",
                        self.margin()))
                    self._event("planted")
                    self._listen(now)
                elif bomb == "planted" and not self.said_unseen:
                    event("bomb already planted when first seen: no timer (its plant time is unknown)")
                    self.said_unseen = True
                return True
            if game_left is not None:  # the game's own countdown: re-sync on every update, unless the beeps hold it
                at = now - (self.total_ms / 1000 - game_left) + GAME_ZERO_EARLY
                self.gsi_det = at + self.total_ms / 1000
                if self.sync is None:
                    self.pred = (self.gsi_det, "GSI estimate")
                    if not self.from_game or abs(at - self.planted_at) > 0.02:
                        self.planted_at = at
                        self._event("planted")
                self.from_game = True
            if bomb in ("defused", "exploded"):
                self._clear(bomb, now)
            elif mp is None:
                self._clear("gone", now)  # back in the menu
            elif bomb != "planted" or rnd.get("phase") in ("over", "freezetime") or key != self.plant_key:
                self._clear("over", now)  # round ended (e.g. all CTs dead), restart, warmup, map change
        return True

    def tick(self, now):
        with self.lock:
            if self.listen_until is not None and now >= self.listen_until:
                self.listen_until = None
                self.listener.stop()
            if self.alive and now - self.last_post > GSI_GONE:
                self._cs2_finish("left", self.last_post)
                self.cs2_match = None
                self.alive = False
                event("cs2 gone")
                self._wake()  # the G line
            if self.planted_at is not None and now - max(self.last_post, self.arrival) > GSI_GONE:
                self.pc_note = "n/a"  # no post behind this one
                self._clear("gone", now)
        self.dota.tick(now)

    # ---- the last CS2 match ----
    def _cs2_track(self, p, mp, now):
        """Keeps the CS2 match being played up to date (map.phase, the teams' scores, and the local player's team and
        match_stats: only when the player block is the local player, provider.steamid, not one being spectated), and
        sums it up at map.phase "gameover", or as "left" when CS2 goes to its menu, another map, or away."""
        c = self.cs2_match
        name = (mp or {}).get("name")
        phase = (mp or {}).get("phase")
        if c is not None and (mp is None or name != c["map"] or (c["done"] and phase in ("warmup", "live"))):
            self._cs2_finish("left", now)
            self.cs2_match = c = None
        if mp is None or phase not in ("warmup", "live", "intermission", "gameover"):
            return
        if c is None:
            if phase == "gameover":
                return  # joined after the end
            self.cs2_match = c = {"map": name, "mode": mp.get("mode"), "start": None, "done": False,
                                  "kills": 0, "hs": 0, "rk": 0, "rhs": 0}
        c["phase"] = phase
        if phase in ("live", "intermission") and c["start"] is None:
            c["start"] = now
        for side, key in ((0, "team_ct"), (1, "team_t")):
            tm = mp.get(key) if isinstance(mp.get(key), dict) else {}
            for field, name_ in (("consecutive_round_losses", "loss"), ("matches_won_this_series", "won")):
                if isinstance(tm.get(field), int):
                    c.setdefault(name_, [None, None])[side] = tm[field]
        if isinstance(mp.get("num_matches_to_win_series"), int):
            c["series"] = mp["num_matches_to_win_series"]
        sc = [(mp.get(t) or {}).get("score") if isinstance(mp.get(t), dict) else None for t in ("team_ct", "team_t")]
        if all(isinstance(v, int) for v in sc):
            c["sc"] = sc
        me = (p.get("provider") or {}).get("steamid") if isinstance(p.get("provider"), dict) else None
        pl = p.get("player")
        if isinstance(pl, dict) and me and pl.get("steamid") == me:
            if pl.get("team") in ("CT", "T"):
                c["team"] = pl["team"]
            ms = pl.get("match_stats")
            if isinstance(ms, dict):
                v = [ms.get(k) for k in ("kills", "deaths", "assists")]
                if all(isinstance(x, int) for x in v):
                    c["k"] = v
                if isinstance(ms.get("mvps"), int):
                    c["mvp"] = ms["mvps"]
                if isinstance(ms.get("score"), int):
                    c["pts"] = ms["score"]
            st = pl.get("state")
            if isinstance(st, dict):  # what CS2 really sends us (once a match, then each kill/headshot change)
                if not c.get("statelog"):
                    c["statelog"] = True
                    event("cs2 own player_state: %s" % json.dumps(st, sort_keys=True))
                    event("cs2 own match_stats: %s; player keys %s; payload keys %s" % (
                        json.dumps(pl.get("match_stats"), sort_keys=True), sorted(pl), sorted(p)))
                sig = (st.get("round_kills"), st.get("round_killhs"))
                if sig != c.get("statesig"):
                    if c.get("statesig") is not None:
                        event("cs2 own round_kills=%s round_killhs=%s" % sig)
                    c["statesig"] = sig
            if isinstance(st, dict) and isinstance(st.get("round_kills"), int):
                # headshot %: this round's kills only grow; a lower count is the next round (or after a death,
                # watching a mate, the own block back with the new round's count)
                rk, rhs = st["round_kills"], st.get("round_killhs") if isinstance(st.get("round_killhs"), int) else 0
                if rk < c["rk"]:
                    c["rk"] = c["rhs"] = 0
                c["kills"] += rk - c["rk"]
                c["hs"] += max(0, rhs - c["rhs"])
                c["rk"], c["rhs"] = rk, max(rhs, c["rhs"])
        if phase == "gameover":
            self._cs2_finish(None, now)

    def _cs2_finish(self, how, now):
        """The match being played as finished (once), if it got to "live": how = "left", or None for its result."""
        c = self.cs2_match
        if c is None or c["done"] or c["start"] is None:
            return
        c["done"] = True
        summary = {"g": "cs2", "n": c["map"] or "?", "mo": CS2_MODES.get(c["mode"], str(c["mode"] or "").capitalize())}
        sc = c.get("sc")
        if sc and c.get("team"):
            mine, theirs = (sc[0], sc[1]) if c["team"] == "CT" else (sc[1], sc[0])
            summary["sc"] = [mine, theirs]
            result = "win" if mine > theirs else "loss" if mine < theirs else "draw"
        else:
            summary["sc"], result = sc, None  # CT first, the player's side unknown
        result = how or result
        if result:
            summary["r"] = result
        summary.update({k: c[k] for k in ("k", "mvp", "pts") if k in c})
        if c["kills"]:
            summary["hs"] = round(100 * c["hs"] / c["kills"])
        at = self.last_wall if how == "left" and self.last_wall is not None else time.time()
        summary["d"] = int(max(0, now - c["start"]))
        summary["at"] = time.strftime("%d.%m.%Y %H:%M", time.localtime(at))
        summary["t"] = at
        if summary["sc"] is None:
            del summary["sc"]
        event("last match: cs2 on %s, %s, %s" % (summary["n"], result or "result unknown", dota.mmss(summary["d"])))
        self.matches.put("cs2", summary)
        self._wake()  # the L line

    def cs2_snapshot(self, now):
        """The C line's fields: the CS2 match being played ({} in the menu and after its gameover)."""
        c = self.cs2_match
        if c is None or c["done"]:
            return {}
        d = {"map": c["map"] or "?", "mo": CS2_MODES.get(c["mode"], str(c["mode"] or "").capitalize()), "ph": c["phase"]}
        if c.get("sc"):
            d["sc"] = c["sc"]
        if c.get("team"):
            d["side"] = c["team"]
        rule = CS2_LOSS.get(c["mode"])
        loss = c.get("loss")
        if rule and loss and None not in loss:
            d["lb"] = [rule[0] + rule[1] * min(n, CS2_LOSS_MAX) for n in loss]
        d.update({k: c[k] for k in ("k", "mvp", "pts") if k in c})
        if c["kills"]:
            d["hs"] = round(100 * c["hs"] / c["kills"])
        if c.get("series") and c.get("won") and None not in c["won"]:
            d["ser"] = c["won"] + [c["series"]]
        if c["start"] is not None:
            d["t"] = int(now - c["start"])
        return d

    def cs2_line(self, now):
        """The C line to send now, or None (dota.Rated: on change, the running match clock aside)."""
        with self.lock:
            text = self.cs2_rated.take(self.cs2_snapshot(now), now, self.cs2_force)
            self.cs2_force = False
            return None if text is None else "C" + text

    def cs2_deadline(self):
        with self.lock:
            return self.cs2_rated.deadline()

    def cs2_resync(self):
        with self.lock:
            self.cs2_force = True

    def matches_line(self):
        """The L line: each running client's last match from its current session (a client already running when the
        daemon started keeps the persisted one: its session began before)."""
        since = {}
        with self.lock:
            if self.alive:
                since["cs2"] = self.cs2_session
        if self.dota.presence() is not None:
            since["dota"] = self.dota.session
        return self.matches.line(since)

    def game_line(self):
        """G <game> [map]: the game the gaming tab shows. Of CS2 and Dota 2, the one that connected last (both running
        at once is unusual); `G none` while neither posts."""
        with self.lock:
            cs2 = self.cs2_since if self.alive else None
            name = self.map_name
        since = self.dota.presence()
        if cs2 is None and since is None:
            return "G none"
        if since is not None and (cs2 is None or since > cs2):
            return "G dota"
        return "G cs2" + (" " + name if name else "")

    def planted_line(self, now):
        """B planted <ms since the plant> <C4 ms> <hint margin ms> <1 = the error is measured>
        A negative calibration puts the plant a little in the future; the panel rejects a negative <ms>
        (ERR bomb, no timer), so that time goes into the fuse instead: same time left, ms never below 0."""
        ms, total = round((now - self.planted_at) * 1000), self.total_ms
        if ms < 0:
            ms, total = 0, total - ms
        return "B planted %d %d %d %d" % (ms, total, round(self.margin() * 1000), self.measured())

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


def weather_place(config=None):
    """The config's [weather] {name, lat, lon, tz}, or None."""
    w = (CONFIG if config is None else config).get("weather")
    ok = isinstance(w, dict) and all(isinstance(w.get(k), (int, float)) for k in ("lat", "lon"))
    return w if ok else None


class Weather:
    """open-meteo forecast fetched in a worker thread; `line` is the latest good W line."""

    def __init__(self, config=None):
        self.line = None
        self.ver = 0
        self.thread = None
        self.place = weather_place(config)

    def start(self):
        if self.place is None:
            log("weather", "weather off: no [weather] in the config (esp32dash.py --setup)")
            return
        if self.thread is None:
            self.thread = threading.Thread(target=self._run, daemon=True)
            self.thread.start()

    def _run(self):
        while True:
            try:
                self.line = build_weather(fetch_weather(self.place))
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


def fetch_weather(place):
    q = urllib.parse.urlencode({
        "latitude": place["lat"], "longitude": place["lon"], "timezone": place.get("tz") or "auto", "forecast_days": 5,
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


# Connection health: NET_TARGET probed from a worker thread, shown on the panel's top bar (`N` lines).
NET_TARGET = "1.1.1.1"   # the default target; `ping_target` in the config overrides it
NET_EVERY = 1.0          # s between ICMP echoes
NET_TCP_EVERY = 2.0      # s between TCP connects to NET_TCP_PORT, the fallback when unprivileged ICMP is not allowed
NET_TCP_PORT = 443
NET_TIMEOUT = 1.0        # s: a probe not answered by then is lost
NET_WINDOW = 30          # probes: the median RTT and the loss % are over these
NET_OFFLINE = 5          # the last this many probes all lost: offline
NET_RTT_STEP = 2         # ms: the median moving less than this sends no N line
NET_LOG_EVERY = 60.0     # s: "offline" is journalled at most this often ("online" follows it at once)
PING_RANGE = "/proc/sys/net/ipv4/ping_group_range"


def icmp_allowed(path=PING_RANGE):
    """Does net.ipv4.ping_group_range cover one of this process's groups (unprivileged ICMP echo sockets)?"""
    try:
        lo, hi = (int(v) for v in rd(path).split())
    except (AttributeError, ValueError):
        return False
    return any(lo <= g <= hi for g in set(os.getgroups()) | {os.getgid()})


class NetHealth:
    """An unprivileged ICMP echo to the target (NET_TARGET unless the config's `ping_target` says otherwise) every
    NET_EVERY, or a timed TCP connect to NET_TCP_PORT every NET_TCP_EVERY when ICMP is not allowed; the median RTT
    and loss % over the last NET_WINDOW probes. `pending()` has an N line whenever they change meaningfully
    (PROTOCOL.md). One thread, no subprocess."""

    def __init__(self, sock=socket.socket, clock=time.monotonic, ping_range=PING_RANGE, target=None):
        self.sock, self.clock = sock, clock
        self.target = target or NET_TARGET
        self.icmp = icmp_allowed(ping_range)
        self.echo_sock, self.seq = None, 0
        self.window = collections.deque(maxlen=NET_WINDOW)  # RTT in ms, None = lost
        self.state = None  # last sent: "off" or (median ms, loss %)
        self.out = (None, 0)  # (N line, version), replaced as a whole: the session thread reads it
        self.journalled, self.off_at = True, None  # online as the journal last said it; its last "offline"

    def start(self):
        threading.Thread(target=self._run, name="net", daemon=True).start()

    def _run(self):
        while True:
            t0 = self.clock()
            try:
                self.record(self.probe())
            except Exception as e:  # a bug, not the network: keep probing
                log("net", "net probe failed: %r" % e)
            time.sleep(max(0.0, t0 + (NET_EVERY if self.icmp else NET_TCP_EVERY) - self.clock()))

    def probe(self):
        """One probe: its RTT in ms, None if lost."""
        if self.icmp and self.echo_sock is None:
            try:
                self.echo_sock = self.sock(socket.AF_INET, socket.SOCK_DGRAM, socket.IPPROTO_ICMP)
            except OSError:
                self.icmp = False  # refused after all: TCP from now on
        try:
            return self._echo() if self.icmp else self._connect()
        except OSError:  # unreachable, no route, a timeout...
            return None

    def _echo(self):
        s = self.echo_sock
        self.seq = (self.seq + 1) & 0xffff
        t0 = self.clock()
        # Echo request; the kernel sets the identifier and the checksum on a ping socket.
        s.sendto(struct.pack("!BBHHH", 8, 0, 0, 0, self.seq) + b"esp32dash", (self.target, 0))
        while True:  # a late reply to an earlier probe is skipped
            left = t0 + NET_TIMEOUT - self.clock()
            if left <= 0:
                return None
            s.settimeout(left)
            r = s.recv(256)  # the ICMP message, without the IP header
            if len(r) >= 8 and r[0] == 0 and struct.unpack("!H", r[6:8])[0] == self.seq:
                return (self.clock() - t0) * 1000

    def _connect(self):
        s = self.sock(socket.AF_INET, socket.SOCK_STREAM)
        try:
            s.settimeout(NET_TIMEOUT)
            t0 = self.clock()
            try:
                s.connect((self.target, NET_TCP_PORT))
            except ConnectionRefusedError:
                pass  # a reset is an answer too
            return (self.clock() - t0) * 1000
        finally:
            s.close()

    def record(self, rtt):
        """Adds one probe's result; a meaningful change makes a new N line. Journals going offline (at most every
        NET_LOG_EVERY: a flapping link stays "online" in the journal until it has been offline that long) and back."""
        self.window.append(rtt if rtt is not None and rtt < NET_TIMEOUT * 1000 else None)
        last = list(self.window)[-NET_OFFLINE:]
        ok = [r for r in self.window if r is not None]
        if len(last) == NET_OFFLINE and all(r is None for r in last):
            state = "off"
        elif ok:
            n = len(self.window)
            state = (min(999, round(statistics.median(ok))), round(100 * (n - len(ok)) / n))
        else:
            return  # fewer than NET_OFFLINE probes, all lost: nothing known yet
        old = self.state
        if (old is None or (state == "off") != (old == "off")
                or state != "off" and (abs(state[0] - old[0]) >= NET_RTT_STEP or state[1] != old[1])):
            self.state = state
            self.out = ("N off" if state == "off" else "N %d %d" % state, self.out[1] + 1)
        online, now = state != "off", self.clock()
        if online != self.journalled and (online or self.off_at is None or now - self.off_at >= NET_LOG_EVERY):
            self.journalled = online
            if not online:
                self.off_at = now
            how = "ICMP" if self.icmp else "TCP :%d" % NET_TCP_PORT
            event("net: %s online, %d ms, %d%% loss (%s)" % ((self.target,) + state + (how,)) if online else
                  "net: %s offline, the last %d probes lost (%s)" % (self.target, NET_OFFLINE, how))

    def pending(self, sent_ver):
        """(line, ver) if there is an N line newer than sent_ver, else None."""
        line, ver = self.out
        return (line, ver) if line and ver != sent_ver else None


def ping_target():
    """The config's `ping_target` (a host name or IPv4 address), or None for the default."""
    t = CONFIG.get("ping_target")
    return t.strip() if isinstance(t, str) and t.strip() else None


def t_line():
    now = time.time()
    return "T%d" % int(now + time.localtime(now).tm_gmtoff)


def t_due(now, last_t, last_off, off=None):
    """Is a new T line due? Hourly, or when the local UTC offset (which T bakes in) has changed since the last one."""
    if off is None:
        off = time.localtime().tm_gmtoff
    return now - last_t >= TIME_RESYNC or off != last_off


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
    ser.dtr and ser.rts one at a time; with both left at True that changes nothing. (Setting both to False
    would clear DTR first and leave RTS asserted alone, which pulls EN low through T1, so every open
    would reset the board.) Closing drops both together (HUPCL): no reset either."""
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
    boots its app. Only for a board that stayed silent: a panel that says READY only at boot would otherwise never be found."""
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
    audio, weather, net = Audio(), Weather(), NetHealth(target=ping_target())
    weather.start()
    net.start()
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
                    session(sensors, ser, path, banner, rest, media, audio, weather, gsi, net)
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


def session(sensors, ser, path, banner, buf, media, audio, weather, gsi, net):
    """Feeds a dash panel that has just said `banner` (READY dash ...) until the link fails."""
    sensors.cpu_prev = None
    sensors.disk_prev = {}
    sensors.t_prev = None
    sensors.net_prev = None
    sensors.snapshot()  # baseline so the first S has real deltas
    fd = ser.fileno()
    lines = [banner.encode()]  # handled like any later READY: T now, then everything resent
    errs = {}  # panel ERR kind -> [last journalled, how many since]
    next_s = time.monotonic()
    sent_g = sent_l = None  # the last G and L lines written (None: resend)
    last_t, last_off, wver, nver = 0.0, None, 0, 0  # T: when and at which UTC offset; W and N versions sent
    while True:
        now = time.monotonic()
        # Drain input without blocking.
        afd = audio.fd(now)
        wake = next_s
        if audio.deadline():
            wake = min(wake, audio.deadline())
        for due in (gsi.dota.deadline(), gsi.cs2_deadline()):  # a D or C line held back by its rate limit
            if due:
                wake = min(wake, due)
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
                    # Every READY (after a reboot, or the panel repeating it after 3 s without host lines)
                    # gets T and a full resend.
                    ln = ln[m.start():]
                    log("panel", "panel READY: " + ln.strip().decode("ascii", "replace"))
                    ser.write(("PWR on\n" + t_line() + "\n").encode())  # the PC is on: wakes a dark panel
                    last_t, last_off = time.monotonic(), time.localtime().tm_gmtoff
                    next_s = last_t + 1
                    media.resync()
                    audio.force = True
                    wver = nver = 0
                    b = gsi.resync(time.monotonic())  # a bomb already ticking: the panel joins mid-countdown
                    if b:
                        ser.write((b + "\n").encode())
                    sent_g = sent_l = None  # the G and L lines, and a D or C line for the game (below)
                    gsi.dota.resync()
                    gsi.cs2_resync()
                elif ln.startswith(b"HEAP "):  # the panel's memory every 5 min: into the journal
                    event("panel " + ln.strip().decode("ascii", "replace"))
                elif ln.startswith(b"ERR"):  # a line the panel rejected: journalled, each kind at most every ERR_EVERY
                    text = ln.strip().decode("ascii", "replace")
                    kind = (text.split() + [""])[1]
                    t, e = time.monotonic(), errs.setdefault(kind, [None, 0])
                    if e[0] is None or t - e[0] >= ERR_EVERY:
                        event("panel %s%s" % (text, " (+%d more since)" % e[1] if e[1] else ""))
                        e[:] = [t, 0]
                    else:
                        e[1] += 1
                elif ln.startswith(b"CMD "):
                    cmd = ln[4:].strip().decode("ascii", "replace")
                    if cmd in CMDS:
                        media.media.command(cmd)
                        media.force = True
                        next_s = time.monotonic()  # send M (and S) now
                    elif cmd in ("out", "mic") or re.fullmatch(r"out \d+", cmd):
                        audio.command(cmd)  # sets audio.force: X goes out below
                    elif cmd == "art":
                        media.resync()
                        next_s = time.monotonic()
                    elif cmd == "rosh":  # the gaming tab's Roshan tap
                        gsi.dota.command(cmd, time.monotonic())
            lines = []
        now = time.monotonic()
        gsi.tick(now)
        g = gsi.game_line()
        if g != sent_g:
            ser.write((g + "\n").encode())
            if g == "G dota":
                gsi.dota.resync()  # Dota just became the game shown: its state now
            elif g.startswith("G cs2"):
                gsi.cs2_resync()
            sent_g = g
        d = gsi.dota.line(now) if g == "G dota" else gsi.cs2_line(now) if g.startswith("G cs2") else None
        if d:
            ser.write((d + "\n").encode())
        lm = gsi.matches_line()  # the last match of the running client's session
        if lm != sent_l:
            ser.write((lm + "\n").encode())
            sent_l = lm
        x = audio.poll(now)
        if x:
            ser.write((x + "\n").encode())
        w = weather.pending(wver)
        if w:
            ser.write((w[0] + "\n").encode())
            wver = w[1]
        n = net.pending(nver)
        if n:
            ser.write((n[0] + "\n").encode())
            nver = n[1]
        if now >= next_s:
            if t_due(now, last_t, last_off):
                ser.write((t_line() + "\n").encode())
                last_t, last_off = now, time.localtime().tm_gmtoff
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


# ---- one-time interactive setup: `esp32dash.py --setup` ----
# Picks the hardware from what is detected (stdlib only, plain prompts) and writes CONFIG_PATH. Never opens a serial
# port or touches the service. Every step: Enter keeps the current choice, 0 = auto.
NON_CPU_CHIPS = ("nvme", "drivetemp", "amdgpu", "i915", "xe", "spd5118", "jc42", "ee1004")
GEOCODE_URL = "https://geocoding-api.open-meteo.com/v1/search"


def geocode(name):
    """open-meteo's geocoding (no key): [{name, admin1, country, latitude, longitude, timezone}]."""
    q = urllib.parse.urlencode({"name": name, "count": 8, "language": "en", "format": "json"})
    with urllib.request.urlopen(GEOCODE_URL + "?" + q, timeout=10) as r:
        return json.load(r).get("results") or []


def to_toml(cfg):
    """The config as TOML (tomllib reads it back as the same dict): plain values and inline tables at the top,
    then one [table] per other dict."""
    def val(v):
        if isinstance(v, bool):
            return "true" if v else "false"
        if isinstance(v, (int, float)):
            return repr(v)
        if isinstance(v, str):
            return json.dumps(v, ensure_ascii=False)
        if isinstance(v, dict):
            return "{ " + ", ".join("%s = %s" % (k, val(x)) for k, x in v.items()) + " }"
        if isinstance(v, list):
            return "[\n" + "".join("  %s,\n" % val(x) for x in v) + "]"
        raise TypeError(v)
    inline = ("cpu_temp", "cpu_fan")
    out = ["# esp32dash config, written by `esp32dash.py --setup`. Every key is optional: what is missing is",
           "# auto-detected. See host/config.example.toml."]
    out += ["%s = %s" % (k, val(v)) for k, v in cfg.items() if not isinstance(v, dict) or k in inline]
    for k, v in cfg.items():
        if isinstance(v, dict) and k not in inline:
            out += ["", "[%s]" % k] + ["%s = %s" % (kk, val(vv)) for kk, vv in v.items()]
    return "\n".join(out) + "\n"


def setup(inp=input, out=print, sys_root="/sys", proc_root="/proc", path=None, find_city=geocode, sleep=time.sleep,
          audio=None):
    path = path or CONFIG_PATH
    cfg = load_config(path)
    s = Sensors(sys_root, proc_root, config={})
    audio = audio or Audio(config={})

    def choose(title, items, current, letters=None):
        """items: [(text, value)]; letters: {letter: what it does}. Returns a value, "keep", "auto" or a letter."""
        letters = letters or {}
        out("\n%s (now: %s)" % (title, current))
        for i, (text, _) in enumerate(items, 1):
            out("  %d. %s" % (i, text))
        out("  0. auto" + "".join(", %s = %s" % kv for kv in letters.items()))
        while True:
            a = inp("> ").strip().lower()
            if a == "":
                return "keep"
            if a == "0":
                return "auto"
            if a in letters:
                return a
            if a.isdigit() and 1 <= int(a) <= len(items):
                return items[int(a) - 1][1]
            out("  ? a number from the list, 0, or Enter")

    def apply(key, pick, table=None):
        d = cfg if table is None else cfg.setdefault(table, {})
        if pick == "auto":
            d.pop(key, None)
        elif pick != "keep":
            d[key] = pick
        if table is not None and not cfg[table]:
            del cfg[table]

    def now(key, table=None):
        d = cfg.get(table, {}) if table else cfg
        return json.dumps(d[key], ensure_ascii=False) if key in d else "auto"

    out("esp32dash setup: pick this PC's hardware. Enter keeps the current choice, 0 = auto-detect.")
    # 1. CPU temperature
    items = []
    for h in sorted(glob.glob(s.sys + "/class/hwmon/hwmon*")):
        chip = rd(h + "/name")
        if chip in NON_CPU_CHIPS:
            continue
        for f in sorted(glob.glob(h + "/temp*_input")):
            v, n = rd_int(f), os.path.basename(f)[:-6]
            label = rd(h + "/%s_label" % n) or n
            if v is not None:
                items.append(("%s %s: %d °C" % (chip, label, v // 1000), {"chip": chip, "sensor": label}))
    for z in sorted(glob.glob(s.sys + "/class/thermal/thermal_zone*")):
        v = rd_int(z + "/temp")
        if v is not None:
            items.append(("thermal zone %s: %d °C" % (rd(z + "/type"), v // 1000), {"zone": rd(z + "/type")}))
    apply("cpu_temp", choose("1. CPU temperature", items, now("cpu_temp")))

    # 2. CPU fan: every PWM channel, with its fan's RPM; `w` watches them for 10 s
    chans = []
    for h in sorted(glob.glob(s.sys + "/class/hwmon/hwmon*")):
        for f in sorted(glob.glob(h + "/pwm[0-9]*")):
            if re.fullmatch(r"pwm\d+", os.path.basename(f)):
                chans.append((h, rd(h + "/name"), os.path.basename(f)))

    def chan_text(h, chip, pwm):
        v, rpm = rd_int(h + "/" + pwm), rd_int(h + "/fan%s_input" % pwm[3:])
        return "%s %s: %s%s" % (chip, pwm, "--" if v is None else "%d %%" % (v * 100 // 255),
                                "" if rpm is None else ", fan%s %d RPM" % (pwm[3:], rpm))
    while True:
        pick = choose("2. CPU fan: which PWM channel drives the CPU cooler (load the CPU and press w to watch)",
                      [(chan_text(*c), {"chip": c[1], "pwm": c[2]}) for c in chans], now("cpu_fan"),
                      {"w": "watch for 10 s"} if chans else None)
        if pick != "w":
            break
        for _ in range(10):
            out("  " + " | ".join(chan_text(*c) for c in chans))
            sleep(1)
    apply("cpu_fan", pick)

    # 3. GPU
    items = []
    for h in s.hwmons("amdgpu"):
        vt = rd_int(h + "/device/mem_info_vram_total") or 0
        pci = os.path.basename(os.path.realpath(h + "/device"))
        items.append(("AMD %s, %d GiB VRAM%s" % (pci, round(vt / 1073741824), ", fan" if s._has_fan(h) else ""),
                      {"pci": pci}))
    nv = s._nvml()
    if nv:
        items.append(("NVIDIA (NVML)", {"hwmon": "nvidia"}))
    for h in s.hwmons("i915") + s.hwmons("xe"):
        items.append(("Intel %s %s" % (rd(h + "/name"), os.path.basename(os.path.realpath(h + "/device"))),
                      {"pci": os.path.basename(os.path.realpath(h + "/device"))}))
    items.append(("none (the GPU card shows --)", {"hwmon": "none"}))
    apply("gpu", choose("3. GPU", items, now("gpu")))

    # 4. Audio outputs, in tap order, with labels and icons
    sinks = [d for d in audio._devices("sinks") if d["name"].startswith(AUDIO_HW_SINKS)]
    cur = cfg.get("audio", {}).get("outputs")
    out("\n4. Audio outputs (now: %s)" % (", ".join(o.get("label", o.get("match", "?")) for o in cur) if cur else "auto"))
    for i, d in enumerate(sinks, 1):
        out("  %d. %s  [%s]" % (i, d.get("description") or d["name"], d["name"]))
    out("  numbers in tap order (e.g. 2 1), 0 = auto: every hardware output")
    while True:
        a = inp("> ").strip()
        nums = a.replace(",", " ").split()
        if a in ("", "0") or (nums and all(n.isdigit() and 1 <= int(n) <= len(sinks) for n in nums)):
            break
        out("  ? numbers from the list, 0, or Enter")
    if a == "0":
        apply("outputs", "auto", "audio")
    elif a:
        outs = []
        for n in nums:
            d = sinks[int(n) - 1]
            label = Audio.cut(inp("  label for %s [%s]: " % (d["name"], Audio.cut(d.get("description") or d["name"])))
                              .strip() or d.get("description") or d["name"])
            icon = Audio.icon_for(d)
            a2 = inp("  icon h(eadphones) / s(peaker) / m(onitor) / b(luetooth) [%s]: " % icon).strip().lower()
            icon = {"h": "headphones", "s": "speaker", "m": "hdmi", "b": "bluetooth"}.get(a2[:1], icon)
            outs.append({"match": d["name"], "label": label, "icon": icon})
        apply("outputs", outs, "audio")

    # 5. Mic
    srcs = [d for d in audio._devices("sources") if d["name"].startswith(AUDIO_HW_MICS)
            and not d["name"].endswith(".monitor")]
    pick = choose("5. Microphone", [("%s  [%s]" % (d.get("description") or d["name"], d["name"]), d) for d in srcs],
                  now("mic", "audio"), {"n": "no microphone"})
    if pick == "n":
        apply("mic", False, "audio")
    elif isinstance(pick, dict):
        label = inp("  label [%s]: " % Audio.cut(pick.get("description") or pick["name"])).strip()
        apply("mic", {"match": pick["name"], "label": Audio.cut(label or pick.get("description") or pick["name"])},
              "audio")
    else:
        apply("mic", pick, "audio")

    # 6. Weather: a city from open-meteo's geocoding, or none
    w = cfg.get("weather")
    out("\n6. Weather city (now: %s); Enter keeps it, 0 = no weather" % (w.get("name") if w else "none"))
    while True:
        a = inp("city> ").strip()
        if a in ("", "0"):
            if a == "0":
                cfg.pop("weather", None)
            break
        try:
            found = find_city(a)
        except Exception as e:
            out("  search failed: %s" % e)
            continue
        if not found:
            out("  nothing found; another name, or Enter")
            continue
        for i, r in enumerate(found, 1):
            out("  %d. %s, %s, %s (%.4f, %.4f, %s)" % (i, r.get("name"), r.get("admin1", ""), r.get("country", ""),
                                                      r["latitude"], r["longitude"], r.get("timezone", "auto")))
        b = inp("> ").strip()
        if b.isdigit() and 1 <= int(b) <= len(found):
            r = found[int(b) - 1]
            cfg["weather"] = {"name": r.get("name", a), "lat": r["latitude"], "lon": r["longitude"],
                              "tz": r.get("timezone") or "auto"}
            break

    text = to_toml(cfg)
    out("\n" + text)
    if inp("Write it to %s? [y/N] " % path).strip().lower() == "y":
        os.makedirs(os.path.dirname(path), exist_ok=True)
        with open(path, "w") as f:
            f.write(text)
        out("Written. Apply it with: systemctl --user restart esp32dash")
        return 0
    out("Not written.")
    return 1


def main():
    ap = argparse.ArgumentParser(description=__doc__)
    ap.add_argument("--scan", default=SCAN_GLOB, metavar="GLOB",
                    help="device nodes to try (default %(default)s); only a board saying READY dash is fed")
    ap.add_argument("--port", help="try only this device node (still only fed if it says READY dash)")
    ap.add_argument("--no-reset", action="store_true",
                    help="never pulse the reset of a board that stays silent (fine with current firmware, which "
                         "repeats READY every 3 s; a panel that says READY only at boot is then never fed)")
    ap.add_argument("--dry-run", action="store_true", help="print S lines to stdout, no serial")
    ap.add_argument("--once", action="store_true", help="with --dry-run: print one snapshot and exit")
    ap.add_argument("--setup", action="store_true",
                    help="pick this PC's hardware and weather city once, interactively, and write %s" % CONFIG_PATH)
    a = ap.parse_args()
    if a.setup:
        sys.exit(setup())
    CONFIG.update(load_config(CONFIG_PATH))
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
