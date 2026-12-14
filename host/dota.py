"""Dota 2 for the desk panel's gaming tab: game state integration (GSI) posts turned into `D` lines (PROTOCOL.md).

Dota posts its state as JSON to esp32dash.py's game state listener (127.0.0.1:3911, shared with CS2) per
gamestate_integration_esp32dash_dota.cfg; Gsi hands a post here when provider.appid is 570. Every time in a D line is
a game-clock second (map.clock_time), so the panel counts down on its own clock and a line is only needed when
something changes: at most one every D_EVERY, and one when the panel's running clock would be off by CLOCK_SLACK.

What a playing client gets. There is no Valve documentation for Dota's GSI; the schema below is from two maintained
libraries, antonpup/Dota2GSI (C#) and dota-gsi (Rust, whose tests hold payloads captured from the game). A spectator
gets every player's blocks keyed by team and player instead, and no local hero: then only the map timers show.
  map        clock_time, game_time, daytime, nightstalker_night, game_state, paused, matchid: in captured payloads.
             roshan_state ("alive" / "respawn_base" / "respawn_variable") and roshan_state_end_seconds: Dota2GSI's
             schema only; a player does NOT get them (live, 14.11.2026).
  player     kills, deaths, assists, last_hits, denies, gold, gpm, xpm: captured. net_worth, hero_damage, hero_healing:
             Dota2GSI's schema, hero_damage also in captured spectator payloads (assumed for a player; journalled).
             Damage received or reduced: in no schema.
  hero       name, level, alive, respawn_seconds, buyback_cost, health, mana, ...: captured. Only the name is used
             (the last match); HP, mana, abilities, items and buyback stay off the panel since 0.5.0-rc2 (owner: "I see
             them in game"), though the cfg still subscribes abilities and items.
  events     a list of {game_time, event_type, ...}: roshan_killed, aegis_picked_up, aegis_denied, courier_killed,
             tip, bounty_rune_pickup: Dota2GSI's schema; a player DOES get roshan_killed and aegis_picked_up (live,
             14.11.2026).
  posts      single posts without `map` arrive mid-match (live, 14.11.2026): they keep the match (MAPLESS_GRACE).
Roshan, best source first: map.roshan_state; a roshan_killed event; the panel's "Killed" tap (`CMD rosh`). An event or
a tap opens the respawn window [kill + min, kill + max] from dota_timers.toml, and the Aegis expiry (pickup + aegis).
The last match (0.5.0): a match that reached "game" is summed up (`ended`, esp32dash.py's Matches) when it reaches
post-game (the result from map.win_team against player.team_name, both in captured payloads), or as "left" when Dota
goes back to its menu, quits, or starts another match first.
"""
import json
import os
import re
import threading
import time
import tomllib

DOTA_APPID = 570
DOTA_TOKEN = "esp32dash-dota"   # must match the cfg's auth token; posts without it are refused
DOTA_HEARTBEAT = 10.0           # the cfg's heartbeat: Dota posts at least this often while it runs
DOTA_GONE = 3 * DOTA_HEARTBEAT  # no post for this long: Dota went away
D_EVERY = 0.5                   # s: at most one D line this often
D_MAX = 1023                    # bytes after the `D` (the panel's limit, as for S)
CLOCK_SLACK = 1.5               # s: the panel's running clock may be this far off before a D line re-syncs it
MAPLESS_GRACE = 15.0            # s: posts without `map` mid-match count as the menu only after this long without one
                                # that has it (live, 14.11.2026: single map-less posts arrive in the middle of a match)
ROUNDING = 1                    # s: an end time moving this little is GSI's whole-second rounding, not news
TIMERS_MAX = 8                  # timers in the panel's grid
LABEL_MAX = 15                  # bytes per timer label (the panel keeps 15)
HERO_MAX = 23                   # bytes of the hero's name
TIMERS_FILE = os.path.join(os.path.dirname(os.path.abspath(__file__)), "dota_timers.toml")
ROSH_DEFAULT = {"min": 480, "max": 660, "aegis": 300}
ROSH_ALIVE, ROSH_GAME, ROSH_EVENT, ROSH_TAP, ROSH_UP = 1, 2, 3, 4, 5  # D "ro"[0]; PROTOCOL.md
DROP = ("nw", "g")  # dropped in this order while a D line is too long (it cannot be), then timers from the end
STATES = {
    "DOTA_GAMERULES_STATE_INIT": "pick", "DOTA_GAMERULES_STATE_WAIT_FOR_PLAYERS_TO_LOAD": "pick",
    "DOTA_GAMERULES_STATE_WAIT_FOR_MAP_TO_LOAD": "pick", "DOTA_GAMERULES_STATE_CUSTOM_GAME_SETUP": "pick",
    "DOTA_GAMERULES_STATE_HERO_SELECTION": "pick", "DOTA_GAMERULES_STATE_STRATEGY_TIME": "pick",
    "DOTA_GAMERULES_STATE_TEAM_SHOWCASE": "pick", "DOTA_GAMERULES_STATE_PRE_GAME": "pre",
    "DOTA_GAMERULES_STATE_GAME_IN_PROGRESS": "game", "DOTA_GAMERULES_STATE_POST_GAME": "post",
    "DOTA_GAMERULES_STATE_LAST": "post", "DOTA_GAMERULES_STATE_DISCONNECT": "post",
}  # anything else: "game"

# Hero names (the last match's summary): the generic rule (readable()) turns "npc_dota_hero_crystal_maiden" into
# "Crystal Maiden"; these overrides are for internal names that differ from what the game shows.
HEROES = {
    "antimage": "Anti-Mage", "nevermore": "Shadow Fiend", "zuus": "Zeus", "windrunner": "Windranger",
    "queenofpain": "Queen of Pain", "furion": "Nature's Prophet", "magnataur": "Magnus", "rattletrap": "Clockwerk",
    "obsidian_destroyer": "Outworld Destroyer", "shredder": "Timbersaw", "skeleton_king": "Wraith King", "wisp": "Io",
    "necrolyte": "Necrophos", "life_stealer": "Lifestealer", "doom_bringer": "Doom", "abyssal_underlord": "Underlord",
    "vengefulspirit": "Vengeful Spirit", "centaur": "Centaur Warrunner", "treant": "Treant Protector",
}
SMALL_WORDS = {"of", "the", "and", "in", "on"}


def readable(name):
    """"black_king_bar" -> "Black King Bar", "keeper_of_the_light" -> "Keeper of the Light", "shadowraze1" ->
    "Shadowraze 1"."""
    out = []
    for w in (w for w in name.split("_") if w):
        m = re.fullmatch(r"([a-z]+)(\d+)", w)
        for part in (m.group(1), m.group(2)) if m else (w,):
            out.append(part if out and part in SMALL_WORDS else part[:1].upper() + part[1:])
    return " ".join(out)


def hero_label(name):
    short = name.removeprefix("npc_dota_hero_")
    return HEROES.get(short) or readable(short)


def cut(text, n):
    """At most n bytes of UTF-8, cut on a character boundary."""
    return text.encode()[:n].decode(errors="ignore")


def _int(v):
    return int(v) if isinstance(v, (int, float)) and not isinstance(v, bool) and abs(v) < 1e6 else None


def load_timers(path=None):
    """dota_timers.toml as ({patch, day_night, roshan: {min, max, aegis}, timers: [...]}, None), or, when it cannot be
    read, (no timers and the Roshan defaults, the error)."""
    path = path or TIMERS_FILE
    try:
        with open(path, "rb") as f:
            cfg = tomllib.load(f)
        timers = []
        for t in cfg.get("timer", []):
            label = str(t["label"])
            if "at" in t:
                names = [str(n) for n in t.get("names", [])]
                if names and len(names) != len(t["at"]):
                    raise ValueError("timer %s: `names` and `at` differ in length" % label)
                timers.append({"label": label, "at": sorted(int(a) for a in t["at"]), "names": names})
            else:
                timers.append({"label": label, "first": int(t["first"]), "every": int(t.get("every", 0)),
                               "last": int(t["last"]) if "last" in t else None})
        rosh = dict(ROSH_DEFAULT)
        rosh.update({k: int(v) for k, v in cfg.get("roshan", {}).items() if k in ROSH_DEFAULT})
        if not 0 < rosh["min"] <= rosh["max"] or rosh["aegis"] <= 0:
            raise ValueError("roshan: need 0 < min <= max and aegis > 0")
        return {"patch": str(cfg.get("patch", "?")), "day_night": int(cfg.get("day_night", 300)), "roshan": rosh,
                "timers": timers}, None
    except (OSError, tomllib.TOMLDecodeError, KeyError, TypeError, ValueError, AttributeError) as e:
        return {"patch": None, "day_night": 0, "roshan": dict(ROSH_DEFAULT), "timers": []}, "%s: %s" % (path, e)


def next_at(t, c):
    """(label, clock) of a timer's next occurrence at or after clock c (so at the spawn second itself, that spawn), or
    None once it has none left."""
    if "at" in t:
        for i, a in enumerate(t["at"]):
            if a >= c:
                return (t["label"] + (" " + t["names"][i] if t["names"] else ""), a)
        return None
    first, every, last = t["first"], t["every"], t["last"]
    if c <= first:
        a = first
    elif every > 0:
        a = first + -(-(c - first) // every) * every
    else:
        return None
    return None if last is not None and a > last else (t["label"], a)


def fit(d, limit=D_MAX):
    """The D JSON within `limit` bytes: the least important fields go first (DROP), then timers from the end."""
    d, drop = dict(d), list(DROP)
    text = json.dumps(d, separators=(",", ":"))
    while len(text) > limit and (drop or d.get("t")):
        if drop:
            d.pop(drop.pop(0), None)
        else:
            d["t"] = d["t"][:-1]
        text = json.dumps(d, separators=(",", ":"))
    return text


class Dota:
    """The latest Dota post and what was sent to the panel. post() and tick() run in the listener's thread, line()
    and command() in the serial session's; `wake` makes the session look at once."""

    def __init__(self, wake=None, event=None, timers_file=None, ended=None, wall=None):
        self.wake = wake or (lambda: None)
        self.event = event or (lambda msg: None)
        self.ended = ended or (lambda game, summary: None)  # a finished match's summary (Matches.put)
        self.wall = wall or time.time
        self.cur = None         # the match being played, for its summary: see _track()
        self.started = time.monotonic()  # the daemon's start (a client already posting then: its session began earlier)
        self.session = None     # wall-clock start of Dota's session (None: before the daemon started)
        self.last_wall = None   # wall-clock time of the last post
        self.lock = threading.Lock()
        self.cfg, err = load_timers(timers_file)
        if err:
            self.event("dota timers: %s; map timers off" % err)
        self.alive = False      # posts are coming (journal: "dota connected" / "dota gone")
        self.since = None       # when it connected (G: the game connected last is the one shown)
        self.last_post = None
        self.bad_token_at = None
        self.p = None           # the latest post with a map (in a match), or the latest post in the menu
        self.t_post = None      # its arrival
        self.mapless_since = None  # posts without a map since then (in a match): when the first came, else None
        self.last_mapless = None   # the latest of them
        self.keys_logged = set()   # key sets of map-less posts already journalled
        self.event_types = set()   # event types already journalled (their fields)
        self._new_match(None)
        self.rated = Rated("c", fit)  # what was sent to the panel (D lines)
        self.force = False      # send the next line whatever changed (after the panel's READY)

    def _new_match(self, match):
        self.match = match
        self.events_seen = set()
        self.rosh = None        # (kind, earliest, latest) from an event or a tap
        self.aegis = None       # (expiry clock, kind that set it)
        self.ends = {}          # end times as sent (ROUNDING)
        self.noted = False      # the journal line on what this match's posts hold
        self.dn_period = None   # the day/night length seen in this match (_daynight()); until then the toml's
        self.dn_last = None     # the last post's daytime
        self.dn_flip = None     # the clock of the last switch seen
        self.dn_from0 = None    # the first daytime came before 1:00, so the first switch seen is the first one

    def _daynight(self, mp):
        """Learns the day/night length from the posts (Turbo's is not documented): the first day -> night switch when
        the match was seen from its start, or else two switches in a row. Nightstalker's night is left out."""
        day, c = mp.get("daytime"), self._clock(mp)
        if not isinstance(day, bool) or c is None or c < 0 or mp.get("nightstalker_night"):
            return
        if self.dn_from0 is None:
            self.dn_from0 = c < 60
        if self.dn_last is not None and day != self.dn_last:
            period = c - self.dn_flip if self.dn_flip is not None else c if self.dn_from0 and not day else None
            self.dn_flip = c
            if period is not None and self.dn_period is None:
                self.dn_period = max(15, int(round(period / 15.0)) * 15)
                self.event("dota day/night: %s at %s, so %d s each (the file says %d)" % (
                    "day" if day else "night", mmss(c), self.dn_period, self.cfg["day_night"]))
        self.dn_last = day

    # ---- posts (the listener's thread) ----
    def post(self, p, now):
        """One state post from Dota. Returns False if it is not ours (wrong or no token)."""
        if not isinstance(p.get("auth"), dict) or p["auth"].get("token") != DOTA_TOKEN:
            with self.lock:
                if self.bad_token_at is None or now - self.bad_token_at >= 60:
                    self.bad_token_at = now
                    self.event("dota bad token")
            return False
        with self.lock:
            if self.alive and now - self.last_post > DOTA_GONE:
                self._gone()
            if not self.alive:
                self.alive, self.since = True, now
                self.session = None if now - self.started <= DOTA_HEARTBEAT + 1 else self.wall()
                self.event("dota connected")
            self.last_post, self.last_wall = now, self.wall()
            mp = p.get("map") if isinstance(p.get("map"), dict) else None
            if mp is None:
                self._mapless(p, now)
            else:
                self.mapless_since = None
                if str(mp.get("matchid")) != self.match:
                    self._new_match(str(mp.get("matchid")))
                self.p, self.t_post = p, now
                self._track(p, mp)
                self._events(p.get("events"), mp)
                self._note(p, mp)
                self._daynight(mp)
        self.wake()
        return True

    def _in_match(self):
        return self.p is not None and isinstance(self.p.get("map"), dict)

    def _mapless(self, p, now):
        """A post without `map`. In a match it changes nothing until MAPLESS_GRACE has passed since the last post with
        one (then it is the menu: _menu_check()); out of one, it is the menu as before."""
        keys = tuple(sorted(p))
        if keys not in self.keys_logged and len(self.keys_logged) < 20:
            self.keys_logged.add(keys)
            self.event("dota post without map: keys %s%s" % (",".join(keys), " (in a match: kept)" if self._in_match() else ""))
        if not self._in_match():
            self.p, self.t_post = p, now
            return
        if self.mapless_since is None:
            self.mapless_since = now
        self.last_mapless = p
        self._menu_check(now)

    def _menu_check(self, now):
        """In a match, only map-less posts for MAPLESS_GRACE: back in the menu. True if that happened now."""
        if self.mapless_since is None or not self._in_match() or now - self.t_post <= MAPLESS_GRACE:
            return False
        self._finish("left")
        self.cur = None
        self.p, self.t_post, self.mapless_since = self.last_mapless, now, None
        self.event("dota back in the menu (no post with a map for %.0f s)" % MAPLESS_GRACE)
        return True

    def _gone(self):
        self._finish("left")
        self.alive, self.since, self.p, self.mapless_since = False, None, None, None
        self.event("dota gone")

    # ---- the last match ----
    def _track(self, p, mp):
        """Keeps the match being played up to date, and sums it up when it ends."""
        st = STATES.get(mp.get("game_state"), "game")
        mid = str(mp.get("matchid"))
        if self.cur is not None and mid != self.cur["match"]:
            self._finish("left")  # another match before this one ended (the menu: _menu_check())
            self.cur = None
        if st == "pick":
            return
        if self.cur is None:
            if st == "post":
                return  # joined after the end: nothing seen of it
            self.cur = {"match": mid, "started": False, "done": False}
        c = self.cur
        clock = _int(mp.get("clock_time"))
        if st == "game":
            c["started"] = True
            if clock is not None:
                c["clock"] = max(clock, 0)
        player, hero = p.get("player"), p.get("hero")
        if isinstance(player, dict) and "kills" in player:  # the local player's (a spectator's is keyed by team)
            for key, fields in (("k", ("kills", "deaths", "assists")), ("x", ("gpm", "xpm")), ("lh", ("last_hits", "denies"))):
                v = [_int(player.get(f)) for f in fields]
                if None not in v:
                    c[key] = v
            for key, field in (("nw", "net_worth"), ("hd", "hero_damage"), ("hh", "hero_healing")):
                if _int(player.get(field)) is not None:
                    c[key] = _int(player[field])
            if player.get("team_name") in ("radiant", "dire"):
                c["team"] = player["team_name"]
        if isinstance(hero, dict) and isinstance(hero.get("name"), str) and hero["name"].startswith("npc_dota_hero_"):
            c["hero"] = cut(hero_label(hero["name"]), HERO_MAX)
        win = mp.get("win_team")
        if st == "post" or win in ("radiant", "dire"):
            team = c.get("team")
            self._finish("win" if team and win == team else "loss" if team and win in ("radiant", "dire") else None)

    def _finish(self, result):
        """Hands the match being played over as finished (once), if it got as far as the game itself."""
        c = self.cur
        if c is None or c["done"] or not c["started"]:
            return
        c["done"] = True
        at = self.last_wall if result == "left" and self.last_wall is not None else self.wall()
        summary = {"g": "dota", "n": c.get("hero", "Dota 2")}
        if result:
            summary["r"] = result
        summary.update({k: c[k] for k in ("k", "x", "lh", "nw", "hd", "hh") if k in c})
        summary["d"] = c.get("clock", 0)
        summary["at"] = time.strftime("%d.%m.%Y %H:%M", time.localtime(at))
        summary["t"] = at
        self.event("last match: dota %s as %s, %s, %s" % (c["match"], summary["n"], result or "result unknown",
                                                          mmss(summary["d"])))
        self.ended("dota", summary)

    def tick(self, now):
        with self.lock:
            if self.alive and now - self.last_post > DOTA_GONE:
                self._gone()
            elif not self._menu_check(now):
                return
        self.wake()

    def _note(self, p, mp):
        """Once per match, in the game: what this player's posts hold (are Roshan's state and events sent?)."""
        if self.noted or STATES.get(mp.get("game_state"), "game") != "game":
            return
        self.noted = True
        rs = mp.get("roshan_state")
        ev = p.get("events")
        hero = p.get("hero") if isinstance(p.get("hero"), dict) else {}
        player = p.get("player") if isinstance(p.get("player"), dict) else {}
        self.event("dota match %s: roshan_state %s, events %s, hero %s" % (
            self.match, "absent" if rs is None else "%s/%s" % (rs, mp.get("roshan_state_end_seconds")),
            "absent" if ev is None else "%d" % len(ev) if isinstance(ev, list) else "present",
            hero.get("name", "spectating" if any(k.startswith("team") for k in hero) else "none")))
        self.event("dota match %s keys: player %s; hero %s" % (  # which damage/healing fields a player gets
            self.match, ",".join(sorted(player)) or "none", ",".join(sorted(hero)) or "none"))

    @staticmethod
    def _clock(mp):
        return _int(mp.get("clock_time"))

    def _events(self, evs, mp):
        """roshan_killed / aegis_picked_up / aegis_denied, each once (a post may repeat earlier events)."""
        if not isinstance(evs, list):
            return
        c, gt = self._clock(mp), _int(mp.get("game_time"))
        offset = gt - c if gt is not None and c is not None else None  # event game_time -> clock
        r = self.cfg["roshan"]
        for ev in evs:
            if not isinstance(ev, dict):
                continue
            key = json.dumps(ev, sort_keys=True)
            if key in self.events_seen:
                continue
            self.events_seen.add(key)
            kind, t = ev.get("event_type"), _int(ev.get("game_time"))
            if kind not in self.event_types and len(self.event_types) < 30:  # what the live game sends, once a type
                self.event_types.add(kind)
                self.event("dota event %s: fields %s" % (kind, ",".join(sorted(map(str, ev)))))
            at = t - offset if t is not None and offset is not None else c
            if at is None:
                continue
            if kind == "roshan_killed":
                self.rosh = (ROSH_EVENT, at + r["min"], at + r["max"])
                self.event("dota roshan killed at %s (event): respawn %s-%s" % (mmss(at), mmss(at + r["min"]),
                                                                                  mmss(at + r["max"])))
            elif kind == "aegis_picked_up":
                self.aegis = (at + r["aegis"], ROSH_EVENT)
                self.event("dota aegis picked up at %s (event): expires %s" % (mmss(at), mmss(at + r["aegis"])))
            elif kind == "aegis_denied":
                self.aegis = None

    # ---- the panel (the session's thread) ----
    def presence(self):
        """When Dota connected, or None while it is not running."""
        with self.lock:
            return self.since if self.alive else None

    def resync(self):
        """After a panel's READY: the next line goes out whatever changed."""
        with self.lock:
            self.force = True

    def command(self, cmd, now):
        """`CMD rosh`: the panel's tap. Starts a respawn window now (and the Aegis); a second tap while that window
        runs clears it."""
        if cmd != "rosh":
            return
        with self.lock:
            mp = self.p.get("map") if self.p is not None else None
            if not isinstance(mp, dict) or self._clock(mp) is None:
                return
            c = self._now_clock(mp, now)
            r = self.cfg["roshan"]
            if self.rosh is not None and self.rosh[0] == ROSH_TAP and self.rosh[2] > c:
                self.rosh = None
                if self.aegis is not None and self.aegis[1] == ROSH_TAP:
                    self.aegis = None
                self.event("dota roshan: tap cleared at %s" % mmss(c))
            else:
                self.rosh = (ROSH_TAP, c + r["min"], c + r["max"])
                self.aegis = (c + r["aegis"], ROSH_TAP)
                self.event("dota roshan killed at %s (tap): respawn %s-%s" % (mmss(c), mmss(c + r["min"]),
                                                                                mmss(c + r["max"])))
        self.wake()

    def _now_clock(self, mp, now):
        c = self._clock(mp)
        return c if mp.get("paused") else c + int(now - self.t_post)

    def _end(self, key, v):
        """An end time (clock) as sent before if it only moved by GSI's rounding."""
        old = self.ends.get(key)
        if old is not None and abs(v - old) <= ROUNDING:
            return old
        self.ends[key] = v
        return v

    def _rosh(self, mp, c0, c):
        r = self.cfg["roshan"]
        st, end = mp.get("roshan_state"), _int(mp.get("roshan_state_end_seconds"))
        if st == "alive":
            return [ROSH_ALIVE]
        if st in ("respawn_base", "respawn_variable") and end is not None:
            # respawn_base: until the earliest respawn; respawn_variable: until the latest (assumed)
            b = self._end("rosh", c0 + end + (r["max"] - r["min"] if st == "respawn_base" else 0))
            return [ROSH_GAME, b - (r["max"] - r["min"]), b]
        if self.rosh is not None and self.rosh[2] > c:
            return list(self.rosh)
        return [ROSH_UP]  # never seen dead, or the window is over

    def snapshot(self, now):
        """The D line's fields at `now` ({} when Dota is not in a match)."""
        p = self.p
        mp = p.get("map") if p is not None else None
        if not isinstance(mp, dict):
            return {}
        st = STATES.get(mp.get("game_state"), "game")
        d = {"st": st}
        c0 = self._clock(mp)  # the post's clock: durations in the post count from it
        if c0 is None:
            return d
        c = self._now_clock(mp, now)
        d["c"], d["p"] = c, int(bool(mp.get("paused")))
        if st in ("pre", "game"):
            period = self.dn_period or self.cfg["day_night"]
            if period > 0:
                day = mp.get("daytime")
                if not isinstance(day, bool):
                    day = max(c, 0) // period % 2 == 0
                d["dn"] = [int(day and not mp.get("nightstalker_night")), (max(c, 0) // period + 1) * period]
            # every timer in the toml's order, one fixed slot each on the panel; [label, null] when none is coming
            timers = [next_at(t, c) or (t["label"], None) for t in self.cfg["timers"][:TIMERS_MAX]]
            if timers:
                d["t"] = [[cut(label, LABEL_MAX), at] for label, at in timers]
            d["ro"] = self._rosh(mp, c0, c)
            if self.aegis is not None and self.aegis[0] > c:
                d["ae"] = self.aegis[0]
        player = p.get("player")
        player = player if isinstance(player, dict) and "kills" in player else {}  # not a spectator's teams
        k = [_int(player.get(x)) for x in ("kills", "deaths", "assists")]
        if None not in k:
            d["k"] = k
        g = [_int(player.get(x)) for x in ("gpm", "xpm")]
        if None not in g:
            d["g"] = g
        if _int(player.get("net_worth")) is not None:
            d["nw"] = _int(player["net_worth"])
        return d  # LH/DN, damage and healing go to the last match's summary only (the live view has no room)

    def line(self, now):
        """The D line to send now, or None (see Rated)."""
        with self.lock:
            if not self.alive:
                return None
            d = self.snapshot(now)
            text = self.rated.take(d, now, self.force)
            self.force = False
            return None if text is None else "D" + text

    def deadline(self):
        """When line() may have a held-back change to send, or None."""
        with self.lock:
            return self.rated.deadline()


class Rated:
    """The sending rule of a line whose clock (`key`: a count of seconds the panel runs on by itself, stopped while
    "p" is 1) need not be resent: a line goes out when anything else changed, or when the panel's running clock would
    be more than CLOCK_SLACK off, at most every D_EVERY (deadline() says when a held-back one is due). The D line's
    and the C line's (CS2, esp32dash.py)."""

    def __init__(self, key="c", fitter=None):
        self.key, self.fit = key, fitter or (lambda d: json.dumps(d, separators=(",", ":")))
        self.sent = self.sent_c = self.sent_t = self.sent_at = None
        self.pending = False

    def take(self, d, now, force=False):
        body = {k: v for k, v in d.items() if k != self.key}
        c = d.get(self.key)
        if c is None or self.sent_c is None:
            drift = c != self.sent_c
        else:
            drift = abs(c - (self.sent_c if d.get("p") else self.sent_c + (now - self.sent_t))) > CLOCK_SLACK
        if not (force or body != self.sent or drift):
            self.pending = False
            return None
        if self.sent_at is not None and now - self.sent_at < D_EVERY and not force:
            self.pending = True
            return None
        self.sent, self.sent_c, self.sent_t, self.sent_at = body, c, now, now
        self.pending = False
        return self.fit(d)

    def deadline(self):
        return self.sent_at + D_EVERY if self.pending and self.sent_at is not None else None


def mmss(c):
    """A clock or a duration as the game shows it: 83 -> "1:23", -75 -> "-1:15"."""
    return "%s%d:%02d" % ("-" if c < 0 else "", abs(c) // 60, abs(c) % 60)
