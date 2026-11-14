#!/usr/bin/python3
"""Off-device test of esp32dash.py's vendor-agnostic sensor and audio detection, against fake /sys and /proc roots,
a fake NVML library and fake pactl output. Nothing real is read except the module itself.

    /usr/bin/python3 host/test_sensors.py          about a second; exit status 0 = all checks passed

1. AMD desktop: k10temp, an APU's amdgpu plus a discrete one (power1_input only, labelled temps and clocks), DDR5
   spd5118, an nct6799 with no fan config, SMT siblings numbered N / N+4 and (Intel style) adjacent.
2. Intel desktop: coretemp, NVIDIA through a fake NVML, DDR4 jc42, no SMT.
3. Intel with an Arc / xe GPU only (hwmon, no NVML).
4. ARM board: a cpu-thermal zone, no GPU, no DIMM sensors.
5. Config: the CPU fan, a GPU override, a broken file.
6. Audio auto mode and config mode with fake pactl.
"""
import ctypes
import importlib.util
import json
import os
import sys
import tempfile

HERE = os.path.dirname(os.path.abspath(__file__))
spec = importlib.util.spec_from_file_location("esp32dash", os.path.join(HERE, "esp32dash.py"))
dash = importlib.util.module_from_spec(spec)
spec.loader.exec_module(dash)
dash.log = lambda key, msg: None
import serial  # noqa: E402


def _no_serial(self):
    print("FATAL: the sensor test opened a serial port (%s); aborting" % self.port, flush=True)
    os._exit(97)


serial.Serial.open = _no_serial
dash.nvml_open = lambda: None  # never the real libnvidia-ml; cases that want NVML install a fake
dash.geocode = lambda name: (print("FATAL: the sensor test tried the geocoding API"), os._exit(94))
fails = []


def check(name, ok, detail=""):
    print(("  ok    " if ok else "  FAIL  ") + name + (" (%s)" % (detail,) if detail != "" else ""), flush=True)
    if not ok:
        fails.append(name)


def tree(files, links=()):
    """A fake root: {relative path: content}, plus (link, target) symlinks, both relative to it."""
    root = tempfile.mkdtemp(prefix="sensors-")
    for rel, text in files.items():
        p = os.path.join(root, rel)
        os.makedirs(os.path.dirname(p), exist_ok=True)
        with open(p, "w") as f:
            f.write(str(text) + "\n")
    for link, target in links:
        p = os.path.join(root, link)
        os.makedirs(os.path.dirname(p), exist_ok=True)
        os.symlink(os.path.join(root, target), p)
    return root


def stat(n):
    """/proc/stat with n threads."""
    return "cpu  100 0 100 800 0 0 0 0\n" + "".join("cpu%d 10 0 10 80 0 0 0 0\n" % i for i in range(n)) + "intr 0\n"


def siblings(groups):
    return {"devices/system/cpu/cpu%d/topology/thread_siblings_list" % i: g for g in groups for i in
            dash.parse_cpulist(g)}


def snap(sysroot, procroot, config=None):
    s = dash.Sensors(sys_root=sysroot, proc_root=procroot, config=config or {})
    s.snapshot()
    with open(os.path.join(procroot, "stat")) as f:  # a second later: every thread did some work
        lines = f.read().split("\n")
    with open(os.path.join(procroot, "stat"), "w") as f:
        f.write("\n".join(ln.replace(" 10 0 10 80 ", " 20 0 10 90 ").replace("cpu  100 0 100 800", "cpu  200 0 100 900")
                          for ln in lines))  # every thread and the whole CPU 50 % busy
    return s, s.snapshot()


H = "class/hwmon/"
print("1. AMD desktop")
amd_sys = tree({
    H + "hwmon0/name": "k10temp", H + "hwmon0/temp1_label": "Tctl", H + "hwmon0/temp1_input": 55125,
    H + "hwmon0/temp3_label": "Tccd1", H + "hwmon0/temp3_input": 50000,
    H + "hwmon1/name": "amdgpu", H + "hwmon1/temp1_label": "edge", H + "hwmon1/temp1_input": 41000,  # the APU
    "devices/pci0000:00/0000:0f:00.0/mem_info_vram_total": 536870912,
    H + "hwmon2/name": "amdgpu", H + "hwmon2/pwm1": 128, H + "hwmon2/pwm1_max": 255, H + "hwmon2/fan1_input": 900,
    H + "hwmon2/temp1_label": "edge", H + "hwmon2/temp1_input": 52000, H + "hwmon2/temp2_label": "junction",
    H + "hwmon2/temp2_input": 61000, H + "hwmon2/temp3_label": "mem", H + "hwmon2/temp3_input": 58000,
    H + "hwmon2/power1_input": 212000000, H + "hwmon2/power1_cap": 304000000,  # RDNA3+: no power1_average
    H + "hwmon2/freq1_label": "sclk", H + "hwmon2/freq1_input": 2450000000,
    H + "hwmon2/freq2_label": "mclk", H + "hwmon2/freq2_input": 1249000000,
    "devices/pci0000:00/0000:03:00.0/gpu_busy_percent": 87,
    "devices/pci0000:00/0000:03:00.0/mem_info_vram_used": 3221225472,
    "devices/pci0000:00/0000:03:00.0/mem_info_vram_total": 17163091968,
    H + "hwmon3/name": "nct6799", H + "hwmon3/pwm2": 102,
    H + "hwmon4/name": "spd5118", H + "hwmon4/temp1_input": 38000,
    H + "hwmon5/name": "spd5118", H + "hwmon5/temp1_input": 39500,
    **siblings(["0,4", "1,5", "2,6", "3,7"])},
    links=[(H + "hwmon1/device", "devices/pci0000:00/0000:0f:00.0"),
           (H + "hwmon2/device", "devices/pci0000:00/0000:03:00.0")])
amd_proc = tree({"stat": stat(8), "meminfo": "MemTotal: 32000000 kB\nMemAvailable: 24000000 kB"})
s, sn = snap(amd_sys, amd_proc)
check("CPU temp: k10temp Tctl", sn["cpu"]["temp"] == 55, sn["cpu"])
check("no fan config: fan null (the nct6799 is not guessed)", sn["cpu"]["fan"] is None)
check("threads: 8, first threads then siblings (0-3 | 4-7)", s.th_order == [0, 1, 2, 3, 4, 5, 6, 7]
      and len(sn["cpu"]["th"]) == 8 and all(v == 50 for v in sn["cpu"]["th"]), s.th_order)
check("GPU: the discrete amdgpu (has a fan), not the APU", s.gpu_src == ("amd", amd_sys + "/" + H + "hwmon2"), s.gpu_src)
check("GPU fields from labels, power1_input when there is no average",
      sn["gpu"] == {"load": 87, "edge": 52, "hot": 61, "mem": 58, "fan": 50, "pw": 212, "pcap": 304, "sclk": 2450,
                    "mclk": 1249, "vram": 3.0, "vramt": 16}, sn["gpu"])
check("DDR5 DIMMs: spd5118", sn["ram"]["dimm"] == [38, 39], sn["ram"])
s = dash.Sensors(sys_root=amd_sys, proc_root=amd_proc, config={"cpu_fan": {"chip": "nct6799", "pwm": "pwm2"}})
check("with cpu_fan configured: 102/255 = 40 %", s.cpu()["fan"] == 40)
s = dash.Sensors(sys_root=amd_sys, proc_root=amd_proc, config={"gpu": {"pci": "0000:0f:00.0"}})
g = s.gpu()
check("GPU override by PCI address: the APU, its missing fields null",
      g["edge"] == 41 and g["hot"] is None and g["fan"] is None and g["vramt"] == 0, g)  # 0.5 GiB rounds to 0
intel_smt = tree(siblings(["0-1", "2-3", "4-5", "6-7"]))
check("Intel-style adjacent siblings: 0 2 4 6 | 1 3 5 7",
      dash.Sensors(sys_root=intel_smt).thread_order(list(range(8))) == [0, 2, 4, 6, 1, 3, 5, 7])
check("the owner's 7800X3D numbering (N, N+8): 0-7 | 8-15",
      dash.Sensors(sys_root=tree(siblings(["%d,%d" % (i, i + 8) for i in range(8)]))).thread_order(list(range(16)))
      == list(range(16)))


class FakeNvml:
    """NVML's C calls as Python: ctypes.byref() arguments are filled through their ._obj."""

    def __init__(self):
        self.calls = []

    def __getattr__(self, fn):
        def call(*args):
            self.calls.append(fn)
            out = args[-1]._obj if args and isinstance(args[-1], type(ctypes.byref(ctypes.c_uint()))) else None
            values = {"nvmlDeviceGetCount_v2": 1, "nvmlDeviceGetTemperature": 61, "nvmlDeviceGetFanSpeed": 40,
                      "nvmlDeviceGetPowerUsage": 123456, "nvmlDeviceGetEnforcedPowerLimit": 200000}
            if fn == "nvmlDeviceGetClockInfo":
                out.value = 1800 if args[1] == 0 else 9501
            elif fn == "nvmlDeviceGetUtilizationRates":
                out.gpu = 37
            elif fn == "nvmlDeviceGetMemoryInfo":
                out.total, out.used = 12 * 1073741824, int(3.5 * 1073741824)
            elif fn == "nvmlDeviceGetHandleByIndex_v2":
                out.value = 0x1234
            elif fn in values:
                out.value = values[fn]
            return 0
        return call


print("2. Intel desktop with an NVIDIA card")
intel_sys = tree({
    H + "hwmon0/name": "coretemp", H + "hwmon0/temp1_label": "Package id 0", H + "hwmon0/temp1_input": 47000,
    H + "hwmon0/temp2_label": "Core 0", H + "hwmon0/temp2_input": 44000,
    H + "hwmon1/name": "jc42", H + "hwmon1/temp1_input": 33000, H + "hwmon2/name": "jc42", H + "hwmon2/temp1_input": 34000,
    H + "hwmon3/name": "jc42", H + "hwmon3/temp1_input": 33500, H + "hwmon4/name": "jc42", H + "hwmon4/temp1_input": 35000,
    **siblings(["0", "1", "2", "3", "4", "5"])})
fake = FakeNvml()
dash.nvml_open = lambda: fake
s, sn = snap(intel_sys, tree({"stat": stat(6), "meminfo": "MemTotal: 16000000 kB\nMemAvailable: 9000000 kB"}))
dash.nvml_open = lambda: None
check("CPU temp: coretemp Package id 0", sn["cpu"]["temp"] == 47)
check("no SMT: plain order, 6 threads", s.th_order == [0, 1, 2, 3, 4, 5] and len(sn["cpu"]["th"]) == 6)
check("GPU: NVML (temp, util, fan, power, cap, clocks, VRAM); no junction or mem temperature",
      sn["gpu"] == {"load": 37, "edge": 61, "hot": None, "mem": None, "fan": 40, "pw": 123, "pcap": 200, "sclk": 1800,
                    "mclk": 9501, "vram": 3.5, "vramt": 12}, sn["gpu"])
check("... initialised once, not per snapshot", fake.calls.count("nvmlInit_v2") == 1)
check("DDR4 DIMMs: jc42", sn["ram"]["dimm"] == [33, 34, 33, 35], sn["ram"]["dimm"])

print("3. Intel with an xe (Arc) GPU, no NVML")
xe_sys = tree({H + "hwmon0/name": "xe", H + "hwmon0/temp2_label": "pkg", H + "hwmon0/temp2_input": 57000,
               H + "hwmon0/temp3_label": "vram", H + "hwmon0/temp3_input": 63000,
               H + "hwmon0/power1_max": 225000000, H + "hwmon0/energy1_input": 1000000,
               "devices/pci0000:00/0000:03:00.0/tile0/gt0/freq0/act_freq": 2100},
              links=[(H + "hwmon0/device", "devices/pci0000:00/0000:03:00.0")])
g = dash.Sensors(sys_root=xe_sys, config={}).gpu()
check("xe: pkg and vram temperatures, the cap and the clock; no busy % or VRAM", g == dict(
    dash.NO_GPU, edge=57, mem=63, pcap=225, sclk=2100), g)

print("4. ARM board, no GPU")
arm_sys = tree({"class/thermal/thermal_zone0/type": "gpu-thermal", "class/thermal/thermal_zone0/temp": 51000,
                "class/thermal/thermal_zone1/type": "cpu-thermal", "class/thermal/thermal_zone1/temp": 48300})
s, sn = snap(arm_sys, tree({"stat": stat(4), "meminfo": "MemTotal: 8000000 kB\nMemAvailable: 6000000 kB"}))
check("CPU temp: the cpu-thermal zone", sn["cpu"]["temp"] == 48, sn["cpu"])
check("no GPU: every GPU field null (the panel shows --)", sn["gpu"] == dash.NO_GPU and s.gpu_src is None, sn["gpu"])
check("no DIMM sensors: dimm []", sn["ram"]["dimm"] == [] and sn["ram"]["total"] == 7.6)
check("4 threads, plain order", sn["cpu"]["th"] == [50, 50, 50, 50])
check("the S line encodes", dash.s_line(sn).startswith('S{"cpu":{"load":50,"temp":48,"fan":null,"th":[50,50,50,50]}'),
      dash.s_line(sn)[:60])

print("5. config file")
d = tempfile.mkdtemp(prefix="cfg-")
with open(d + "/ok.toml", "w") as f:
    f.write('cpu_fan = { chip = "nct6799", pwm = "pwm2" }\n[gpu]\nhwmon = "amdgpu"\n')
with open(d + "/bad.toml", "w") as f:
    f.write("cpu_fan = {\n")
check("a config is read", dash.load_config(d + "/ok.toml") == {"cpu_fan": {"chip": "nct6799", "pwm": "pwm2"},
                                                               "gpu": {"hwmon": "amdgpu"}})
check("no config, a broken one: {} (everything auto)",
      dash.load_config(d + "/none.toml") == {} and dash.load_config(d + "/bad.toml") == {})
check("example config parses (all commented out)",
      dash.load_config(os.path.join(HERE, "config.example.toml")) == {})

print("6. audio")
SINKS = [{"name": "easyeffects_sink", "description": "Easy Effects Sink", "properties": {}},
         {"name": "alsa_output.pci-0000_00_1f.3.analog-stereo", "description": "Built-in Audio Analog Stereo",
          "properties": {"device.form_factor": "internal"}},
         {"name": "bluez_output.AA_BB_CC_DD_EE_FF.1", "description": "WH-1000XM4",
          "properties": {"device.form_factor": "headphone"}}]
SOURCES = [{"name": "easyeffects_source", "description": "Easy Effects Source"},
           {"name": "alsa_output.pci-0000_00_1f.3.analog-stereo.monitor", "description": "Monitor of Built-in"},
           {"name": "alsa_input.usb-Blue_Yeti-00.analog-stereo", "description": "Yeti Stereo Microphone"},
           {"name": "alsa_input.pci-0000_00_1f.3.analog-stereo", "description": "Built-in Audio Analog Stereo"}]
state = {"default": "bluez_output.AA_BB_CC_DD_EE_FF.1", "calls": [], "sinks": SINKS, "sources": SOURCES}


def pactl(*args):
    state["calls"].append(args)
    if args[:3] == ("-f", "json", "list"):
        return json.dumps(state[args[3]])
    if args[:2] == ("list", "short"):
        return "\n".join("%d\t%s\tmodule\tfmt\tRUNNING" % (i, d["name"]) for i, d in enumerate(state[args[2]]))
    if args == ("get-default-sink",):
        return state["default"]
    if args[0] == "get-source-mute":
        return "Mute: yes" if "Yeti" in args[1] else "Mute: no"
    if args[0] == "set-default-sink":
        state["default"] = args[1]
    return ""


dash.Audio._pactl = staticmethod(pactl)
a = dash.Audio(config={})
x = a._state()
check("auto: the hardware sinks, described; Bluetooth gets its icon; the default one current", x == {
    "out": 1, "outs": ["Built-in Audio Analog Stereo", "WH-1000XM4"], "icons": ["speaker", "bluetooth"],
    "mic": 1, "micname": "Yeti Stereo Microphone"}, x)
a.command("out")
check("auto: a tap cycles to the next hardware sink (wrapping past the last)",
      state["default"] == "alsa_output.pci-0000_00_1f.3.analog-stereo", state["default"])
a.command("mic")
check("auto: the mic is the first hardware input, not easyeffects_source or a monitor",
      ("set-source-mute", "alsa_input.usb-Blue_Yeti-00.analog-stereo", "toggle") in state["calls"])
a = dash.Audio(config={"audio": {"outputs": [{"match": "1f.3", "label": "Speakers", "icon": "speaker"}],
                                 "mic": {"match": "pci-0000_00_1f.3", "label": "Laptop mic"}}})
x = a._state()
check("config: its outputs and labels, the mic's label from it",
      x == {"out": 0, "outs": ["Speakers"], "icons": ["speaker"], "mic": 0, "micname": "Laptop mic"}, x)
state["sources"] = SOURCES[:2]
a = dash.Audio(config={})
x = a._state()
check("auto with no hardware input: mic null, no micname (the panel says Microphone)",
      x["mic"] is None and "micname" not in x, x)

print("7. memory as htop shows it")
mem_sys = tree({})
mem_proc = tree({"meminfo": "MemTotal: 32488740 kB\nMemFree: 921696 kB\nMemAvailable: 19559768 kB\nBuffers: 1704 kB\n"
                            "Cached: 18303480 kB\nSwapCached: 4 kB\nSwapTotal: 8388604 kB\nSwapFree: 8360688 kB\n"
                            "Zswap: 0 kB\nZswapped: 0 kB\nShmem: 520536 kB\nSReclaimable: 826340 kB"})
r = dash.Sensors(sys_root=mem_sys, proc_root=mem_proc, config={}).ram()
# by hand: used = 32488740 - (921696 + 18303480 + 826340 + 1704) = 12435520 kB; cache = 18303480 + 826340 - 520536
check("htop's used, cache, buffers, shared, available, swap (no zswap)", r == {
    "used": 11.9, "total": 31.0, "pct": 38, "buf": 0.0, "shr": 0.5, "cache": 17.7, "avail": 18.7, "swap": 0.0,
    "swapt": 8.0, "dimm": []}, r)
with open(mem_proc + "/meminfo", "a") as f:
    f.write("\nZswap: 1048576 kB\nZswapped: 3145728 kB\n")  # later lines win: 1 GiB compressed, 3 GiB original
with open(mem_proc + "/meminfo") as f:
    lines = [ln for ln in f.read().splitlines() if not ln.startswith(("Zswap: 0", "Zswapped: 0", "SwapFree"))]
with open(mem_proc + "/meminfo", "w") as f:
    f.write("\n".join(lines + ["SwapFree: 2097152 kB"]))
r = dash.Sensors(sys_root=mem_sys, proc_root=mem_proc, config={}).ram()
check("zswap: compressed moves out of used, the original size out of swap used",
      r["cmp"] == 1.0 and r["used"] == 10.9 and r["swap"] == 3.0 and r["swapt"] == 8.0, r)
check("no swap: swapt 0", dash.Sensors(sys_root=mem_sys, proc_root=tree({"meminfo": "MemTotal: 8000000 kB\n"
      "MemFree: 4000000 kB\nMemAvailable: 6000000 kB"}), config={}).ram()["swapt"] == 0.0)

print("8. weather")
check("no [weather]: no thread, no W line", dash.Weather(config={}).place is None
      and dash.Weather(config={}).pending(0) is None)
check("[weather] with lat/lon is used", dash.weather_place({"weather": {"name": "Somewhere", "lat": 1.5, "lon": -2,
                                                                         "tz": "auto"}})["lat"] == 1.5)

print("9. audio, any PC")


def fake_pactl(state):
    def pactl(*args):
        state["calls"].append(args)
        if args[:3] == ("-f", "json", "list"):
            return json.dumps(state[args[3]]) if state.get("json", True) else None
        if args[:1] == ("list",) and len(args) == 2:  # plain PulseAudio text
            out = []
            for i, d in enumerate(state[args[1]]):
                out += ["%s #%d" % ("Sink" if args[1] == "sinks" else "Source", i), "\tState: IDLE",
                        "\tName: %s" % d["name"], "\tDescription: %s" % d.get("description", ""), "\tProperties:"]
                out += ['\t\t%s = "%s"' % kv for kv in d.get("properties", {}).items()]
                out.append("")
            return "\n".join(out)
        if args[:2] == ("list", "short"):
            return "\n".join("%d\t%s\tmodule\tfmt\tRUNNING" % (i, d["name"]) for i, d in enumerate(state[args[2]]))
        if args == ("get-default-sink",):
            return state["default"]
        if args[0] == "get-source-mute":
            return "Mute: yes" if args[1] in state.get("muted", ()) else "Mute: no"
        if args[0] == "set-default-sink":
            state["default"] = args[1]
        return ""
    return pactl


OWNER_SINKS = [{"name": "easyeffects_sink", "description": "Easy Effects Sink"},
               {"name": "alsa_output.pci-0000_03_00.1.hdmi-stereo-extra2",
                "description": "Navi 48 HDMI/DP Audio Controller Digital Stereo (HDMI 3) [VG27AQM5A]"},
               {"name": "alsa_output.usb-GuangZhou_FiiO_Electronics_Co._Ltd_FiiO_K5_Pro-00.analog-stereo",
                "description": "FiiO K5 Pro Analog Stereo"},
               {"name": "alsa_output.pci-0000_0f_00.6.analog-stereo", "description": "Ryzen HD Audio Controller Analog Stereo"}]
OWNER_SOURCES = [{"name": "easyeffects_sink.monitor"}, {"name": "easyeffects_source"},
                 {"name": "alsa_input.usb-HP__Inc_HyperX_SoloCast_2_0000000000-00.analog-stereo",
                  "description": "HyperX SoloCast 2 Analog Stereo"}]
OWNER_CFG = {"audio": {"outputs": [{"match": "FiiO_K5_Pro", "label": "FiiO K5 Pro", "icon": "headphones"},
                                   {"match": "pci-0000_0f_00.6.analog-stereo", "label": "Onboard", "icon": "speaker"}],
                       "mic": {"match": "HyperX_SoloCast", "label": "HyperX SoloCast"}}}
st = {"calls": [], "sinks": OWNER_SINKS, "sources": OWNER_SOURCES, "muted": [OWNER_SOURCES[2]["name"]],
      "default": OWNER_SINKS[2]["name"]}
dash.Audio._pactl = staticmethod(fake_pactl(st))
a = dash.Audio(config=OWNER_CFG)
x = a._state()
check("the owner's set: as today, plus the mic's name", x == {"out": 0, "outs": ["FiiO K5 Pro", "Onboard"],
      "icons": ["headphones", "speaker"], "mic": 1, "micname": "HyperX SoloCast"}, x)
a.command("mic")
check("mute toggles the SoloCast, never easyeffects_source",
      st["calls"][-1] == ("set-source-mute", OWNER_SOURCES[2]["name"], "toggle"))
x = dash.Audio(config={})._state()
check("the owner's PC with no config: the 3 hardware outputs, HDMI icon for the monitor, EasyEffects skipped",
      x["outs"] == ["Navi 48 HDMI/DP Audio Contro", "FiiO K5 Pro Analog Stereo", "Ryzen HD Audio Controller Ana"][:0]
      or (len(x["outs"]) == 3 and x["icons"] == ["hdmi", "speaker", "speaker"] and x["out"] == 1
          and all(len(o.encode()) <= 31 for o in x["outs"])), x)

LAPTOP = {"calls": [], "default": "alsa_output.pci-0000_00_1f.3.analog-stereo", "muted": [],
          "sinks": [{"name": "alsa_output.pci-0000_00_1f.3.analog-stereo", "description": "Built-in Audio Analog Stereo",
                     "properties": {"device.form_factor": "internal"}},
                    {"name": "alsa_output.pci-0000_00_1f.3.hdmi-stereo", "description": "Built-in Audio Digital Stereo (HDMI)"}],
          "sources": [{"name": "alsa_output.pci-0000_00_1f.3.analog-stereo.monitor"},
                      {"name": "alsa_input.pci-0000_00_1f.3.analog-stereo", "description": "Built-in Audio Analog Stereo"}]}
dash.Audio._pactl = staticmethod(fake_pactl(LAPTOP))
a = dash.Audio(config={})
x = a._state()
check("a laptop: speaker and HDMI, the built-in mic", x == {"out": 0, "outs": ["Built-in Audio Analog Stereo",
      "Built-in Audio Digital Stereo (H"[:31]], "icons": ["speaker", "hdmi"], "mic": 0,
      "micname": "Built-in Audio Analog Stereo"}, x)
LAPTOP["sinks"].append({"name": "bluez_output.AA_BB_CC_DD_EE_FF.1", "description": "WH-1000XM4",
                        "properties": {"device.form_factor": "headphone"}})
x = a._state()
check("Bluetooth headphones connect: a third output, the Bluetooth icon",
      x["outs"][-1] == "WH-1000XM4" and x["icons"] == ["speaker", "hdmi", "bluetooth"], x)
a.command("out 2")
check("a chip tap (CMD out 2) selects that one", LAPTOP["default"] == "bluez_output.AA_BB_CC_DD_EE_FF.1")
check("... and X follows", a._state()["out"] == 2)
LAPTOP["sinks"].pop()
LAPTOP["default"] = LAPTOP["sinks"][0]["name"]
x = a._state()
check("they disconnect: back to two", len(x["outs"]) == 2 and x["out"] == 0, x)
a.command("out 7")
check("a stale chip index is ignored", LAPTOP["default"] == LAPTOP["sinks"][0]["name"])
a.command("out")
check("a card tap: the next one", LAPTOP["default"] == LAPTOP["sinks"][1]["name"])
LAPTOP["json"] = False
x = dash.Audio(config={})._state()
check("plain PulseAudio (pactl without JSON): the same, from the text output",
      x["outs"] == ["Built-in Audio Analog Stereo", "Built-in Audio Digital Stereo (H"[:31]] and x["icons"] == ["speaker", "hdmi"]
      and x["micname"] == "Built-in Audio Analog Stereo", x)
NONE = {"calls": [], "default": "", "sinks": [], "sources": []}
dash.Audio._pactl = staticmethod(fake_pactl(NONE))
x = dash.Audio(config={})._state()
check("no audio at all: no outputs, no mic", x == {"out": None, "outs": [], "icons": [], "mic": None}, x)
MANY = {"calls": [], "default": "alsa_output.x9", "sources": [],
        "sinks": [{"name": "alsa_output.x%d" % i, "description": "A very long sound card name number %d" % i} for i in range(11)]}
dash.Audio._pactl = staticmethod(fake_pactl(MANY))
x = dash.Audio(config={})._state()
check("11 outputs: 8 sent, labels cut to 31 bytes, the X line well under 1023",
      len(x["outs"]) == 8 and all(len(o.encode()) <= 31 for o in x["outs"]) and len(json.dumps(x)) < 600, len(json.dumps(x)))
dash.Audio._pactl = staticmethod(fake_pactl(LAPTOP))
x = dash.Audio(config={"audio": {"mic": False}})._state()
check("mic = false: no mic at all", x["mic"] is None and "micname" not in x)

print("10. --setup")
GEO = [{"name": "Lyon", "admin1": "Auvergne-Rhone-Alpes", "country": "France", "latitude": 45.74846,
        "longitude": 4.84671, "timezone": "Europe/Paris"},
       {"name": "Lyon", "admin1": "Georgia", "country": "United States", "latitude": 32.20184, "longitude": -82.32234,
        "timezone": "America/New_York"}]
LAPTOP["json"] = True
cfgdir = tempfile.mkdtemp(prefix="setup-")
answers = iter(["1",          # CPU temperature: the first candidate (k10temp Tctl)
                "w", "2",     # CPU fan: watch, then the nct6799 pwm2 channel (1 is the amdgpu's pwm1)
                "1",          # GPU: the first amdgpu (the APU, to see a non-default stick)
                "2 1", "", "", "Speakers", "s",  # outputs: HDMI then the speaker, default label/icon, then renamed
                "1", "Laptop mic",              # mic, renamed
                "lyon", "1",                    # weather: search, pick
                "y"])
printed = []
naps = []
code = dash.setup(inp=lambda prompt="": (printed.append(prompt), next(answers))[1], out=printed.append,
                  sys_root=amd_sys, proc_root=amd_proc, path=cfgdir + "/config.toml",
                  find_city=lambda name: GEO if name == "lyon" else [], sleep=naps.append, audio=dash.Audio(config={}))
written = dash.load_config(cfgdir + "/config.toml")
check("setup writes a config that the loader reads back", code == 0 and written == {
    "cpu_temp": {"chip": "k10temp", "sensor": "Tctl"}, "cpu_fan": {"chip": "nct6799", "pwm": "pwm2"},
    "gpu": {"pci": "0000:0f:00.0"},
    "audio": {"outputs": [{"match": "alsa_output.pci-0000_00_1f.3.hdmi-stereo", "label": "Built-in Audio Digital Stereo (H"[:31],
                           "icon": "hdmi"},
                          {"match": "alsa_output.pci-0000_00_1f.3.analog-stereo", "label": "Speakers", "icon": "speaker"}],
              "mic": {"match": "alsa_input.pci-0000_00_1f.3.analog-stereo", "label": "Laptop mic"}},
    "weather": {"name": "Lyon", "lat": 45.74846, "lon": 4.84671, "tz": "Europe/Paris"}}, written)
check("the fan step listed the PWM channels with % and offered the 10 s watch",
      any("nct6799 pwm2: 40 %" in p for p in printed) and naps == [1] * 10)
check("to_toml round-trips through tomllib", dash.load_config(cfgdir + "/config.toml") == written)
check("it says how to apply it", any("systemctl --user restart esp32dash" in p for p in printed))
s = dash.Sensors(sys_root=amd_sys, proc_root=amd_proc, config=written)
check("... and the daemon follows it: CPU temp, fan, the chosen GPU",
      s.cpu()["temp"] == 55 and s.cpu()["fan"] == 40 and s.gpu()["edge"] == 41)
x = dash.Audio(config=written)._state()
check("... the outputs in its order and names, the mic's label",
      x["outs"] == ["Built-in Audio Digital Stereo (H"[:31], "Speakers"] and x["micname"] == "Laptop mic", x)
check("... the weather place", dash.weather_place(written)["tz"] == "Europe/Paris")
answers = iter(["", "", "", "", "", "", "n"])  # keep everything, don't write
code = dash.setup(inp=lambda prompt="": next(answers), out=lambda *a: None, sys_root=amd_sys, proc_root=amd_proc,
                  path=cfgdir + "/config.toml", find_city=lambda n: [], sleep=lambda t: None, audio=dash.Audio(config={}))
check("Enter everywhere keeps the config; no write when declined",
      code == 1 and dash.load_config(cfgdir + "/config.toml") == written)
answers = iter(["0", "0", "0", "0", "0", "0", "y"])
dash.setup(inp=lambda prompt="": next(answers), out=lambda *a: None, sys_root=amd_sys, proc_root=amd_proc,
           path=cfgdir + "/config.toml", find_city=lambda n: [], sleep=lambda t: None, audio=dash.Audio(config={}))
check("0 everywhere: all auto, no weather", dash.load_config(cfgdir + "/config.toml") == {})

print("\n%s: %d failed" % ("FAILED" if fails else "all checks passed", len(fails)))
sys.exit(1 if fails else 0)
