#!/usr/bin/python3
"""Off-device test of esp32dash.py's connection health (NetHealth) with fake sockets and a fake clock.

    /usr/bin/python3 host/test_net.py          under a second; exit status 0 = all checks passed

No real network traffic: a real socket that would reach 1.1.1.1 (connect/sendto to it, or any ICMP socket) aborts the
test (exit 93) before the system call; section 0 proves that guard fires, in a forked child.
1. ICMP: the median RTT, the loss %, a late reply skipped, a send error counted as lost.
2. Only meaningful changes make an N line: the median by >= 2 ms, the loss %, online/offline.
3. Offline after 5 lost probes in a row (not 4), and the recovery; the journal: offline, rate-limited, and online.
4. The rolling window: 30 probes.
5. The TCP fallback: ping_group_range not covering our groups, or the ICMP socket refused; a refused connect is an
   answer, a timeout is lost; the 2 s cadence.
6. The probe target: 1.1.1.1 by default, `ping_target` in the config overrides it (ICMP, TCP and the journal).
"""
import collections
import importlib.util
import os
import socket
import struct
import sys
import tempfile
import time

HERE = os.path.dirname(os.path.abspath(__file__))
spec = importlib.util.spec_from_file_location("esp32dash", os.path.join(HERE, "esp32dash.py"))
dash = importlib.util.module_from_spec(spec)
spec.loader.exec_module(dash)
import serial  # noqa: E402


# ---- hard guards: no real serial port, no real packet to 1.1.1.1 ----
def _die(what):
    print("FATAL: the net test %s; aborting" % what, flush=True)
    os._exit(93)


serial.Serial.open = lambda self: _die("opened a serial port (%s)" % self.port)
_real_init = socket.socket.__init__


def _guarded_init(self, family=-1, type=-1, proto=-1, fileno=None):
    if proto == socket.IPPROTO_ICMP:
        _die("opened a real ICMP socket")
    _real_init(self, family, type, proto, fileno)


def _guard_addr(addr):
    if isinstance(addr, tuple) and addr and addr[0] == dash.NET_TARGET:
        _die("tried to reach %s" % (addr,))


socket.socket.__init__ = _guarded_init
for _name in ("connect", "connect_ex"):
    setattr(socket.socket, _name, (lambda real: lambda self, addr: (_guard_addr(addr), real(self, addr))[1])(
        getattr(socket.socket, _name)))
_real_sendto = socket.socket.sendto
socket.socket.sendto = lambda self, data, *a: (_guard_addr(a[-1]), _real_sendto(self, data, *a))[1]

events = []
dash.event = events.append
dash.log = lambda key, msg: events.append(msg)
fails = []


def check(name, ok, detail=""):
    print(("  ok    " if ok else "  FAIL  ") + name + (" (%s)" % (detail,) if detail != "" else ""), flush=True)
    if not ok:
        fails.append(name)


class Clock:
    def __init__(self):
        self.t = 1000.0

    def __call__(self):
        return self.t


class FakeIcmp:
    """A ping socket: each probe's script entry is an RTT in ms (a reply), None (no reply), ("late", ms) (a reply to
    the previous probe first, then this one's), or "unreach" (sendto fails)."""

    def __init__(self, clock, script):
        self.clock, self.script, self.sent, self.queue = clock, script, [], collections.deque()
        self.timeout = None

    def sendto(self, data, addr):
        what = self.script.popleft()
        if what == "unreach":
            raise OSError(101, "Network is unreachable")
        typ, code, _, _, seq = struct.unpack("!BBHHH", data[:8])
        self.sent.append((typ, code, seq, addr))
        if isinstance(what, tuple):
            self.queue.append((0, struct.pack("!BBHHH", 0, 0, 0, 77, (seq - 1) & 0xffff) + data[8:]))
            what = what[1]
        if what is not None:
            self.queue.append((what, struct.pack("!BBHHH", 0, 0, 0, 77, seq) + data[8:]))

    def settimeout(self, t):
        self.timeout = t

    def recv(self, n):
        if not self.queue:
            self.clock.t += self.timeout
            raise socket.timeout("timed out")
        ms, data = self.queue.popleft()
        self.clock.t += ms / 1000
        return data


def make(script, ping_range="0 2147483647", icmp_refused=False, target=None):
    """A NetHealth on fakes; returns it, its clock and the list of sockets it opened."""
    clock, opened = Clock(), []
    path = os.path.join(tempfile.mkdtemp(prefix="ping-range-"), "ping_group_range")
    with open(path, "w") as f:
        f.write(ping_range + "\n")

    def sock(family, type, proto=0):
        if type == socket.SOCK_DGRAM and proto == socket.IPPROTO_ICMP:
            if icmp_refused:
                raise PermissionError(13, "Permission denied")
            s = FakeIcmp(clock, script)
        else:
            s = FakeTcp(clock, script)
        opened.append(s)
        return s
    return dash.NetHealth(sock=sock, clock=clock, ping_range=path, target=target), clock, opened


def run(net, n):
    """n probes, as the worker thread makes them; the N lines that came out, in order."""
    lines, ver = [], net.out[1]
    for _ in range(n):
        net.record(net.probe())
        p = net.pending(ver)
        if p:
            lines.append(p[0])
            ver = p[1]
    return lines


# ---- 0. the guard ----
print("0. the guard: a real NetHealth probe dies before the system call")
pid = os.fork()
if pid == 0:
    os.dup2(os.open(os.devnull, os.O_WRONLY), 1)
    dash.NetHealth().probe()  # the real socket class; ICMP or TCP, whichever this machine allows
    os._exit(0)
_, status = os.waitpid(pid, 0)
check("exit 93 from the guard", os.WEXITSTATUS(status) == 93, status)

# ---- 1. ICMP ----
print("1. ICMP: median, loss, late replies, send errors")
script = collections.deque([30, 10, 20])
net, clock, opened = make(script)
check("ping_group_range covers our groups: ICMP", net.icmp)
lines = run(net, 3)
check("first reply: N 30 0, then the median moves to 20 (30, 10: 20; 30, 10, 20: 20)", lines == ["N 30 0", "N 20 0"],
      lines)
s = opened[0]
check("one ICMP socket, echo requests (type 8 code 0) to 1.1.1.1, seq 1, 2, 3",
      len(opened) == 1 and [x[:3] for x in s.sent] == [(8, 0, 1), (8, 0, 2), (8, 0, 3)]
      and all(x[3] == ("1.1.1.1", 0) for x in s.sent), s.sent)
script.extend([None, 20, 20])
lines = run(net, 3)
check("a lost probe: the loss % on every probe after it (1 of 4, 5, 6)", lines == ["N 20 25", "N 20 20", "N 20 17"],
      lines)
check("... and it waited the 1 s timeout", s.timeout is not None and s.timeout <= 1.0)
script.extend([("late", 20)])
lines = run(net, 1)
check("a late reply to the previous probe is skipped, this one counts: 1 of 7 lost (14%)", lines == ["N 20 14"], lines)
script.extend(["unreach"])
lines = run(net, 1)
check("sendto failing (no route) is a lost probe: 2 of 8 (25%)", lines == ["N 20 25"], lines)
script.extend([1500])
before = len(net.window)
lines = run(net, 1)
check("a reply after the 1 s timeout is lost: 3 of 9 (33%)", lines == ["N 20 33"] and len(net.window) == before + 1,
      lines)

# ---- 2. meaningful changes only ----
print("2. only meaningful changes are sent")
script = collections.deque([40] * 10)
net, clock, opened = make(script)
lines = run(net, 10)
check("a steady 40 ms: one line", lines == ["N 40 0"], lines)
script.extend([41] * 11)
lines = run(net, 11)
check("the median moves 40 -> 41 (1 ms): nothing", lines == [], lines)
script.extend([42] * 30)
lines = run(net, 30)
check("40 -> 42 (2 ms from the last sent): one line", lines == ["N 42 0"], lines)
script.extend([None, 42, 42, 42])
lines = run(net, 4)
check("the loss % changes: a line each time it does", lines == ["N 42 3"], lines)

# ---- 3. offline, recovery, journal ----
print("3. offline after 5 lost probes, recovery, the journal")
events.clear()
script = collections.deque([25] * 10 + [None] * 4)
net, clock, opened = make(script)
lines = run(net, 14)
check("4 lost in a row: still online (N 25 29)", lines[-1] == "N 25 29" and "N off" not in lines, lines)
check("... nothing journalled", events == [], events)
script.extend([None])
lines = run(net, 1)
check("the 5th: N off", lines == ["N off"], lines)
check("... journalled once", events == ["net: 1.1.1.1 offline, the last 5 probes lost (ICMP)"], events)
script.extend([None] * 3)
check("still lost: no new line", run(net, 3) == [])
script.extend([24])
lines = run(net, 1)
check("one reply: online again, N 25 42 (8 of 19 lost)", lines == ["N 25 42"], lines)
check("... journalled at once", events[-1] == "net: 1.1.1.1 online, 25 ms, 42% loss (ICMP)", events)
n_ev = len(events)
script.extend([None] * 5 + [25])
lines = run(net, 6)
check("offline again within 60 s: sent to the panel (losses 9..12 of 20..23, off, 13 of 25)",
      lines == ["N 25 45", "N 25 48", "N 25 50", "N 25 52", "N off", "N 25 52"], lines)
check("... but not journalled (rate limit), nor the recovery after it", len(events) == n_ev, events[n_ev:])
clock.t += 60
script.extend([None] * 5)
lines = run(net, 5)
check("offline 60 s after the last journalled offline: journalled", lines[-1] == "N off" and lines.count("N off") == 1
      and len(events) == n_ev + 1 and "offline" in events[-1], (lines, events[n_ev:]))
script = collections.deque([None] * 5)
net, clock, opened = make(script)
events.clear()
lines = run(net, 5)
check("offline from the start: N off after the 5th probe, journalled", lines == ["N off"] and len(events) == 1, lines)
script = collections.deque([None] * 3)
net, clock, opened = make(script)
check("fewer than 5 probes, all lost: nothing yet", run(net, 3) == [] and net.pending(0) is None)

# ---- 4. the window ----
print("4. the rolling window: the last 30 probes")
script = collections.deque([None, None, 900] + [10] * 27)
net, clock, opened = make(script)
lines = run(net, 30)
check("30 probes, 2 lost, one slow: N 10 7", lines[-1] == "N 10 7", lines[-3:])
script.extend([10] * 3)
lines = run(net, 3)
check("3 more: the lost and the slow ones rolled out: N 10 0", lines[-1] == "N 10 0" and len(net.window) == 30,
      lines)
script.extend([999] * 16)
lines = run(net, 16)
check("16 of 30 at 999 ms: the median is 999 (capped there), shown as such", lines[-1] == "N 999 0", lines)


# ---- 5. TCP fallback ----
class FakeTcp:
    """A TCP socket: the script entry is an RTT in ms (connected), "refused" (RST after 12 ms) or None (timeout)."""

    def __init__(self, clock, script):
        self.clock, self.script, self.closed, self.timeout, self.addr = clock, script, False, None, None

    def settimeout(self, t):
        self.timeout = t

    def connect(self, addr):
        self.addr = addr
        what = self.script.popleft()
        if what is None:
            self.clock.t += self.timeout
            raise socket.timeout("timed out")
        if what == "refused":
            self.clock.t += 0.012
            raise ConnectionRefusedError(111, "Connection refused")
        self.clock.t += what / 1000

    def close(self):
        self.closed = True


print("5. the TCP fallback")
script = collections.deque([18, 22, "refused", None, 20])
net, clock, opened = make(script, ping_range="1 0")
check("ping_group_range 1 0 (nobody): TCP", not net.icmp)
lines = run(net, 5)
check("connects timed: 18, 22, refused after 12 ms (an answer), a timeout (lost), 20",
      lines == ["N 18 0", "N 20 0", "N 18 0", "N 18 25", "N 19 20"], lines)
check("one socket per probe, to 1.1.1.1:443, 1 s timeout, each closed",
      len(opened) == 5 and all(isinstance(s, FakeTcp) and s.addr == ("1.1.1.1", 443) and s.timeout == 1.0
                               and s.closed for s in opened), [(type(s).__name__, s.addr) for s in opened])
script = collections.deque([30])
net, clock, opened = make(script, icmp_refused=True)
lines = run(net, 1)
check("ping_group_range allows it but the ICMP socket is refused: TCP from then on",
      not net.icmp and lines == ["N 30 0"] and isinstance(opened[-1], FakeTcp), (net.icmp, lines))
path = os.path.join(tempfile.mkdtemp(prefix="ping-range-"), "r")
with open(path, "w") as f:
    f.write("%d %d\n" % (max(os.getgroups() + [os.getgid()]) + 1, 2147483647))
check("icmp_allowed: a range above all our groups is no", not dash.icmp_allowed(path))
check("icmp_allowed: no such file is no", not dash.icmp_allowed(path + ".missing"))


class Stop(Exception):
    pass


def cadence(ping_range, rtt_ms):
    """The worker loop's sleep after one probe of rtt_ms."""
    net, clock, opened = make(collections.deque([rtt_ms]), ping_range=ping_range)
    slept = []

    def sleep(s):
        slept.append(s)
        raise Stop()
    real_sleep, time.sleep = time.sleep, sleep
    try:
        net._run()
    except Stop:
        pass
    finally:
        time.sleep = real_sleep
    return slept


s1, s2 = cadence("0 2147483647", 30), cadence("1 0", 30)
check("cadence: ICMP every 1 s, TCP every 2 s (the probe's time included)",
      len(s1) == 1 and abs(s1[0] - 0.97) < 1e-9 and len(s2) == 1 and abs(s2[0] - 1.97) < 1e-9, (s1, s2))

print("6. the probe target")
check("default target: 1.1.1.1", make(collections.deque())[0].target == "1.1.1.1" == dash.NET_TARGET)
dash.CONFIG.clear()
check("no ping_target in the config: default", dash.ping_target() is None)
for bad in (5, "", "  ", ["9.9.9.9"]):
    dash.CONFIG["ping_target"] = bad
    check("ping_target %r is ignored" % (bad,), dash.ping_target() is None)
dash.CONFIG["ping_target"] = " 192.0.2.7 "
check("ping_target from the config, trimmed", dash.ping_target() == "192.0.2.7")
dash.CONFIG.clear()
net, clock, opened = make(collections.deque([12] + [None] * 5), target="192.0.2.7")
run(net, 6)
check("ICMP echo goes to the configured target", opened[0].sent[0][3] == ("192.0.2.7", 0), opened[0].sent)
check("the journal names the configured target", any("net: 192.0.2.7 offline" in e for e in events), events[-1:])
net, clock, opened = make(collections.deque([12]), ping_range="1 0", target="192.0.2.7")
net.record(net.probe())
check("the TCP fallback connects to the configured target", opened[0].addr == ("192.0.2.7", 443), opened[0].addr)

print("\n%s: %d failed" % ("FAILED" if fails else "all checks passed", len(fails)))
for f in fails:
    print("  - " + f)
sys.exit(1 if fails else 0)
