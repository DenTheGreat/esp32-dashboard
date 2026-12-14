#!/usr/bin/python3
"""Off-device tests of the gaming tab's host side: Dota 2 (dota.py) and the routing of game state posts between CS2
and Dota (esp32dash.py: Gsi). No game and no panel needed.

    /usr/bin/python3 host/test_dota.py          a few seconds; exit status 0 = all checks passed

1. Readable names: the generic rule and the overrides.
2. dota_timers.toml at its edges: x:53 stacks, rune spawns at the spawn second and the one after, the last neutral
   tier, a once-only timer, day/night; a broken file.
3. Synthetic payload replays (shapes from Dota2GSI's schema and dota-gsi's captured payloads; see dota.py):
   early game; mid game with a Roshan window from an event, from map.roshan_state, from the panel's tap; a dead hero
   with respawn and buyback; every item slot; missing blocks (no hero, items, abilities, player, clock, map;
   a spectator's payload).
4. D lines: only on change, at most every 0.5 s, the panel's running clock, the 1023-byte limit and what goes first.
5. Routing: CS2 vs Dota posts, tokens, the G line, the real HTTP listener; the cfg agrees with the constants.
8. The CS2 view (C line): loss bonus per mode and its cap, the own player's stats only (not a spectated mate's),
   headshots across rounds, the series, the match clock, C{} in the menu and after gameover, the send rule.
7. The last match (L line): Dota and CS2 end detection (win, loss, unknown, left: menu, quit, another match or map),
   what does not count (only picked, joined after the end, a spectated teammate's stats), once only, persistence
   across a daemon restart, a broken file, the order and size of the line.
Nothing here can reach the live daemon: any connect to its port aborts the test (exit 98).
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
dota = dash.dota
LIVE_GSI_PORT = dash.GSI_PORT  # the live service's listener (3911): never used here
dash.GSI_PORT = 0
dash.C4AUDIO = None
import serial  # noqa: E402


def _no_serial(self):
    print("FATAL: the Dota test opened a serial port (%s); aborting" % self.port, flush=True)
    os._exit(97)


serial.Serial.open = _no_serial
_real_connect, _real_connect_ex = socket.socket.connect, socket.socket.connect_ex


def _no_live_port(addr):
    if isinstance(addr, tuple) and len(addr) >= 2 and addr[1] == LIVE_GSI_PORT:
        print("FATAL: the Dota test tried to reach the live daemon's port %d; aborting" % LIVE_GSI_PORT, flush=True)
        os._exit(98)


socket.socket.connect = lambda self, addr: (_no_live_port(addr), _real_connect(self, addr))[1]
socket.socket.connect_ex = lambda self, addr: (_no_live_port(addr), _real_connect_ex(self, addr))[1]
TMP = tempfile.mkdtemp(prefix="dota-test-")
# The tests' own timers file (All Pick numbers as of 7.39), so editing the shipped dota_timers.toml for a patch or for
# Turbo breaks nothing here; the shipped file only has to load (section 2).
SHIPPED_TIMERS = dota.TIMERS_FILE
dota.TIMERS_FILE = os.path.join(TMP, "timers.toml")
open(dota.TIMERS_FILE, "w").write("""patch = "test"
day_night = 300
[roshan]
min = 480
max = 660
aegis = 300
[[timer]]
label = "Power"
first = 360
every = 120
[[timer]]
label = "Bounty"
first = 0
every = 180
[[timer]]
label = "Wisdom"
first = 420
every = 420
[[timer]]
label = "Lotus"
first = 180
every = 180
[[timer]]
label = "Stack"
first = 113
every = 60
[[timer]]
label = "Neutral"
at = [300, 900, 1500, 2100, 3600]
names = ["T1", "T2", "T3", "T4", "T5"]
[[timer]]
label = "Tormentor"
first = 1200
every = 0
""")
dash.BOMB_CAL_FILE = os.path.join(TMP, "none.json")
dash.LAST_MATCH_FILE = os.path.join(TMP, "last_match.json")  # never the real last match
events = []
dash.event = lambda msg: events.append(msg)
dash.log = lambda key, msg: events.append(msg)
fails = []


def check(name, ok, detail=""):
    print(("  ok    " if ok else "  FAIL  ") + name + (" (%s)" % (detail,) if detail and not ok else ""), flush=True)
    if not ok:
        fails.append(name)


PREGAME = 90  # map.game_time - map.clock_time in these payloads


def hero_block(alive=True, respawn=0, bb_cd=0, hp=1840, mana=512):
    return {"xpos": -4267, "ypos": 2310, "id": 1, "name": "npc_dota_hero_antimage", "level": 18, "xp": 21000,
            "alive": alive, "respawn_seconds": respawn, "buyback_cost": 1450, "buyback_cooldown": bb_cd,
            "health": hp if alive else 0, "max_health": 2100, "health_percent": 87, "mana": mana, "max_mana": 900,
            "mana_percent": 57, "silenced": False, "stunned": False, "disarmed": False, "magicimmune": False,
            "hexed": False, "muted": False, "break": False, "aghanims_scepter": False, "aghanims_shard": True,
            "smoked": False, "has_debuff": False, "talent_1": True, "talent_2": False}


def abilities_block(blink_cd=0, void_cd=0):
    def ab(name, level, cd=0, ult=False, **kw):
        return dict({"name": name, "level": level, "can_cast": cd == 0, "passive": False, "ability_active": True,
                     "cooldown": cd, "ultimate": ult}, **kw)
    return {"ability0": ab("antimage_mana_break", 4), "ability1": ab("antimage_blink", 4, blink_cd),
            "ability2": ab("antimage_counterspell", 4), "ability3": ab("antimage_counterspell_ally", 0),
            "ability4": ab("antimage_mana_overload", 1, 0, charges=2, max_charges=2),
            "ability5": ab("antimage_mana_void", 3, void_cd, ult=True), "ability6": ab("plus_high_five", 1),
            "ability7": ab("plus_guild_banner", 1)}


def items_block(bkb_cd=0, tp_cd=0):
    def it(name, cd=0, charges=None):
        d = {"name": name, "purchaser": 0, "item_level": 1, "can_cast": cd == 0, "cooldown": cd, "passive": False}
        if charges is not None:
            d["charges"] = charges
        return d
    return {"slot0": it("item_power_treads"), "slot1": it("item_bfury"), "slot2": it("item_black_king_bar", bkb_cd),
            "slot3": it("item_manta"), "slot4": it("item_magic_wand", 0, 14), "slot5": {"name": "empty"},
            "slot6": it("item_branches"), "slot7": {"name": "empty"}, "slot8": {"name": "empty"},
            "stash0": it("item_ward_observer"), "stash1": {"name": "empty"},
            "teleport0": it("item_tpscroll", tp_cd, 1), "neutral0": it("item_mysterious_hat"), "neutral1": {"name": "empty"}}


def post(clock=130, state="DOTA_GAMERULES_STATE_GAME_IN_PROGRESS", token=None, hero=True, items=True, abilities=True,
         player=True, ev=None, roshan=None, paused=False, daytime=None, match="8000000001", damage=True, kills=7,
         **hero_kw):
    p = {"provider": {"name": "Dota 2", "appid": 570, "version": 47, "timestamp": 1794580000},
         "map": {"name": "start", "matchid": match, "game_time": clock + PREGAME, "clock_time": clock,
                 "daytime": (max(clock, 0) // 300) % 2 == 0 if daytime is None else daytime,
                 "nightstalker_night": False, "radiant_score": 12, "dire_score": 9, "game_state": state,
                 "paused": paused, "win_team": "none", "customgamename": "", "ward_purchase_cooldown": 0},
         "auth": {"token": dota.DOTA_TOKEN if token is None else token}}
    if player:
        p["player"] = {"steamid": "76561190000000000", "accountid": "1", "name": "someone", "activity": "playing",
                       "kills": kills, "deaths": 2, "assists": 11, "last_hits": 143, "denies": 12, "kill_streak": 3,
                       "commands_issued": 9000, "kill_list": {}, "team_name": "radiant", "gold": 1200,
                       "gold_reliable": 400, "gold_unreliable": 800, "gpm": 512, "xpm": 604, "net_worth": 12400}
        if damage:  # in Dota2GSI's player schema (hero_damage also in captured spectator payloads)
            p["player"].update({"hero_damage": 23456, "hero_healing": 1200, "tower_damage": 300})
    if hero:
        p["hero"] = hero_block(**hero_kw)
    if abilities:
        p["abilities"] = abilities_block()
    if items:
        p["items"] = items_block()
    if ev is not None:
        p["events"] = ev
    if roshan is not None:
        p["map"]["roshan_state"], p["map"]["roshan_state_end_seconds"] = roshan
    return p


def new(**kw):
    return dota.Dota(event=lambda m: events.append(m), **kw)


print("1. readable names (heroes, for the last match)")
check("the rule, with small words", dota.hero_label("npc_dota_hero_keeper_of_the_light") == "Keeper of the Light"
      and dota.hero_label("npc_dota_hero_crystal_maiden") == "Crystal Maiden")
check("internal names that differ", dota.hero_label("npc_dota_hero_antimage") == "Anti-Mage"
      and dota.hero_label("npc_dota_hero_nevermore") == "Shadow Fiend" and dota.hero_label("npc_dota_hero_zuus") == "Zeus")
check("a trailing number split off", dota.readable("shadowraze1") == "Shadowraze 1")

print("2. dota_timers.toml")
shipped, err = dota.load_timers(SHIPPED_TIMERS)
check("the shipped file loads: 7 timers, Roshan and day/night set", err is None and len(shipped["timers"]) == 7
      and 0 < shipped["roshan"]["min"] <= shipped["roshan"]["max"] and shipped["day_night"] > 0, err)
cfg, err = dota.load_timers()
check("the tests' file loads", err is None and len(cfg["timers"]) == 7 and cfg["roshan"] == {"min": 480, "max": 660, "aegis": 300}
      and cfg["day_night"] == 300, err)
T = {t["label"]: t for t in cfg["timers"]}


def nxt(label, c):
    return dota.next_at(T[label], c)


check("stack: x:53 (1 s before, at, 1 s after)", nxt("Stack", 112) == ("Stack", 113) and nxt("Stack", 113) == ("Stack", 113)
      and nxt("Stack", 114) == ("Stack", 173) and nxt("Stack", 3593) == ("Stack", 3593))
check("stack: before the first spawn it points at 1:53", nxt("Stack", -60) == ("Stack", 113))
check("power runes: 6:00 then every 2:00", nxt("Power", 359) == ("Power", 360) and nxt("Power", 360) == ("Power", 360)
      and nxt("Power", 361) == ("Power", 480))
check("bounty: 0:00 then every 3:00, also in pre-game", nxt("Bounty", -75) == ("Bounty", 0) and nxt("Bounty", 1) == ("Bounty", 180)
      and nxt("Bounty", 180) == ("Bounty", 180))
check("wisdom: 7:00, 14:00", nxt("Wisdom", 420) == ("Wisdom", 420) and nxt("Wisdom", 421) == ("Wisdom", 840))
check("lotus: every 3:00 from 3:00", nxt("Lotus", 0) == ("Lotus", 180) and nxt("Lotus", 181) == ("Lotus", 360))
check("neutral tiers by name, none after T5", nxt("Neutral", 299) == ("Neutral T1", 300) and nxt("Neutral", 301) == ("Neutral T2", 900)
      and nxt("Neutral", 3600) == ("Neutral T5", 3600) and nxt("Neutral", 3601) is None)
check("tormentor: once", nxt("Tormentor", 1200) == ("Tormentor", 1200) and nxt("Tormentor", 1201) is None)
check("first/every/last", dota.next_at({"label": "W", "first": 120, "every": 120, "last": 240}, 241) is None
      and dota.next_at({"label": "W", "first": 120, "every": 120, "last": 240}, 121) == ("W", 240))
bad = os.path.join(TMP, "bad.toml")
open(bad, "w").write("patch = \"x\"\n[[timer]]\nlabel = \"Power\"\n")  # no `first`
events.clear()
d0 = new(timers_file=bad)
check("a broken file: no timers, Roshan defaults, a journal line", d0.cfg["timers"] == [] and d0.cfg["roshan"] == dota.ROSH_DEFAULT
      and any(e.startswith("dota timers: ") and "map timers off" in e for e in events), events)

print("3. payload replays")
events.clear()
g = new()
g.post(post(clock=130), 0.0)
d = g.snapshot(0.0)
check("early game 2:10: clock, state, day until 5:00", d["c"] == 130 and d["st"] == "game" and d["p"] == 0 and d["dn"] == [1, 300], d)
check("early game: the timers in the file's order", d["t"] == [["Power", 360], ["Bounty", 180], ["Wisdom", 420], ["Lotus", 180],
                                                              ["Stack", 173], ["Neutral T1", 300], ["Tormentor", 1200]], d["t"])
check("early game: Roshan up (never seen dead), no Aegis", d["ro"] == [dota.ROSH_UP] and "ae" not in d)
check("stats: K/D/A, GPM/XPM, net worth", d["k"] == [7, 2, 11] and d["g"] == [512, 604] and d["nw"] == 12400, d)
check("nothing the live view does not show: no hero, HP, mana, abilities, items, buyback, LH/DN, damage, healing",
      not set(d) & {"hn", "lv", "hp", "mp", "rsp", "bb", "ab", "it", "lh", "hd", "hh"}, sorted(d))
g.post(post(clock=1201), 0.5)
t_ = g.snapshot(0.5)["t"]
check("fixed slots: every timer in the toml's order, null once none is coming (Tormentor after 20:00)",
      [x[0] for x in t_] == ["Power", "Bounty", "Wisdom", "Lotus", "Stack", "Neutral T3", "Tormentor"]
      and t_[6] == ["Tormentor", None], t_)
g.post(post(clock=3700), 0.6)
check("... and Neutral after its last tier, under its plain label", g.snapshot(0.6)["t"][5] == ["Neutral", None])
g.post(post(clock=130), 0.7)
check("journal: dota connected, what the match's posts hold, and their player/hero keys", events[:2] == [
    "dota connected", "dota match 8000000001: roshan_state absent, events absent, hero npc_dota_hero_antimage"]
      and events[2].startswith("dota match 8000000001 keys: player accountid,activity,assists,commands_issued,deaths,denies,")
      and "hero_damage,hero_healing," in events[2] and "; hero aghanims_scepter," in events[2], events)
g.post(post(clock=131), 1.0)
check("... once per match", len([e for e in events if " keys: " in e]) == 1)
q = post(clock=130, damage=False)
g2 = new()
g2.post(q, 0)
check("a player block without damage fields: none sent", not set(g2.snapshot(0)) & {"hd", "hh"})
gp = new()
gp.post(post(clock=-75, state="DOTA_GAMERULES_STATE_PRE_GAME"), 0)
s_ = gp.snapshot(0)
check("pre-game -1:15: bounty at 0:00, day until 5:00", s_["st"] == "pre" and s_["c"] == -75 and ["Bounty", 0] in s_["t"]
      and s_["dn"] == [1, 300], s_)

# Mid game: a Roshan kill and an Aegis pickup arrive as events (game_time = clock + 90).
evs = [{"game_time": 1400 + PREGAME, "event_type": "roshan_killed", "killed_by_team": "radiant", "killer_player_id": 3},
       {"game_time": 1404 + PREGAME, "event_type": "aegis_picked_up", "player_id": 3, "snatched": False}]
events.clear()
g = new()
g.post(post(clock=1410, ev=evs), 0.0)
g.post(post(clock=1411, ev=evs), 1.0)
d = g.snapshot(1.0)
check("mid game: Roshan window from the kill event, 8:00-11:00 after it", d["ro"] == [dota.ROSH_EVENT, 1880, 2060], d["ro"])
check("mid game: Aegis 5:00 after the pickup", d["ae"] == 1704)
check("each event journalled once though posts repeat it", [e for e in events if "roshan killed" in e or "aegis picked" in e] == [
    "dota roshan killed at 23:20 (event): respawn 31:20-34:20", "dota aegis picked up at 23:24 (event): expires 28:24"], events)
check("each event type's fields journalled once", [e for e in events if e.startswith("dota event ")] == [
    "dota event roshan_killed: fields event_type,game_time,killed_by_team,killer_player_id",
    "dota event aegis_picked_up: fields event_type,game_time,player_id,snatched"], events)
g.post(post(clock=1705, ev=evs), 2.0)
check("the Aegis is gone after it expires", "ae" not in g.snapshot(2.0))
g.post(post(clock=2061, ev=evs), 3.0)
check("after the window: up", g.snapshot(3.0)["ro"] == [dota.ROSH_UP])
evs2 = evs + [{"game_time": 2100 + PREGAME, "event_type": "aegis_picked_up", "player_id": 7},
              {"game_time": 2101 + PREGAME, "event_type": "aegis_denied", "player_id": 8}]
g.post(post(clock=2102, ev=evs2), 4.0)
check("aegis_denied: no Aegis", "ae" not in g.snapshot(4.0))

# The game's own Roshan state, if a player gets it (live 14.11.2026: a player does not).
g = new()
g.post(post(clock=1500, roshan=("respawn_base", 200)), 0.0)
check("roshan_state respawn_base 200 s: earliest 28:20, latest 3:00 later", g.snapshot(0.0)["ro"] == [dota.ROSH_GAME, 1700, 1880])
g.post(post(clock=1501, roshan=("respawn_base", 198)), 1.0)
check("... a second later, rounding does not move it", g.snapshot(1.0)["ro"] == [dota.ROSH_GAME, 1700, 1880])
g.post(post(clock=1750, roshan=("respawn_variable", 125)), 2.0)
check("respawn_variable 125 s: up to 31:15 (assumed: until the latest)", g.snapshot(2.0)["ro"] == [dota.ROSH_GAME, 1695, 1875])
g.post(post(clock=1880, roshan=("alive", 0)), 3.0)
g.command("rosh", 3.0)
check("alive from the game wins over a tap", g.snapshot(3.0)["ro"] == [dota.ROSH_ALIVE])

# The panel's tap.
events.clear()
g = new()
g.post(post(clock=1500), 0.0)
g.command("rosh", 0.4)
d = g.snapshot(0.4)
check("tap: window from now, Aegis from now", d["ro"] == [dota.ROSH_TAP, 1980, 2160] and d["ae"] == 1800, d)
g.command("rosh", 5.0)
d = g.snapshot(5.0)
check("a second tap while it runs clears it (and its Aegis)", d["ro"] == [dota.ROSH_UP] and "ae" not in d)
check("taps journalled", [e for e in events if "tap" in e] == ["dota roshan killed at 25:00 (tap): respawn 33:00-36:00",
                                                             "dota roshan: tap cleared at 25:05"], events)
g.command("rosh", 6.0)
g.post(post(clock=2167), 7.0)
check("a tapped window that is over: up, and a tap starts a new one", g.snapshot(7.0)["ro"] == [dota.ROSH_UP]
      and (g.command("rosh", 7.0) or g.snapshot(7.0)["ro"][0] == dota.ROSH_TAP))
g2 = new()
g2.command("rosh", 0)
check("a tap with no match does nothing", g2.snapshot(0) == {})

print("3a. day/night learned from the posts (Turbo's length is not documented)")
events.clear()
dn = new()
for c in (5, 60, 149):
    dn.post(post(clock=c, daytime=True, match="8000000201"), 0.0)
check("before any switch: the file's length", dn.snapshot(0.0)["dn"] == [1, 300], dn.snapshot(0.0)["dn"])
dn.post(post(clock=151, daytime=False, match="8000000201"), 0.1)
check("seen from the start: night at 2:31 -> 150 s, the next switch at 5:00", dn.snapshot(0.1)["dn"] == [0, 300]
      and "dota day/night: night at 2:31, so 150 s each (the file says 300)" in events,
      (dn.snapshot(0.1)["dn"], events))
dn.post(post(clock=301, daytime=True, match="8000000201"), 0.2)
check("... day at 5:01, the next switch at 7:30, journaled once", dn.snapshot(0.2)["dn"] == [1, 450]
      and len([e for e in events if "day/night" in e]) == 1, (dn.snapshot(0.2)["dn"], events))
dn.post(post(clock=10, daytime=True, match="8000000202"), 0.3)
check("a new match: the file's length again", dn.snapshot(0.3)["dn"] == [1, 300], dn.snapshot(0.3)["dn"])
events.clear()
late = new()
late.post(post(clock=200, daytime=False, match="8000000203"), 0.0)
late.post(post(clock=301, daytime=True, match="8000000203"), 0.1)
check("joined at night: one switch is not enough", late.snapshot(0.1)["dn"] == [1, 600]
      and not any("day/night" in e for e in events), (late.snapshot(0.1)["dn"], events))
late.post(post(clock=452, daytime=False, match="8000000203"), 0.2)
check("... two switches 2:31 apart: 150 s", late.snapshot(0.2)["dn"] == [0, 600]
      and any("so 150 s each" in e for e in events), (late.snapshot(0.2)["dn"], events))
ns = new()
ns.post(post(clock=5, daytime=True, match="8000000204"), 0.0)
q = post(clock=100, daytime=False, match="8000000204")
q["map"]["nightstalker_night"] = True
ns.post(q, 0.1)
ns.post(post(clock=110, daytime=True, match="8000000204"), 0.2)
check("Nightstalker's night teaches nothing", ns.dn_period is None and ns.snapshot(0.2)["dn"] == [1, 300], ns.dn_period)

print("3b. missing blocks")
g = new()
g.post(post(player=False), 0)
d = g.snapshot(0)
check("no player: map, timers and Roshan only", "t" in d and "ro" in d and not set(d) & {"k", "g", "nw"})
p = post()
del p["map"]["clock_time"]
g.post(p, 0)
check("no clock: only the game state", g.snapshot(0) == {"st": "game"})
g = new()
g.post({"provider": {"appid": 570}, "player": {}, "draft": {}, "auth": {"token": dota.DOTA_TOKEN}}, 0)
check("in the menu (no map): D{}", g.snapshot(0) == {} and g.line(0) == "D{}")
spect = post(hero=False, items=False, abilities=False, player=False)
spect["player"] = {"team2": {"player0": {"kills": 1}}}
spect["hero"] = {"team2": {"player0": {"name": "npc_dota_hero_axe"}}}
g.post(spect, 1)
d = g.snapshot(1)
check("a spectator's payload: map timers, no stats", "t" in d and "k" not in d, d)
g.post(post(clock=30, state="DOTA_GAMERULES_STATE_HERO_SELECTION", hero=False, items=False, abilities=False), 2)
d = g.snapshot(2)
check("hero selection: no timers or Roshan", d["st"] == "pick" and "t" not in d and "ro" not in d)
g.post(post(clock=2900, state="DOTA_GAMERULES_STATE_POST_GAME"), 3)
d = g.snapshot(3)
check("post game: stats, no timers", d["st"] == "post" and "t" not in d and d["k"] == [7, 2, 11])
g.post({"provider": {"appid": 570}, "auth": {"token": dota.DOTA_TOKEN},
        "map": {"clock_time": "x", "game_state": 5, "daytime": "yes"}, "hero": {"name": 3}, "items": [1],
        "abilities": {"ability0": "x"}, "player": {"kills": "x", "hero_damage": "a lot"},
        "events": [1, None, {"event_type": "roshan_killed"}]}, 4)
check("junk values: no crash", g.snapshot(4) == {"st": "game"})

print("3c. posts without a map in the middle of a match (live, 14.11.2026: 'Dota 2, not in a match' while playing)")
events.clear()
got = []
g = new(ended=lambda game, m: got.append(m))
mapless = {"provider": {"appid": 570}, "player": {}, "auth": {"token": dota.DOTA_TOKEN}}
g.post(post(clock=610), 0.0)
first = g.line(0.0)
lines = []
for i in range(1, 10):  # a map-less post between every two in-match ones
    g.post(mapless, i - 0.5)
    lines.append(g.line(i - 0.5))
    g.post(post(clock=610 + i), float(i))
    lines.append(g.line(float(i)))
d = g.snapshot(9.5)
check("interleaved map-less posts: the match view stays, no line from them (the clock runs on the panel)",
      first and d["st"] == "game" and d["c"] == 619 and lines == [None] * 18, lines)
check("... and the match is not ended", got == [] and not any(e.startswith("last match") for e in events))
check("the keys of a map-less post, journalled once", events.count(
    "dota post without map: keys auth,player,provider (in a match: kept)") == 1, events)
for t in (10.0, 15.0, 20.0, 23.9):
    g.post(mapless, t)
check("only map-less posts for 14.9 s: still the match", g.snapshot(23.9)["st"] == "game" and g.line(23.9) is None)
g.tick(24.1)  # 15.1 s since the last post with a map (9.0)
check("15 s with no post with a map, the latest without one: the menu", g.snapshot(24.1) == {} and g.line(24.1) == "D{}")
check("... the match counted as left, journalled", [m.get("r") for m in got] == ["left"]
      and "dota back in the menu (no post with a map for 15 s)" in events, events[-3:])
g.post(post(clock=640), 25.0)
check("a post with a map again: the match", g.snapshot(25.0)["c"] == 640)
g3 = new()
g3.post(mapless, 0.0)
g3.post(post(clock=0, state="DOTA_GAMERULES_STATE_POST_GAME"), 1.0)
g3.post(mapless, 2.0)
check("a map-less post in post-game: post-game kept", g3.snapshot(2.0)["st"] == "post")

print("4. D lines")
g = new()
g.post(post(clock=610), 100.0)
l1 = g.line(100.0)
check("the first line goes out", l1 is not None and l1.startswith("D{") and json.loads(l1[1:])["c"] == 610)
g.post(post(clock=611), 101.0)
check("a post where only the clock moved: nothing (the panel runs its own)", g.line(101.0) is None)
g.post(post(clock=612, kills=8), 102.0)
check("a kill: a line", g.line(102.0) is not None)
g.post(post(clock=612, kills=9), 102.2)
check("another change 0.2 s later: held back", g.line(102.2) is None and abs(g.deadline() - 102.5) < 1e-9)
check("... and sent at the deadline", (lambda ln: ln and json.loads(ln[1:])["k"] == [9, 2, 11])(g.line(102.5)))
check("nothing new: no line, no deadline", g.line(103.0) is None and g.deadline() is None)
g.post(post(clock=614, kills=9, paused=True), 104.0)
ln = g.line(104.0)
check("paused: a line with p 1", ln and json.loads(ln[1:])["p"] == 1)
g.post(post(clock=614, kills=9, paused=True), 120.0)
check("paused for 16 s: the clock stays, no line", g.line(120.0) is None)
g.post(post(clock=614, kills=9), 121.0)
ln = g.line(121.0)
check("unpaused: a line", ln and json.loads(ln[1:])["p"] == 0)
g.post(post(clock=618, kills=9), 122.0)
ln = g.line(122.0)
check("the clock jumped 3 s ahead of the panel's: a line re-syncs it", ln and json.loads(ln[1:])["c"] == 618)
g.post(post(clock=619, kills=9, roshan=("respawn_base", 200)), 123.0)
check("Roshan's window starting: a line", g.line(123.0) is not None)
g.post(post(clock=620, kills=9, roshan=("respawn_base", 200)), 124.0)  # GSI's rounding: ends 1 s later
check("the same window rounded a second the other way: nothing", g.line(124.0) is None)
g.resync()
check("after the panel's READY: a line whatever changed", g.line(124.1) is not None)
wide = {"st": "game", "c": -99999, "p": 1, "dn": [0, 99999], "t": [["W" * 15, 99999]] * 8, "ro": [4, 99999, 99999],
        "ae": 99999, "k": [999, 999, 999], "g": [99999, 99999], "nw": 999999}
text = dota.fit(wide)
check("the widest possible D line fits whole", text == json.dumps(wide, separators=(",", ":")) and len(text) <= dota.D_MAX,
      len(text))
text = dota.fit(wide, limit=250)
kept = json.loads(text)
check("forced over a limit: net worth, GPM/XPM, then timers from the end",
      len(text) <= 250 and not set(kept) & {"nw", "g"} and "k" in kept and len(kept["t"]) < 8, text)
print("  D line sizes: mid game %d bytes, the widest %d" % (len(l1), len(dota.fit(wide))))

print("5. routing between CS2 and Dota")
events.clear()
gsi = dash.Gsi(port=0, cal_file=os.path.join(TMP, "cal.json"))
check("nothing posting: G none", gsi.game_line() == "G none")
cs2 = {"provider": {"name": "Counter-Strike: Global Offensive", "appid": 730}, "auth": {"token": dash.GSI_TOKEN},
       "map": {"mode": "competitive", "name": "de_mirage", "phase": "live", "round": 3}, "round": {"phase": "live"}}
check("a CS2 post: CS2's", gsi.post(cs2, 10.0) is True and gsi.game_line() == "G cs2 de_mirage" and gsi.dota.alive is False)
check("a Dota post: Dota's", gsi.post(post(clock=600), 11.0) is True and gsi.dota.alive and gsi.game_line() == "G dota")
check("CS2's bomb state untouched by Dota posts", gsi.planted_at is None and gsi.take(11.0) == [])
check("a Dota post with CS2's token: refused", gsi.post(post(token=dash.GSI_TOKEN), 12.0) is False)
check("a CS2 post with Dota's token: refused", gsi.post(dict(cs2, auth={"token": dota.DOTA_TOKEN}), 12.0) is False)
nopro = {k: v for k, v in cs2.items() if k != "provider"}
nopro["map"] = dict(cs2["map"], name="workshop/123456/de_cache")
check("no provider: CS2's, as before Dota; a workshop map by its last part",
      gsi.post(nopro, 13.0) is True and gsi.map_name == "de_cache")
gsi.post(cs2, 13.5)
gsi.tick(44.0)  # CS2 last posted at 13.5, Dota at 11.0: both gone 30 s on
check("both silent 30 s: G none, journalled", gsi.game_line() == "G none" and "dota gone" in events and "cs2 gone" in events,
      gsi.game_line())
gsi.post(post(), 50.0)
gsi.post(cs2, 51.0)
check("both running: the one that connected last", gsi.game_line() == "G cs2 de_mirage")
gsi.post(dict(cs2, map=None), 52.0)
check("CS2 in its menu: G cs2 without a map", gsi.game_line() == "G cs2")
gsi.tick(83.0)
check("both silent again: G none", gsi.game_line() == "G none")
check("dota bad token journalled once a minute", events.count("dota bad token") == 1)

gsi = dash.Gsi(port=0, cal_file=os.path.join(TMP, "cal2.json"))
gsi.start()
if gsi.port in (0, LIVE_GSI_PORT):
    print("FATAL: the test listener is on port %d; aborting" % gsi.port, flush=True)
    os._exit(98)


def http_post(body):
    req = urllib.request.Request("http://127.0.0.1:%d/" % gsi.port, data=json.dumps(body).encode(),
                                 headers={"Content-Type": "application/json"})
    try:
        return urllib.request.urlopen(req, timeout=2).status
    except urllib.error.HTTPError as e:
        return e.code


status = http_post(post(clock=700))
woke = select.select([gsi.rfd], [], [], 1)[0]
check("over HTTP: a Dota post is 200 and wakes the session", status == 200 and bool(woke))
check("... G dota and its D line", gsi.game_line() == "G dota" and (gsi.dota.line(time.monotonic()) or "").startswith("D{\"st\":\"game\""))
check("over HTTP: Dota with a wrong token is 403", http_post(post(token="nope")) == 403)
check("over HTTP: a CS2 post still works", http_post(cs2) == 200 and gsi.game_line() == "G cs2 de_mirage")

print("6. the cfg file")
cfg_text = open(os.path.join(HERE, "gamestate_integration_esp32dash_dota.cfg")).read()
kv = dict(re.findall(r'^\s*"(\w+)"\s+"([^"]*)"', cfg_text, re.M))
check("uri = the shared listener's port", kv.get("uri") == "http://127.0.0.1:%d/" % LIVE_GSI_PORT, kv.get("uri"))
check("token = DOTA_TOKEN", kv.get("token") == dota.DOTA_TOKEN)
check("heartbeat = DOTA_HEARTBEAT", float(kv.get("heartbeat", 0)) == dota.DOTA_HEARTBEAT)
check("throttle 0.5 (= D_EVERY)", float(kv.get("throttle", 0)) == dota.D_EVERY)
check("data: provider, map, player, hero, abilities, items, events",
      [k for k in ("provider", "map", "player", "hero", "abilities", "items", "events", "buildings", "draft", "wearables")
       if kv.get(k) == "1"] == ["provider", "map", "player", "hero", "abilities", "items", "events"])

print("7. the last match")
WALL = [1794600000.0]  # Sun 15.11.2026 00:20 UTC; wall-clock time for the Dota tracker
AT_RE = re.compile(r"^\d\d\.\d\d\.\d{4} \d\d:\d\d$")


def dota_match(g, t0, end_state="DOTA_GAMERULES_STATE_POST_GAME", win="radiant", match="7000000001", team="radiant"):
    """pick, pre-game, the game to 40:12, then end_state; returns the time after it."""
    seq = [(-1, "DOTA_GAMERULES_STATE_HERO_SELECTION"), (-60, "DOTA_GAMERULES_STATE_PRE_GAME"),
           (0, "DOTA_GAMERULES_STATE_GAME_IN_PROGRESS"), (1200, "DOTA_GAMERULES_STATE_GAME_IN_PROGRESS"),
           (2412, "DOTA_GAMERULES_STATE_GAME_IN_PROGRESS")]
    t = t0
    for clock, st in seq:
        q = post(clock=clock, state=st, match=match)
        q["player"]["team_name"] = team
        g.post(q, t)
        t += 1
    if end_state:
        q = post(clock=2412, state=end_state, match=match)
        q["player"]["team_name"] = team
        q["map"]["win_team"] = win
        g.post(q, t)
        g.post(q, t + 1)  # the post-game screen posts on: once only
    return t + 2


got = []
events.clear()
g = new(ended=lambda game, m: got.append((game, m)), wall=lambda: WALL[0])
dota_match(g, 0)
check("Dota: post-game with our team's win -> one summary", len(got) == 1 and got[0][0] == "dota", got)
m = got[0][1]
check("... hero, win, K/D/A, GPM/XPM, LH/DN, net worth, the duration 40:12, the end time",
      m["n"] == "Anti-Mage" and m["r"] == "win" and m["k"] == [7, 2, 11] and m["x"] == [512, 604]
      and m["lh"] == [143, 12] and m["nw"] == 12400 and m["d"] == 2412 and AT_RE.match(m["at"])
      and m["at"] == time.strftime("%d.%m.%Y %H:%M", time.localtime(WALL[0])), m)
check("... journalled", any(e.startswith("last match: dota 7000000001 as Anti-Mage, win, 40:12") for e in events), events)
got.clear()
dota_match(g, 100, win="dire", match="7000000002")
check("the other team won: loss", got and got[-1][1]["r"] == "loss", got)
got.clear()
dota_match(g, 200, win="none", match="7000000003", team="spectator")
check("post-game with no team or winner known: no result", got and "r" not in got[-1][1], got)
got.clear()
t = dota_match(g, 300, end_state=None, match="7000000004")
WALL[0] += 600
g.post({"provider": {"appid": 570}, "player": {}, "auth": {"token": dota.DOTA_TOKEN}}, t)
check("back to the menu mid-match: not yet (a map-less post may be a stray one)", got == [], got)
g.tick(t + dota.MAPLESS_GRACE + 0.1)
check("... 15 s on, still no post with a map: left, ended at the menu post", got and got[-1][1]["r"] == "left"
      and got[-1][1]["d"] == 2412 and got[-1][1]["at"] == time.strftime("%d.%m.%Y %H:%M", time.localtime(WALL[0])), got)
got.clear()
t = dota_match(g, 400, end_state=None, match="7000000005")
last_wall = WALL[0]
WALL[0] += 3600
g.tick(t + 40)
check("Dota quits mid-match: left, ended at its last post", got and got[-1][1]["r"] == "left"
      and got[-1][1]["at"] == time.strftime("%d.%m.%Y %H:%M", time.localtime(last_wall)), got)
got.clear()
t = dota_match(g, 500, end_state=None, match="7000000006")
g.post(post(clock=-80, state="DOTA_GAMERULES_STATE_PRE_GAME", match="7000000007"), t)
check("another match before this one ended: left", [m["r"] for _, m in got] == ["left"], got)
got.clear()
g2 = new(ended=lambda game, m: got.append(m))
g2.post(post(clock=-1, state="DOTA_GAMERULES_STATE_HERO_SELECTION", match="8"), 0)
g2.post({"provider": {"appid": 570}, "player": {}, "auth": {"token": dota.DOTA_TOKEN}}, 1)
g2.post(post(clock=2000, state="DOTA_GAMERULES_STATE_POST_GAME", match="9"), 2)
g2.tick(100)
check("only picked, or joined after the end: nothing", got == [], got)

# CS2: the tracker in esp32dash.py's Gsi.
ME, MATE = "76561190000000001", "76561190000000002"


def cs2(phase="live", ct=0, t_=0, steamid=ME, team="CT", stats=(0, 0, 0, 0), name="de_mirage", mode="competitive",
        menu=False):
    q = {"provider": {"name": "Counter-Strike: Global Offensive", "appid": 730, "steamid": ME, "timestamp": 1},
         "auth": {"token": dash.GSI_TOKEN}}
    if not menu:
        q["map"] = {"mode": mode, "name": name, "phase": phase, "round": ct + t_,
                    "team_ct": {"score": ct}, "team_t": {"score": t_}}
        q["round"] = {"phase": "live"}
        q["player"] = {"steamid": steamid, "name": "x", "team": team, "activity": "playing",
                       "match_stats": dict(zip(("kills", "deaths", "assists", "mvps"), stats))}
    return q


class Beats:
    """Posts to a Gsi with CS2's 10 s heartbeat in between, as the game does: post(payload, t) repeats the previous
    payload every 10 s up to t first."""

    def __init__(self, gsi):
        self.gsi, self.last, self.t = gsi, None, None

    def post(self, q, t):
        while self.last is not None and t - self.t > 10:
            self.t += 10
            self.gsi.post(self.last, self.t)
        self.last, self.t = q, t
        return self.gsi.post(q, t)


mf = os.path.join(TMP, "matches-cs2.json")
events.clear()
gsi = dash.Gsi(port=0, cal_file=os.path.join(TMP, "c1.json"), match_file=mf)
beat = Beats(gsi)
check("before any match: L with none", gsi.matches.line() == 'L{"m":[]}')
beat.post(cs2(phase="warmup"), 0)
beat.post(cs2(phase="live"), 60)
beat.post(cs2(phase="live", ct=7, t_=5, stats=(12, 8, 3, 2)), 1000)
beat.post(cs2(phase="live", ct=8, t_=5, steamid=MATE, team="T", stats=(30, 1, 0, 9)), 1100)  # dead: watching a mate
beat.post(cs2(phase="gameover", ct=13, t_=9, stats=(21, 15, 4, 3)), 2770)
beat.post(cs2(phase="gameover", ct=13, t_=9, stats=(21, 15, 4, 3)), 2775)
m = gsi.matches.last.get("cs2", {})
check("CS2: gameover, our side CT 13:9 -> win; map, mode, K/D/A, MVPs, duration from the first live post",
      m.get("n") == "de_mirage" and m.get("mo") == "Competitive" and m.get("sc") == [13, 9] and m.get("r") == "win"
      and m.get("k") == [21, 15, 4] and m.get("mvp") == 3 and m.get("d") == 2710 and AT_RE.match(m.get("at", "")), m)
check("a spectated teammate's stats never count", gsi.cs2_match["k"] == [21, 15, 4])
check("journalled once", [e for e in events if e.startswith("last match: cs2")] == ["last match: cs2 on de_mirage, win, 45:10"], events)
beat.post(cs2(phase="warmup", name="de_mirage", mode="scrimcomp2v2"), 2900)  # a new match on the same map
beat.post(cs2(phase="live", name="de_mirage", mode="scrimcomp2v2", team="T"), 2960)
beat.post(cs2(phase="gameover", ct=9, t_=7, name="de_mirage", mode="scrimcomp2v2", team="T", stats=(5, 9, 1, 0)), 3900)
m = gsi.matches.last["cs2"]
check("the next match on the same map: Wingman, our side T 7:9 -> loss", m["mo"] == "Wingman" and m["sc"] == [7, 9]
      and m["r"] == "loss", m)
beat.post(cs2(phase="live", name="de_nuke"), 4000)
beat.post(cs2(phase="live", name="de_nuke", ct=3, t_=3), 4500)
beat.post(cs2(menu=True), 4600)
m = gsi.matches.last["cs2"]
check("to the menu mid-match: left, the score kept", m["n"] == "de_nuke" and m["r"] == "left" and m["sc"] == [3, 3]
      and m["d"] == 600, m)
beat.post(cs2(phase="live", name="de_inferno"), 5000)
beat.post(cs2(phase="live", name="de_anubis"), 5100)
check("another map mid-match: left", gsi.matches.last["cs2"]["n"] == "de_inferno" and gsi.matches.last["cs2"]["r"] == "left")
beat.post(cs2(phase="live", name="de_anubis"), 5200)
gsi.tick(5231)
beat.last = None  # it quit: no heartbeats
m = gsi.matches.last["cs2"]
check("CS2 quits mid-match: left, the duration to its last post", m["n"] == "de_anubis" and m["r"] == "left"
      and m["d"] == 100 and gsi.game_line() == "G none", m)
gsi.post(cs2(phase="warmup", name="de_vertigo"), 6000)
beat.last, beat.t = cs2(phase="warmup", name="de_vertigo"), 6000
beat.post(cs2(menu=True), 6100)
check("warmup only: not a match", gsi.matches.last["cs2"]["n"] == "de_anubis")
beat.post(cs2(phase="live", name="de_ancient", steamid=MATE), 6200)
beat.post(cs2(phase="gameover", name="de_ancient", ct=13, t_=11, steamid=MATE), 7000)
m = gsi.matches.last["cs2"]
check("no player block of our own (an old cfg, or always spectating): score CT first, no result",
      m["n"] == "de_ancient" and m["sc"] == [13, 11] and "r" not in m and "k" not in m, m)

# Dota through the Gsi too, and the file.
beat.post(cs2(menu=True), 7010)
gsi.post(post(clock=0, match="55"), 8000)
gsi.post(post(clock=1800, match="55"), 8001)
q = post(clock=1800, state="DOTA_GAMERULES_STATE_POST_GAME", match="55")
q["map"]["win_team"] = "radiant"
q["player"]["team_name"] = "radiant"
gsi.post(q, 8002)
ln = gsi.matches.line()
lm = json.loads(ln[1:])["m"]
check("L: both games, the newest first (Dota)", [x["g"] for x in lm] == ["dota", "cs2"] and "t" not in lm[0], ln)
saved = json.load(open(mf))
check("saved to the file at once", set(saved) == {"cs2", "dota"} and saved["dota"]["r"] == "win")
gsi2 = dash.Gsi(port=0, cal_file=os.path.join(TMP, "c2.json"), match_file=mf)
check("a daemon restart: the same L line from the file", gsi2.matches.line() == ln)
open(mf, "w").write("{nope")
check("a broken file: no matches, no crash", dash.Gsi(port=0, match_file=mf).matches.line() == 'L{"m":[]}')
wide = dash.Matches(os.path.join(TMP, "wide.json"))
wide.put("dota", {"g": "dota", "n": "W" * 23, "r": "unfinished", "k": [999, 999, 999], "x": [9999, 9999],
                  "lh": [9999, 999], "nw": 999999, "d": 99999, "at": "31.12.2026 23:59", "t": 2})
wide.put("cs2", {"g": "cs2", "n": "W" * 31, "mo": "Arms Race", "sc": [99, 99], "r": "draw", "k": [999, 999, 999],
                 "mvp": 999, "d": 99999, "at": "31.12.2026 23:58", "t": 1})
check("the widest L line stays far under 1023 bytes", len(wide.line()) - 1 < 400, len(wide.line()))
print("  L line sizes: %d bytes with both games, %d at their widest" % (len(ln), len(wide.line())))

print("7b. the last match of the running client's session only")
mf2 = os.path.join(TMP, "matches-session.json")
gs = dash.Gsi(port=0, cal_file=os.path.join(TMP, "s1.json"), match_file=mf2)
gs.matches.put("cs2", {"g": "cs2", "n": "de_old", "r": "win", "t": time.time() - 3600})  # from an earlier session
gs.matches.put("dota", {"g": "dota", "n": "Io", "r": "loss", "t": time.time() - 3600})
gs.started = gs.dota.started = 0.0  # the daemon started at 0 on this test's clock
check("no client running: no matches in L", gs.matches_line() == 'L{"m":[]}')
gs.post(cs2(menu=True), 5.0)  # CS2 was already posting when the daemon started: its session began earlier
check("a client already running at the daemon's start keeps its persisted last match (a daemon restart)",
      json.loads(gs.matches_line()[1:])["m"] == [{"g": "cs2", "n": "de_old", "r": "win"}], gs.matches_line())
gs.tick(40.0)
gs.post(cs2(menu=True), 100.0)  # CS2 started again later: a new session
check("a client started after the daemon: no match yet in this session (CS2: in menu)", gs.matches_line() == 'L{"m":[]}',
      gs.matches_line())
b2 = Beats(gs)
b2.post(cs2(menu=True), 100.0)
b2.post(cs2(phase="live", name="de_inferno"), 110.0)
b2.post(cs2(phase="gameover", name="de_inferno", ct=13, t_=4), 900.0)
check("... a match finished in it: shown", [m["n"] for m in json.loads(gs.matches_line()[1:])["m"]] == ["de_inferno"])
gs.post(post(clock=0), 901.0)  # Dota starts too (later): its old match is from an earlier session
check("each game's session separately: Dota's old match stays out", [m["g"] for m in json.loads(gs.matches_line()[1:])["m"]]
      == ["cs2"], gs.matches_line())

print("8. the CS2 view (C line)")


def cs2v(phase="live", rnd=3, ct=2, t_=1, loss=(0, 2), steamid=ME, team="CT", stats=(3, 2, 1, 1, 9), rk=0, rhs=0,
         mode="competitive", series=None, won=(0, 0)):
    q = cs2(phase=phase, ct=ct, t_=t_, steamid=steamid, team=team, stats=stats[:4], mode=mode)
    q["map"]["round"] = rnd
    q["map"]["team_ct"].update({"consecutive_round_losses": loss[0], "matches_won_this_series": won[0]})
    q["map"]["team_t"].update({"consecutive_round_losses": loss[1], "matches_won_this_series": won[1]})
    if series is not None:
        q["map"]["num_matches_to_win_series"] = series
    q["player"]["match_stats"]["score"] = stats[4]
    q["player"]["state"] = {"health": 100, "round_kills": rk, "round_killhs": rhs}
    return q


def cview(**kw):
    g_ = dash.Gsi(port=0, cal_file=os.path.join(TMP, "cv.json"), match_file=os.path.join(TMP, "cv-m.json"))
    g_.post(cs2v(phase="warmup", **kw), 0)
    g_.post(cs2v(**kw), 5)
    return g_


g = cview()
d = g.cs2_snapshot(65)
check("live: map, mode, phase, score CT first, our side, the match clock from the first live post",
      d["map"] == "de_mirage" and d["mo"] == "Competitive" and d["ph"] == "live" and d["sc"] == [2, 1] and d["side"] == "CT"
      and d["t"] == 60, d)
check("loss bonus, competitive: 1400 + 500 per loss (CT 0 losses, T 2)", d["lb"] == [1400, 2400], d.get("lb"))
check("... capped at 3400 (5 or more losses)", cview(loss=(4, 9)).cs2_snapshot(6)["lb"] == [3400, 3400])
check("wingman: 2000 + 300 per loss, up to 3200", cview(mode="scrimcomp2v2", loss=(1, 7)).cs2_snapshot(6)["lb"] == [2300, 3200])
check("casual: 2400 flat", cview(mode="casual", loss=(0, 5)).cs2_snapshot(6)["lb"] == [2400, 2400])
check("deathmatch: no loss bonus", "lb" not in cview(mode="deathmatch").cs2_snapshot(6))
check("own stats: K/D/A, MVPs, score", d["k"] == [3, 2, 1] and d["mvp"] == 1 and d["pts"] == 9 and "hs" not in d, d)
check("a best-of-3: the series [CT won, T won, to win]", cview(series=2, won=(1, 0)).cs2_snapshot(6)["ser"] == [1, 0, 2])
check("no series: none", "ser" not in d)

# Headshots across rounds: round 3 two kills (one HS), dead and watching a mate (his 4 kills, 4 HS ignored), round 4
# one HS kill, round 5 one body kill. Each round starts with our own block at round_kills 0 (alive at freezetime).
b = Beats(g)
for t, kw in ((10, dict(rk=1, rhs=1)), (20, dict(rk=2, rhs=1)), (30, dict(rk=4, rhs=4, steamid=MATE, team="CT")),
              (40, dict(rnd=4, rk=0, rhs=0)), (50, dict(rnd=4, rk=1, rhs=1)), (55, dict(rnd=5, rk=0, rhs=0)),
              (60, dict(rnd=5, rk=1, rhs=0))):
    b.post(cs2v(**kw), t)
d = g.cs2_snapshot(60)
check("headshot %: 2 of 4 own kills over three rounds; a spectated mate's never count", g.cs2_match["kills"] == 4
      and g.cs2_match["hs"] == 2 and d["hs"] == 50, (g.cs2_match["kills"], g.cs2_match["hs"], d.get("hs")))
check("a spectated mate's K/D/A and MVPs never count either", d["k"] == [3, 2, 1] and d["mvp"] == 1)
# The send rule: only on change, the match clock aside.
g = cview()
c1 = g.cs2_line(10.0)
check("the first C line", c1 and c1.startswith('C{"map":"de_mirage"') and json.loads(c1[1:])["t"] == 5)
g.post(cs2v(), 11.0)
check("a post that changes nothing: no line (the panel counts the match clock on)", g.cs2_line(11.0) is None)
g.post(cs2v(ct=3, loss=(0, 3)), 12.0)
c2 = g.cs2_line(12.0)
check("a round won: a line with the new score and loss bonus", c2 and json.loads(c2[1:])["sc"] == [3, 1]
      and json.loads(c2[1:])["lb"] == [1400, 2900])
g.post(cs2v(phase="gameover", ct=13, t_=9), 13.0)
check("gameover: C{} (the summary takes over)", g.cs2_line(13.0) == "C{}" and g.matches.last["cs2"]["pts"] == 9)
g.post(cs2(menu=True), 14.0)
check("the menu: still C{}, nothing more to send", g.cs2_snapshot(14.0) == {} and g.cs2_line(14.0) is None)
wide = cview()
wide.cs2_match.update({"map": "W" * 31, "k": [999, 999, 999], "mvp": 999, "pts": 9999, "kills": 999, "hs": 999,
                       "sc": [99, 99], "series": 9, "won": [9, 9]})
check("the widest C line stays far under 1023 bytes", len(wide.cs2_line(99999.0)) < 300, wide.cs2_line(99999.0))

print("\n%s: %d failed" % ("FAILED" if fails else "all checks passed", len(fails)))
sys.exit(1 if fails else 0)
