# PC ↔ panel serial protocol

The link is the panel's USB-C port: CH340 → UART0, **460800 8N1**. On the PC the host tries every `/dev/serial/by-path/*-port0` with a CH340 (USB `1a86:7523`) and feeds the one that says `READY dash`. Another board with a CH340 (a second panel with other firmware, say) has no serial number either, and may be on the same cable.

The firmware switches UART0 to 460800 just before it prints `READY`. Everything earlier (the ROM bootloader, the early boot log) still goes out at 115200, so the host sees a burst of garbage after each reset and ignores it. The host's `LINK_BAUD` and the firmware's `LINK_BAUD` (`firmware/main/link.c`) must match.

**Opening the port must not reset the board.** If the host set `dtr = rts = False` before `open()`, pyserial would clear DTR first; for that moment RTS would be asserted alone, and the auto-reset transistor T1 would pull EN low, so every open would reset the board. The host therefore leaves both at `True`: the kernel raises both lines together on open and drops both together on close, which the auto-reset ignores. (This follows from the pyserial and ch341 sources; it is not a hardware measurement.) The host:
- never writes before it has read `READY dash`;
- on the first open, listens for 5 s (the panel says `READY` again every 3 s while the host is silent). If the board stays silent, it pulses the reset once, esptool-style (RTS alone, then release), and listens 6 more seconds; this is for a panel that says `READY` only at boot. `--no-reset` turns the pulse off;
- leaves any board that says something else (`READY <other>`), or nothing, closed and untouched until its device node goes away (unplug or cable swap). It opens it at most once per plug-in, and never writes to it;
- backs off 5, 10, 20, up to 60 s between opens of the same board.

Every message is one line of ASCII ending in `\n`. Each side ignores lines it doesn't understand. The ROM bootloader, ESP-IDF logs and other noise share UART0 with the protocol.

## Panel → PC

| Line | When |
|---|---|
| `READY dash <fw-version> heap int=<free>/<largest> min=<lowest> psram=<free> lvgl_stack_free=<bytes> rst=<reason>` | After the UI is up and the serial reader is listening, and again every 3 s while no host line has come for 3 s. See "`READY` and `HEAP` fields". The host answers every `READY dash` with `PWR on`, `T` and a full resend. |
| `HEAP int=<free>/<largest> min=<lowest> psram=<free> lvgl_stack_free=<bytes> up=<n>min rst=<reason> fr=<p50>/<p95>/<max>ms iv=<p50>/<p95>/<max>ms n=<frames>` | Every 5 min whatever the host does: the panel's memory over uptime and its swipe frame times. See "`READY` and `HEAP` fields". The host writes it to the journal unchanged as `panel HEAP ...`. |
| `OK time <secs>` | Reply to `T`. |
| `CMD prev` / `CMD toggle` / `CMD next` / `CMD out` / `CMD out <i>` / `CMD mic` | A tap on the clock or controls tile. `prev` / `toggle` / `next` run MPRIS `Previous` / `PlayPause` / `Next` on the current player and the host sends a fresh `M`; `out` / `out <i>` and `mic` change the audio output or the mic mute and the host sends a fresh `X`. See "The `X` JSON". |
| `CMD rosh` | The gaming tab's Roshan tap ("Killed", or "Clear" while a tapped window runs). The host starts Roshan's respawn window and the Aegis at the current game clock, or clears a window it started from a tap, and sends a fresh `D`. See "The Dota 2 view". |
| `ERR <what>` | A line it couldn't parse, e.g. `ERR json`. Debug aid only: the host journals it as `panel ERR ...`, each `<what>` at most every 10 s. |

`S` lines get no reply, to keep the link quiet at one line per second.

### `READY` and `HEAP` fields

- **Heap fields** (bytes): internal RAM free and the largest free block, the lowest internal free since boot, PSRAM free, and how much of the LVGL task's stack was never used. They are diagnostics. A host matches only `READY dash`: any other `READY <name>` is not a dash panel, and a host that opened the port without a reset still learns what is there from the repeated `READY`.
- **`rst=`** is the last reset, `esp_reset_reason()` by name: `POWERON`, `EXT`, `SW`, `PANIC`, `INT_WDT`, `TASK_WDT`, `WDT`, `DEEPSLEEP`, `BROWNOUT`, `SDIO`, `USB`, `JTAG`, `EFUSE`, `PWR_GLITCH`, `CPU_LOCKUP`, else `UNKNOWN`. A brownout or watchdog reboot therefore shows in the journal.
- **`up=`** (`HEAP` only) is the uptime in minutes.
- **`fr=`, `iv=`, `n=`** (`HEAP` only) cover the 5 minutes since the previous `HEAP` and count only frames while the tiles scroll (a swipe, its settle animation, an automatic slide). `fr` is the render time of a frame (refresh start until the frame is handed to the display, the wait for the scanout not included), `iv` the interval between two frames shown back to back (a multiple of the 16.6 ms scanout: 33 = 30 fps, 49 = 20 fps), `n` the frames counted. Each is median / 95th percentile / maximum in whole milliseconds, rounded down; `fr=0/0/0ms iv=0/0/0ms n=0` without a swipe.
- **Navigation build option.** With the menu navigation (the default, `CONFIG_DASH_NAV_MENU`) a page switch (swipe, picker, auto-switch, Back to clock) is an instant cut, one frame each: `n` counts switches, `fr` is the render of the new page and `iv` stays 0. With the slide navigation (`CONFIG_DASH_NAV_SLIDE`) the pages scroll and every frame of a swipe or slide counts.

## PC → panel

| Line | Meaning |
|---|---|
| `T<secs>` | Local wall-clock time as seconds since 1970-01-01, **with the UTC offset already added** (`int(now + localtime(now).tm_gmtoff)`). The panel treats it as UTC and has no timezone handling. The host sends it after `READY`, then once an hour and whenever the PC's UTC offset changes (daylight saving). |
| `S<json>` | Stats snapshot, about once a second, **at most 1023 bytes** after the `S`. |
| `X<json>` | Audio-control state for the controls tile: the current output and the mic's mute. Sent after `READY`, on any change (event-driven, from `pactl subscribe`), and after `CMD out`/`CMD mic`. |
| `W<json>` | Weather for the weather tile. Sent after `READY` and whenever a new forecast is fetched (every 15 min). At most 1023 bytes. |
| `M<json>` | Now-playing state for the clock tile's media bar. Sent immediately on any change (track, status, player), after a `CMD`, after `READY`, and every 5 s while playing so the position stays in sync. `M{}` means no player, and the panel hides the media bar. At most 1023 bytes. |
| `B planted <ms> <total_ms> <margin_ms> <measured>` | A bomb is ticking in the CS2 game; the panel starts or re-syncs its countdown. See "`B` lines". |
| `B clear <result>` | The bomb is over (`defused`, `exploded`, `over` or `gone`). See "`B` lines". |
| `G none` / `G cs2 [<map>]` / `G dota` | The game client running (`G cs2` carries the map, e.g. `de_mirage`, when in one). Sent after `READY` and on every change; an unknown game gets `ERR game`. See "Game state". |
| `D<json>` | Dota 2 for the gaming tab, at most 1023 bytes, only while `G dota`. See "The Dota 2 view". |
| `C<json>` | The CS2 match being played, only while `G cs2`; `C{}` in the menu and after `gameover`. See "The CS2 view". |
| `L<json>` | The last finished match of each game, shown on the gaming tab after a match and in the game's menu. Sent after `READY` and whenever it changes. See "The last matches". |
| `N <rtt_ms> <loss_pct>` / `N off` | The PC's connection health, for the top bar. See "Connection health (`N` lines)". |
| `PWR off` | The PC is shutting down or the user is logging out. With the panel's "Sleep with PC" on (the default), the panel goes dark; see "Sleep with PC" below. |
| `PWR on` | The PC is on. Sent after every `READY`, ahead of `T`. Any host line other than `PWR off` wakes a dark panel; this one only makes it explicit. A panel without "Sleep with PC" ignores both `PWR` lines. |

### `B` lines

- **`B planted <ms> <total_ms> <margin_ms> <measured>`.** `<ms>` is how long ago the bomb was planted by the host's best estimate. It is sent right after the plant, again right after a panel's `READY` (a panel joining mid-countdown), and again whenever the game's own countdown or the beep sync moves the estimate (the beep sync: by 5 ms or more). `<total_ms>` is the C4 timer (40000). `<margin_ms>` is how early the defuse hints must switch to stay safe. `<measured>` is 1 once that margin comes from measurements, 0 while it is the default. The panel shows the countdown, or re-syncs a running one, and counts down on its own clock. It shows on the gaming tab only, in place of the CS2 view; with the panel's "Game auto-switch" on (the default) a fresh plant slides the panel to that tab, and back once the result has shown.
- **`B clear <result>`.** The bomb is over: `defused`, `exploded`, `over` (the round ended or restarted without either), or `gone` (the game quit, or went back to the menu). The panel freezes the countdown, shows the result for 3 s, then the gaming tab is back to its game view. Ignored when no countdown is running.
- A malformed `B` line gets `ERR bomb`. How the host decides is in "The CS2 bomb timer".

### Game state (`G` lines)

`G cs2` while CS2 posts game state, `G dota` while Dota 2 does, `G none` while neither has posted for 30 s. With both running, the one that connected last. The gaming tab exists only while the game is not `none`.

### Connection health (`N` lines)

The host probes one target, `1.1.1.1` by default (`ping_target` in the host config overrides it): an unprivileged ICMP echo (`socket(AF_INET, SOCK_DGRAM, IPPROTO_ICMP)`, allowed when `net.ipv4.ping_group_range` covers one of its groups) every second, or else a TCP connect to port 443 every 2 s; each probe times out after 1 s.

- `<rtt_ms>` is the median RTT of the answered probes among the last 30 (integer ms, at most 999), `<loss_pct>` the share of those 30 that went unanswered (integer %, 0-100). `N off` once the last 5 probes in a row were all lost.
- Sent after `READY`, then only on a meaningful change: the median moves by 2 ms or more from the one last sent, the loss % changes, or online/offline flips. Nothing before the first answer (or before 5 probes, all lost).
- The panel clamps `<rtt_ms>` to 999; anything else malformed gets `ERR net`. A panel without `N` support ignores it; a host without it sends none and the slot stays hidden.
- The host journals `net: <target> offline, ...` (at most once a minute) and `net: <target> online, ...` (right after a journalled offline), nothing else.

## Sleep with PC (`PWR` lines)

USB 5 V stays on after the PC shuts down, so the panel would stay lit all night.

- **Dark:** with the panel's "Sleep with PC" switch on (NVS `dash`/`sleep`, default on), the panel goes dark on `PWR off`, or after 60 s with no host line at all. The 60 s failsafe covers suspend, a crash, SIGKILL, and an old host; it counts from the later of the last host line and the moment the switch was turned on.
- **While dark:** the backlight is at 0 (LEDC duty 0, pin low, no PWM, the fade timer stopped) and the UI draws nothing. Touch is ignored and does not wake the panel. `READY` and `HEAP` keep coming, so a host that starts later finds the panel.
- **Wake:** any host line other than `PWR off`. The panel stays on the tile it went dark on (it never rebooted), draws it, and then fades in to the stored brightness. A real reboot still starts on the clock.
- **Switch off:** `PWR off` and silence are ignored.
- **The host** sends `PWR off` on SIGTERM, only when systemd's system or user manager is `stopping` (or that check fails), never for a `systemctl --user restart/stop`. It writes `\nPWR off\n`: the leading newline ends a line the signal may have cut short.

## The CS2 bomb timer (`B` lines)

- **Source.** CS2's game state integration (GSI): the game POSTs JSON to `http://127.0.0.1:3911/` per `host/gamestate_integration_esp32dash.cfg`, installed as `<CS2>/game/csgo/cfg/gamestate_integration_esp32dash.cfg`. The host listens on 127.0.0.1 only and drops posts without the cfg's token.
- **No countdown from the game.** A player gets only `round.bomb` = `planted` / `defused` / `exploded` (with `round.phase` = `freezetime` / `live` / `over` and `map.phase`). The community GSI libraries model `phase_countdowns` (phase `bomb`, `phase_ends_in`) and `bomb` (with its countdown) as spectator/GOTV data that a playing client does not get. The cfg subscribes `phase_countdowns` anyway. A spectator gets it, and its 0 comes 1.00 s before the detonation, so the host adds 1 s and re-syncs the panel on every change of more than 20 ms. Otherwise the plant time is the arrival of `planted`, and the panel counts down 40 s (`mp_c4timer`'s default; no gamemode cfg in the installed CS2 changes it).
- **Beep sync (optional: numpy and scipy).** While a bomb ticks, `host/c4audio.py` captures CS2's own audio stream, read-only, and finds the C4's beeps in it (normalised cross-correlation with `c4_beep2` from the user's CS2 install). The beeps follow `t(n+1) = t(n) + max(0.1 + 0.9 * (40 - t(n)) / 40, 0.15)`, with the first beep at t = 0.667 s. The host fits the beeps it heard to this schedule. The fit's first beep is searched for within -1.0 to +1.05 s of the plant report (a player), or within ±0.2 s of where `phase_countdowns` puts it (a spectator).
  - **A sync needs** 2 beeps on consecutive slots that fit within 20 ms rms, and that are at least 60 % of the beeps heard. No other placement may come within one beep's worth of cost.
  - **Each later beep refits it.** A beep more than 35 ms off its slot is an outlier and moves nothing. Another placement replaces the sync only when it beats it by a beep's worth.
  - **The detonation is** the fit's first beep + 39.97 s (the explosion sound's onset) − 0.04 s. The sound reaches the capture 0.04 s after the game reports `exploded`, so the countdown runs on the same clock as the GSI events.
  - **The margin is** 3 × 1.25 × rms / √beeps (the rms at least 8 ms), + 0.02 s for those two constants, + the 0.05 s panel allowance: about 0.08 s. `<measured>` is 1.
  - **While the beeps hold the sync,** `phase_countdowns` no longer moves it. Without beeps (far from the bomb, CS2 muted, numpy missing) the timer works as described above.
- **A plant the host did not see happen is not shown.** The host starts a timer only if, earlier in the same match, it saw the round without a bomb. If the first post it gets already says `planted` (CS2 or the host started mid-plant), the start time is unknown, so it shows nothing rather than a wrong number.
- **Calibration.**
  - **What is measured:** every explosion yields `offset = 40 s - (arrival of "exploded" - arrival of "planted")`. Both events travel the same road, so a steady delivery delay cancels out. What remains is how much later `planted` came than `exploded`; the CS:GO-era claim of a random plant delay for players would show up here.
  - **How it is used:** the countdown starts earlier by the median offset of the last 50 explosions. The hints switch early by the spread around that median, at least 0.1 s, plus 0.05 s for the panel's own path. Until 3 explosions are measured, they switch 1.05 s early by default. Offsets beyond 5 s are dropped as missed events.
  - **Where it is kept:** `~/.local/state/esp32dash/bomb-calibration.json`, and every explosion writes a line to the journal.
- **What clears it.**
  - `defused` / `exploded` come from `round.bomb`.
  - `over` covers: `round.phase` becoming `over` (all CTs dead after the plant) or `freezetime`, `round.bomb` missing, or `map.phase` / `map.round` changing (restart, warmup, map change).
  - `gone` covers: `map` missing (menu), or no post for 30 s (three missed 10 s heartbeats).
  - The panel also hides the countdown by itself 10 s after zero if no `B clear` comes.
- **Delay after the game sends:**
  - localhost HTTP plus the host: ≤ 5 ms (measured, client included);
  - the B line over USB serial: ~1-3 ms;
  - until the panel's link task reads it: ≤ 20 ms;
  - one panel redraw: ~15-40 ms.
  The host stamps the elapsed time when it sends, so only the last ~25 ms are uncorrected; they are in the 0.05 s panel allowance.

## The Dota 2 view (`G` and `D` lines)

- **Source.** Dota 2's game state integration: the game POSTs JSON to the same listener as CS2 (`http://127.0.0.1:3911/`) per `host/gamestate_integration_esp32dash_dota.cfg`, installed as `<Dota 2>/game/dota/cfg/gamestate_integration/gamestate_integration_esp32dash_dota.cfg`. Dota needs the Steam launch option `-gamestateintegration` as well. The host tells the two games apart by `provider.appid` (570 = Dota 2; 730 or none = CS2), and drops Dota posts without the Dota cfg's token. `host/dota.py` turns them into `D` lines.
- **What a player gets.** Valve documents no schema for Dota. The fields below come from two maintained libraries: antonpup/Dota2GSI (C#) and dota-gsi (Rust, whose tests hold payloads captured from the game).
  - **Seen in captured payloads:** `map` (`clock_time`, `game_time`, `daytime`, `nightstalker_night`, `game_state`, `paused`, `matchid`), `player` (`kills`, `deaths`, `assists`, `last_hits`, `denies`, `gold`, `gpm`, `xpm`), `hero` (`name`, `level`, `alive`, `respawn_seconds`, `buyback_cost`, `buyback_cooldown`, `health`, `max_health`, `mana`, `max_mana`), `abilities` (`ability0`... with `name`, `level`, `cooldown`), `items` (`slot0`-`slot8`, `stash0`-`5`, `teleport0`, `neutral0`, with `name`, `cooldown`, `charges`; `"empty"` for none).
  - **Seen live for a player:** the `events` list carries `roshan_killed` and `aegis_picked_up`, which start the Roshan window and the Aegis; `map.roshan_state` is absent.
  - **In Dota2GSI's schema only, not yet seen for a player:** `player.net_worth`, `hero_damage`, `hero_healing`, `tower_damage`. The once-per-match keys line in the journal settles them.
  - **A spectator** gets every player's blocks keyed by team, and no local hero: the panel then shows the map timers only.
- **Roshan.** The best source wins: `map.roshan_state`; a `roshan_killed` event; the panel's tap (`CMD rosh`). An event or a tap opens the respawn window [kill + 8:00, kill + 11:00] and the Aegis (pickup + 5:00), from `host/dota_timers.toml`. A second tap while a tapped window runs clears it.
- **Map timers.** `host/dota_timers.toml` holds every timing (runes, lotus, stacks, neutral tiers, Tormentor, day/night, Roshan, Aegis) with the patch they are for; edit it after a gameplay patch and restart the daemon. The host sends each timer's next occurrence at or after the current clock (at a spawn's own second, that spawn).
- **When.** A `D` line goes out on any change, at most every 0.5 s, and when the panel's running clock would be more than 1.5 s off (a pause, a reconnect). An end time that moves by 1 s only (GSI's whole-second rounding) is not a change. After `READY`, and when Dota becomes the game, one goes out at once. `D{}`: Dota is open but not in a match.
- **Posts without `map` mid-match** (they do occur) change nothing: the host keeps the last in-match state, and counts the match as left (back in the menu) only after 15 s with no post that has a `map`, the latest without one. It journals each new key set of such posts (`dota post without map: keys …`), each new event type's fields (`dota event <type>: fields …`), and once per match the player and hero blocks' keys (`dota match <id> keys: …`).
- **Size.** At most 1023 bytes (a mid-game line is about 200, the widest possible 339). Were one longer, the host would drop `nw`, then `g`, then timers from the end.

```json
{"st":"game","c":1421,"p":0,"dn":[1,1500],
 "t":[["Power",1440],["Bounty",1440],["Wisdom",1680],["Lotus",1440],["Stack",1433],["Neutral T3",1500],["Tormentor",null]],
 "ro":[3,1880,2060],"ae":1704,
 "k":[7,2,11],"g":[512,604],"nw":12400}
```

Every time is a game-clock second (`map.clock_time`, negative before the horn). The panel runs the clock on from `c` (not while `p` is 1) and shows each countdown as that time minus its clock, so the line needs no resend while only time passes. Any field may be missing; the panel then hides that part or shows `--`.

| Field | Meaning |
|---|---|
| `st` | `pick` (hero selection and before), `pre` (pre-game), `game`, `post`. |
| `c` / `p` | The game clock (s) when the line was sent; 1 = paused. |
| `dn` | `[1 day / 0 night, the clock it switches at]`. Night includes Night Stalker's. |
| `t` | Every timer of `dota_timers.toml` (up to 8), always in its order: `[label, clock of its next occurrence]`, or `[label, null]` once none is coming (Tormentor after 20:00, neutral items after the last tier). The panel gives each its own fixed slot, quiet ("–") when null; slots never move. Labels at most 15 bytes. Only in `pre` and `game`. |
| `ro` | Roshan: `[1]` alive (the game says), `[5]` up (never seen dead, or the window is over), or `[kind, earliest, latest]` with kind 2 = the game's `roshan_state`, 3 = a `roshan_killed` event, 4 = the panel's tap. The panel shows the tap target for 5 ("Killed") and 4 ("Clear"). |
| `ae` | The clock the Aegis expires at. |
| `k` / `g` / `nw` | `[kills, deaths, assists]`, `[GPM, XPM]`, net worth. |

The line carries only what the live view shows: no hero, HP, mana, abilities, items or buyback (the game shows those), and no last hits, damage or healing (those go to the last match's summary).

**Hero names** (the last match): `npc_dota_hero_nevermore` → `Shadow Fiend`, `npc_dota_hero_crystal_maiden` → `Crystal Maiden`: a generic rule (drop the prefix, `_` → space, capitalise, `of`/`the`/`and` kept lower case) plus a small override table in `host/dota.py` for heroes whose internal name differs.

## The CS2 view (`C` lines)

```json
{"map":"de_mirage","mo":"Competitive","ph":"live","sc":[7,5],"side":"CT","lb":[1400,2400],
 "k":[12,8,3],"mvp":2,"pts":31,"hs":50,"ser":[1,0,2],"t":1534}
```

Sent while `G cs2`, on any change and at most every 0.5 s (as `D`); `t` is the match clock, which the panel runs on by itself, so it alone causes no line. `C{}` in the menu and after `gameover` (the last match then shows). Needs `player_id`, `player_state` and `player_match_stats` in the CS2 cfg.

| Field | Meaning |
|---|---|
| `map` / `mo` / `ph` | The map, the mode (readable), `map.phase` (`warmup`, `live`, `intermission`). |
| `sc` | `[CT rounds, T rounds]`. |
| `side` | Our side, `CT` or `T`, from the local player's `team`. |
| `lb` | `[CT, T]`: what each side gets if it loses the next round; absent in modes without one. See "Loss bonus" below. |
| `k` / `mvp` / `pts` | Our `match_stats`: `[kills, deaths, assists]`, MVPs, score. |
| `hs` | Our headshot %: `player_state.round_killhs` over `round_kills`, summed over the rounds seen (a round's counts only grow; a lower one starts the next). |
| `ser` | `[CT maps won, T maps won, maps to win]`, in a series (`num_matches_to_win_series`). |
| `t` | Seconds since the first `live` post. |

**Loss bonus.** From the installed CS2's `gamemode_*.cfg`: competitive 1400 + 500 per `consecutive_round_losses`, wingman 2000 + 300, casual 2400 flat; the counter is capped at 4 (`mp_consecutive_loss_max`'s default, so competitive tops out at 3400). It is assumed that `team_*.consecutive_round_losses` is the game's own loss counter, which a win lowers by one.

The `player` block is whoever is being watched: a teammate while you are dead. The host takes `team`, `match_stats` and `state` only from a block whose `steamid` is `provider.steamid`, so a teammate's numbers never mix in.

## The last matches (`L` lines)

```json
{"m":[{"g":"dota","n":"Anti-Mage","r":"win","k":[7,2,11],"x":[512,604],"lh":[143,12],"nw":12400,"d":2412,"at":"02.05.2026 21:43"},
      {"g":"cs2","n":"de_mirage","mo":"Competitive","sc":[13,9],"r":"win","k":[21,15,4],"mvp":3,"d":2710,"at":"02.05.2026 20:12"}]}
```

At most one entry per running game client, newest first, and only a match that ended in that client's current session (a client started after the daemon: since it connected; one already posting when the daemon started: any, so a daemon restart keeps it). `{"m":[]}`: none. The host keeps the last match of each game in `~/.local/state/esp32dash/last_match.json`. Any field may be missing. The panel shows the entry of the game running (`G`) after its match ends (Dota post-game or `D{}`, CS2 `C{}`), or "CS2: in menu" / "Dota 2: in menu" before there is one.

| Field | Meaning |
|---|---|
| `g` | `dota` or `cs2`. |
| `n` | Dota: the hero's readable name (at most 23 bytes). CS2: the map (at most 31). |
| `mo` | CS2: the mode, readable (`Competitive`, `Wingman` for `scrimcomp2v2`, `Arms Race`, `Casual`, `Deathmatch`, ...). |
| `r` | `win`, `loss`, `draw` (CS2), or `left` (the game went to its menu, to another match or map, or quit before the end). Absent when the result is unknown (Dota: no team or winner reported; CS2: no player block of the local player). |
| `k` | `[kills, deaths, assists]`. |
| `x` / `lh` / `nw` / `hd` / `hh` | Dota: `[GPM, XPM]`, `[last hits, denies]`, net worth, hero damage, healing (the last two when the game sends them, `player.hero_damage` / `hero_healing`). Damage received or reduced is in no known schema. |
| `sc` / `mvp` / `hs` / `pts` | CS2: `[our side's rounds, theirs]` (CT first when our side is unknown), MVPs, headshot %, score. |
| `d` | Duration in seconds: Dota's game clock at the end; CS2 from the first `live` post to the end. |
| `at` | When it ended, local `DD.MM.YYYY HH:MM` (a game that quit: its last post). |

**When a match counts as finished.**
- **Dota:** a match that reached `DOTA_GAMERULES_STATE_GAME_IN_PROGRESS`, at post-game (or `map.win_team` set). The result is `win_team` against `player.team_name`. It is `left` when Dota goes back to its menu (15 s of posts without `map`), starts another match, or stops posting for 30 s first.
- **CS2:** a match that reached `map.phase` `live`, at `gameover`. The result comes from `team_ct`/`team_t.score` and the local player's `team`. It is `left` when CS2 goes to its menu, to another map, or stops posting for 30 s first. A new warmup after `gameover` starts the next match. Since the `player` block is whoever is being watched (a teammate while you are dead), the host keeps its `team` and `match_stats` (kills, deaths, assists, mvps) only when `player.steamid` equals `provider.steamid`. These need `player_id` and `player_match_stats` in the CS2 cfg; field names are from antonpup/CounterStrike2GSI.

## The `M` JSON

```json
{"st":"playing","ti":"Song title","ar":"Artist","pos":83,"len":245,"pl":"firefox"}
```

| Field | Meaning |
|---|---|
| `st` | `playing` / `paused` / `stopped` |
| `ti` / `ar` | Title and artist (UTF-8). Each is cut to at most 120 bytes on a character boundary. The artist comes from `xesam:artist[0]`, falling back to `xesam:album` and then `""`. |
| `pos` / `len` | Position and track length in whole seconds, or `null` when unknown (live streams, some browsers). While `st` is `playing`, the panel advances `pos` locally between updates. |
| `pl` | Short player name (`firefox`, `mpv`, `spotify`, …). It's shown as small text. |
| `art` | Optional 8-hex-char id of the current cover art: the first 8 hex chars of sha1(`mpris:artUrl`). It's absent when the player has no art or the image couldn't be loaded. The panel then shows the music-note icon. |

## Cover art transfer

Cover art reaches the panel as a pre-scaled raw image, so the panel never decodes JPEG or PNG.

**Host side**
- Read `mpris:artUrl`. `file://` covers Firefox's YouTube thumbnails (`~/.mozilla/firefox/firefox-mpris/*.png`) and mpv. `http(s)://` covers Spotify's `i.scdn.co` (3 s timeout, at most 2 MB).
- Fetch and convert in a worker thread, so the 1 Hz `S` loop never stalls.
- With Pillow: centre-crop to a square (YouTube thumbnails are 16:9), resize to **96x96** (LANCZOS), and convert to **RGB565 little-endian**, 18 432 bytes.
- Cache the converted bytes per id in memory, keeping the last 8.

**Wire format** (each line at most 1023 bytes)

| Line | Meaning |
|---|---|
| `AB<id> <w> <h> <nbytes>` | Begin. `nbytes = w*h*2`. The panel caps it at 128x128. |
| `AD<base64>` | Data, in order, at most 1000 base64 characters per line (750 raw bytes). |
| `AE<id> <crc32-hex>` | End, with the zlib/IEEE CRC-32 of the raw bytes. The panel checks the id, the length and the CRC. If they match, it stores the image in its cover cache, and swaps it in if `art` in the current `M` equals `<id>`. A bad transfer is dropped with `ERR art`. |

**When the host sends art:** after the `M` that announces a new `art` id, after `READY`, and on `CMD art`. Keep each 1 s tick's art writes to what the link carries in a fraction of a second, so that `S` and `M` are never delayed by much. At 460800 that is about 32 `AD` lines (a whole 96x96 cover, about 25 KB with base64, in one tick). The panel's UART receive buffer is 16 KB and is drained continuously.

**Panel cover cache:** the panel keeps the last 8 verified covers, keyed by `art` id, in 8 fixed PSRAM slots of 128x128x2 bytes. They're allocated once at boot and never freed; when all are full, the least recently used slot is overwritten in place. When an `M` announces an id that's cached, the panel shows it at once, with no transfer. If the allocation fails at boot, the cache is off and everything else works. The host may still send a cached cover (it can't know what the panel holds); the panel just refreshes that slot.

**Panel → PC:** `CMD art` asks for the current art again. The panel sends it when `M.art` has been missing from the screen for more than 6 s, is not in the cache, and is not arriving: a transfer of that id counts as arriving while its `AB`/`AD` lines keep coming less than 3 s apart. This covers corrupt, lost and abandoned transfers. At most once per 10 s.

**Player choice:** the host prefers `org.mpris.MediaPlayer2.playerctld`. It always points at the most recently active player, so its `Previous`/`PlayPause`/`Next` go to the right app. Without playerctld, the host picks the first player whose `PlaybackStatus` is `Playing`, else the first `Paused` one, and ignores `Stopped` ones.

**Text on the panel:** titles may contain Polish (Latin Extended-A), Ukrainian or Russian (Cyrillic), or Latin-1 characters, so the panel's media font covers those ranges. Glyphs outside them (CJK, emoji) render as nothing. That's acceptable.

## The `S` JSON

```json
{"cpu":{"load":12,"temp":45,"fan":30,"th":[20,8,15,3,41,9,2,0,18,5,7,1,30,4,0,2]},
 "gpu":{"load":3,"edge":40,"hot":45,"mem":50,"fan":0,"pw":38,"pcap":304,"sclk":540,"mclk":96,"vram":1.7,"vramt":16},
 "ram":{"used":12.3,"total":62,"pct":19,"dimm":[38,39]},
 "net":{"rx":125000,"tx":4096},
 "disk":[{"n":"n0","t":40,"r":1234567,"w":0},{"n":"sda","t":null,"r":0,"w":4096}]}
```

It's sent as one line with no spaces. The example above is wrapped only to be readable.

| Field | Unit | PC source |
|---|---|---|
| `cpu.load` | % (int) | aggregate busy % from `/proc/stat` deltas |
| `cpu.temp` | °C (int) | Auto-detected (see README.md "Sensors"): hwmon `k10temp` or `zenpower` labelled `Tctl`, or `coretemp` labelled `Package id 0`. Otherwise the thermal zone `x86_pkg_temp`, then `cpu-thermal`, then `acpitz`. |
| `cpu.th` | list of % (int) | Busy % of each logical CPU, from the same `/proc/stat` read as `cpu.load`; see "CPU threads" below. |
| `cpu.fan` | % (int) | `pwm` of the hwmon `chip` given by `cpu_fan` in the host config, × 100 / 255. With no config it is `null`: which header is the CPU fan depends on the board. Example: `nct6799` `pwm2` (on that board `pwm1` is a different header and shows a false ~67 %). |
| `gpu.*` | | The GPU is auto-detected, or set by `[gpu]` in the config. The order is: an `amdgpu` with a fan (`pwm1` or `fan1_input`, i.e. discrete); NVIDIA through NVML (`libnvidia-ml.so.1`, ctypes); the `amdgpu` with the most VRAM (an APU); Intel `i915`/`xe`. With no GPU, every field is `null`. |
| `gpu.load` | % | amdgpu `device/gpu_busy_percent`; NVML utilisation; `null` on Intel |
| `gpu.edge` / `gpu.hot` / `gpu.mem` | °C | amdgpu: the temps labelled `edge` / `junction` / `mem`. NVML: the GPU temperature as `edge` (`hot` and `mem` are `null`). Intel: `pkg` / – / `vram`. The panel's GPU gauge shows `hot`, or `edge` when `hot` is `null`. |
| `gpu.fan` | % | amdgpu `pwm1 * 100 / pwm1_max`; NVML fan speed; `null` on Intel |
| `gpu.pw` / `gpu.pcap` | W (int) | amdgpu `power1_average` (or `power1_input`) / `power1_cap`; NVML power usage / enforced limit; Intel `power1_input` or the `energy1_input` rate / `power1_max` |
| `gpu.sclk` / `gpu.mclk` | MHz (int) | amdgpu the freqs labelled `sclk` / `mclk`; NVML graphics / memory clock; Intel the GT clock / `null` |
| `gpu.vram` / `gpu.vramt` | GiB (1 decimal / int) | amdgpu `device/mem_info_vram_used` / `_total`; NVML memory info; `null` on Intel |
| `net.rx` / `net.tx` | bytes/s | `/proc/net/dev` deltas for the default-route interface (`/proc/net/route`, destination `00000000`). Falls back to the sum of all non-`lo` interfaces. |
| `ram.used` / `ram.total` | GiB (1 decimal) | As htop 3.x's memory meter (`linux/LinuxMachine.c`): used = MemTotal − MemFree − Cached − SReclaimable − Buffers, less zswap's compressed pages. |
| `ram.buf` / `ram.shr` / `ram.cache` / `ram.cmp` / `ram.avail` | GiB (1 decimal) | As htop: Buffers; Shmem; Cached + SReclaimable − Shmem; zswap's compressed size (`Zswap`, only when zswap holds pages); MemAvailable. The panel's RAM bar is used / compressed / shared / buffers / cache, light to dark grey. |
| `ram.swap` / `ram.swapt` | GiB (1 decimal) | As htop's swap meter: SwapTotal − SwapFree − SwapCached, less zswap's original size (`Zswapped`); SwapTotal. The panel shows a swap row only when `swapt` > 0. |
| `ram.pct` | % | used / total |
| `ram.dimm` | list of °C | every hwmon named `spd5118` (DDR5) or `jc42` (DDR4), `temp1_input` |
| `disk[]` | | One entry per drive: `/proc/diskstats` devices matching `nvme\d+n\d+` or `sd[a-z]`, sorted by name. Fields `n`, `t`, `r`, `w`, `u`: see "Disk entries" below. |

Any value the PC can't read is `null`, and the panel shows `--`. The panel must accept missing keys and extra keys.

**CPU threads.** The order is each core's first thread, then their SMT siblings in the same core order (`topology/thread_siblings_list`); without SMT, cpu0 first. On a 7800X3D that is cpu0-7 then cpu8-15. The list is left out of the first snapshot (no delta yet), and an entry is `null` for a CPU with no data. The panel shows up to 32, the first half on the left and the second half on the right, and treats anything that is not a number as unknown. 32 threads add ~130 bytes (S stays under 1023, and the host drops disks if not).

**Disk entries.**
- `n` is the short name (`nvme0n1` becomes `n0`); `t` the temperature in °C; `r` / `w` bytes/s since the last sample.
- `t` for NVMe is "Composite". For SATA it comes from the `drivetemp` kernel module (`/sys/block/sdX/device/hwmon/*/temp1_input`): SSDs are read every 10 s, while spinning HDDs are read only while they had I/O in the last 60 s (plus once at start), so the panel never keeps them from spinning down. In between, the last value is repeated. `t` is `null` without drivetemp.
- `u` is `1` when the drive is attached over USB (an external drive, detected by `/usb` in the `/sys/block/<dev>` path); absent for internal drives.

## Screens

**Top bar:** a status strip at the top of every tile except the clock, built into each tile so it moves with its page: the time, then (right-aligned, each slot showing only when it applies) the network rates or the "no PC data" pill, the link dot, the date and the mic-muted badge. The clock tile carries only the mic-muted badge, in the same place.
**Connection health (`N`):** in the link dot's place once an `N` line came and while the link is not
stale: the median RTT ("23 ms", Montserrat 16) with "3% loss" under it (Montserrat 12) while the loss is above 0, or
"offline". White; temperature amber (#ffcc66) over 80 ms or from 2 % loss; temperature red (#ff6666) over 150 ms, from
10 % or offline. The dot gives way because the bar has no room for both at their widest strings (both rates, a
Wednesday's date, the mic badge, "400 ms" over "100% loss": 7 px left between the time and the slots), and the loss
goes under the RTT because "999 ms · 97% loss" on one line fits in no font the bar uses.

The panel has 6 tiles and boots on the clock (see "Tile order" below for the order). How pages are switched depends on the firmware's navigation build option (`firmware/main/Kconfig.projbuild`): with the **menu** (the default) a swipe from bottom to top opens a page picker, a left/right swipe cuts to the neighbouring page at once, and there are no page dots; with the **slide** build the pages follow the finger, snap, and a row of page dots at the bottom shows where you are. Either way the game auto-switch and "Back to clock" apply.

- **Settings:** brightness, the "Game auto-switch", "Back to clock" and "Sleep with PC" switches, and a read-only info card (firmware, uptime, internal RAM free, PC link, last reset). Stored in the panel's NVS (`gamesw`, `home`, `sleep`, `bright`); the host has no part in it. A leftover NVS key `bomb` from an older firmware is ignored.
- **Controls:** the audio output switch and the mic mute, fed by `X`.
- **Clock:** iOS lock-screen style: the date (`Friday, 13 November`) above a large HH:MM with a steady colon, no seconds. At the bottom there's a media bar with cover art, title, artist, progress, and prev / play-pause / next buttons. It's hidden when `M{}` arrives, and the clock then centres on the tile.
- **Stats:** the top bar's time and date (**DD.MM.YYYY**, e.g. `Fri 13.03.2026`) and network rates, plus the stats from `S`.
- **Weather:** current conditions, 6 hourly slots and 5 days, fed by `W`.
- **Gaming:** only while a game client runs (`G cs2` / `G dota`); with `G none` the tile is hidden (no page-picker button, no page dot, no swipe past weather). CS2 in a match (`C`): map, match clock, mode and series, both sides' rounds and loss bonus, our K/D/A, MVPs, score and headshot %; the bomb countdown takes the tab while a bomb ticks (`B`). Dota 2 in a match (`D`): game clock and the time to day or night, every timer in its own fixed slot (amber in its last 15 s), Roshan and the Aegis, K/D/A, GPM/XPM, net worth. Labels in Montserrat 20 (#989898), values in Inter 28 with tabular digits (#e0e0e0) on #181818 cards: every value at least 7:1, every label at least 4.5:1 (WCAG). After a match and in the menu: that game's last match (`L`), or "CS2: in menu" / "Dota 2: in menu".
- **Game auto-switch (a settings switch, on by default):** a game client connecting (`G cs2` or `G dota` after another or none), a Dota match going in progress (a `D` turning `"st":"game"`: brings it back after a swipe away in the menu) or a fresh bomb plant switches the panel to the gaming tab once (a cut in the menu build, a slide in the slide build). A match ending stays there (its summary shows). The client going away (`G none`) switches back to the tile the switch came from, then the tab hides; a bomb's result going away switches back from a bomb's switch. If the user moved away from the gaming tab meanwhile, nothing returns and nothing pulls it back. Off, nothing switches in; if the user is on the gaming tab when the client goes away, the panel goes to weather before the tab hides.

## Panel behaviour on link loss

If no valid `S` arrives for 5 s, the stats tile greys out its values and the top bar shows the "no PC data" pill in place of the rates (and the dimmed link dot in place of the connection health, which comes back with the next `S`). The clock keeps running from the last `T`. Until the first `T` after boot, the clock runs from build time and shows a small grey dot in the clock tile's top-left corner.

## Backlight

The brightness is set on the panel only, with the slider on the settings tile (5-100 %, stored in the panel's NVS). The host has no part in it: `B`/`BRIGHT` stay out of the protocol. GPIO38 is driven by LEDC at 25 kHz, which is inaudible (the stock 5 kHz made the boost driver whine, so a fixed 100 % was the workaround). At 100 % the pin is held high with no PWM.

## The `X` JSON (audio controls)

```json
{"out":0,"outs":["FiiO K5 Pro","Onboard"],"icons":["headphones","speaker"],"mic":1,"micname":"HyperX SoloCast"}
```

| Field | Meaning |
|---|---|
| `out` | Index into `outs` of the current default sink, or `null` if the default sink is none of them (a virtual sink, say). |
| `outs` / `icons` | Labels and icon names of the outputs present now, in tap order: at most 8, each label at most 31 bytes (UTF-8, cut on a character boundary). Icons: `headphones`, `speaker`, `hdmi` (a monitor), `bluetooth`. The panel shows a chip per output for 2-4, the current one and "+N" for more, and no chips for one. |
| `mic` | `1` = the mic's hardware source is muted, `0` = live, `null` = not found (unplugged). |
| `micname` | The mic's label (at most 31 bytes). The panel shows it on the chip, falls back to "Microphone" without one, and with `mic` null shows "No microphone" (plus "<micname> unplugged" when a configured mic is missing). |

**Which devices** (pactl only, PipeWire's pipewire-pulse or plain PulseAudio):
- **Without config:**
  - outputs are the hardware sinks present now (`alsa_output.*`; Bluetooth `bluez_output.*` or `bluez_sink.*`), labelled with their description; monitors and virtual sinks (EasyEffects, filter and null sinks) never count. The icon is `bluetooth` for Bluetooth, `hdmi` for an HDMI/DisplayPort sink, `headphones` for a `device.form_factor` of headphone or headset, else `speaker`. They come and go live (`pactl subscribe`).
  - the mic is the first hardware input (`alsa_input.*`, then Bluetooth), labelled with its description.
- **With `[audio]` in `~/.config/esp32dash/config.toml`** (`esp32dash.py --setup` writes it): `outputs = [{match, label, icon}]` picks, orders and renames them (`match` is a substring of the sink name; only the ones present are sent), `mic = {match, label}` picks the mic, `mic = false` means none.

The mic is always a hardware source, never a virtual default such as `easyeffects_source`: muting the hardware source also silences what EasyEffects passes on.

`CMD out` runs `pactl set-default-sink <next>`; `CMD out <i>` (a tap on a chip) sets the `i`-th of `outs`. PipeWire's WirePlumber (or PulseAudio) moves the streams that follow the default.

## The `W` JSON (weather)

The source is open-meteo (free, no key), metric units, for the place in the host config's `[weather]` (`name`, `lat`, `lon`, `tz`; `esp32dash.py --setup` searches it by city name). Without `[weather]` the host sends no `W` and the weather tile keeps its placeholder; there is no IP geolocation.

```json
{"t":7,"fl":4,"c":3,"d":1,"h":81,"w":14,"p":0.2,"sr":"07:02","ss":"15:52",
 "hr":[[14,7,3,10],[16,6,3,20],...],
 "dy":[["Fri",3,8,2,30],["Sat",61,9,4,80],...],"at":"13:15"}
```

| Field | Meaning |
|---|---|
| `t` / `fl` | Current temperature and feels-like, °C (int). |
| `c` / `d` | Current WMO weather code, and is-day (1/0). |
| `h` / `w` / `p` | Humidity %, wind km/h, precipitation mm in the current hour. |
| `sr` / `ss` | Today's sunrise and sunset, local `HH:MM`. |
| `hr` | The next 24 h as 6 slots of 4 h, each starting on a round 4-h mark (14:20 → 16, 20, 00, 04, 08, 12). Entries are `[hour, temp, code, rain-probability %]`: temp is at the slot hour; code and rain % are the most severe WMO code and the highest probability within the 4-h window. |
| `dy` | 5 days starting today, entries of `[weekday-abbr, code, max, min, rain-probability-max %]`. |
| `at` | Local time of the fetch, shown small as "updated 13:15". |

**WMO code → icon** (Nerd Font MDI; panel side):

| Codes | Icon |
|---|---|
| 0 | sunny F0599, or night F0594 when `d` = 0 |
| 1-2 | partly-cloudy F0595, or night-partly-cloudy F0F31 |
| 3 | cloudy F0590 |
| 45, 48 | fog F0591 |
| 51-57, 61-63, 80-81 | rainy F0597 |
| 65-67, 82 | pouring F0596 |
| 71-77, 85-86 | snowy F0598 |
| 95 | lightning F0593 |
| 96-99 | lightning-rainy F067E |

## Tile order

Swiping goes left and right across 6 tiles (5 while no game client runs). The panel **boots on the clock** (index 2). Swiping right from the clock reaches the controls, then settings; swiping left reaches stats, weather, then gaming.

| Index | Tile |
|---|---|
| 0 | **Settings:** brightness, "Game auto-switch" (on by default), "Back to clock" (after 1 min without touch on another tile, slide to the clock; off by default; the gaming tab counts as activity while a game client runs), "Sleep with PC" (on by default), info. |
| 1 | **Controls:** two big buttons. The output switch shows the current output's icon and label; tap it to go to the next. The mic button is red with microphone-off F036D when muted, and microphone F036C when live. |
| 2 | **Clock** with the media bar. |
| 3 | **Stats.** |
| 4 | **Weather.** |
| 5 | **Gaming**, only while a game client runs. |

When the mic is muted, a small red mic-off badge shows in a corner on **every** tile.
