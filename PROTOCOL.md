# PC ↔ panel serial protocol

The link is the panel's USB-C port: CH340 → UART0, **460800 8N1** since 0.3.0 (115200 before). On the PC the host tries every `/dev/serial/by-path/*-port0` with a CH340 (USB `1a86:7523`) and feeds the one that says `READY dash`. The bedside clock has the same CH340 and no serial number either, and the owner moves one cable between the two.

The firmware switches UART0 to 460800 just before it prints `READY`. Everything earlier (the ROM bootloader, the early boot log) still goes out at 115200, so the host sees a burst of garbage after each reset and ignores it. The host's `LINK_BAUD` and the firmware's `LINK_BAUD` (`firmware/main/link.c`) must match.

**Opening the port must not reset the board.** Up to 0.3.1 the host set `dtr = rts = False` before `open()`, so pyserial cleared DTR first. For that moment RTS was asserted alone, and the auto-reset transistor T1 pulled EN low: every open reset the board. Since 13.11.2026 the host leaves both at `True`. The kernel raises both lines together on open and drops both together on close, which the auto-reset ignores. This comes from reading the pyserial and ch341 sources; it has not been checked on the hardware. The host:
- never writes before it has read `READY dash`;
- on the first open, listens for 5 s (0.3.2+ says `READY` again every 3 s while the host is silent). If the board stays silent, it pulses the reset once, esptool-style (RTS alone, then release), and listens 6 more seconds. A dash panel up to 0.3.1 says `READY` only at boot. `--no-reset` turns the pulse off;
- leaves any board that says something else (`READY room`, the bedside clock), or nothing, closed and untouched until its device node goes away (unplug or cable swap). It opens it at most once per plug-in, and never writes to it;
- backs off 5, 10, 20, up to 60 s between opens of the same board.

Every message is one line of ASCII ending in `\n`. Each side ignores lines it doesn't understand. The ROM bootloader, ESP-IDF logs and other noise share UART0 with the protocol.

## Panel → PC

| Line | When |
|---|---|
| `READY dash <fw-version> heap int=<free>/<largest> min=<lowest> psram=<free> lvgl_stack_free=<bytes> rst=<reason>` | After the UI is up and the serial reader is listening. Since 0.3.2 it is also sent again every 3 s while no line has come from the host for 3 s, so a host that opened the port without a reset still learns what is there. The heap fields (0.3.2+, bytes: internal RAM free and largest block, lowest free since boot, PSRAM free, LVGL task stack never used) are diagnostics. `rst=` (0.3.5+) is the last reset, `esp_reset_reason()` by name: `POWERON`, `EXT`, `SW`, `PANIC`, `INT_WDT`, `TASK_WDT`, `WDT`, `DEEPSLEEP`, `BROWNOUT`, `SDIO`, `USB`, `JTAG`, `EFUSE`, `PWR_GLITCH`, `CPU_LOCKUP`, else `UNKNOWN`. Hosts match only `READY dash`; any other `READY <name>` is not a dash panel. The host answers every `READY dash` with `PWR on` (0.3.5+), `T` and a full resend. |
| `HEAP int=<free>/<largest> min=<lowest> psram=<free> lvgl_stack_free=<bytes> up=<n>min rst=<reason>` | Since 0.3.4, every 5 min whatever the host does: the panel's memory over uptime. The fields are as in `READY`, plus uptime in minutes (`rst=` since 0.3.5). The host writes each one to the journal as `panel HEAP ...`. |
| `OK time <secs>` | Reply to `T`. |
| `CMD prev` / `CMD toggle` / `CMD next` / `CMD out` / `CMD mic` | The user tapped a media button on the clock tile. The host runs MPRIS `Previous` / `PlayPause` / `Next` on the current player, then sends a fresh `M` straight away. `CMD out` switches the PC's default audio output to the next one in the host's list. `CMD mic` toggles mute on the HyperX SoloCast hardware source. After either, the host sends a fresh `X`. |
| `ERR <what>` | A line it couldn't parse, e.g. `ERR json`. Debug aid only. |

`S` lines get no reply, to keep the link quiet at one line per second.

## PC → panel

| Line | Meaning |
|---|---|
| `T<secs>` | Local wall-clock time as seconds since 1970-01-01, **with the UTC offset already added** (`int(now + localtime(now).tm_gmtoff)`). The panel treats it as UTC and has no timezone handling. The host sends it after `READY`, then once an hour. |
| `S<json>` | Stats snapshot, about once a second, **at most 1023 bytes** after the `S`. |
| `X<json>` | Audio-control state for the controls tile: the current output and SoloCast mute. Sent after `READY`, on any change (event-driven, from `pactl subscribe`), and after `CMD out`/`CMD mic`. |
| `W<json>` | Weather for the weather tile. Sent after `READY` and whenever a new forecast is fetched (every 15 min). At most 1023 bytes. |
| `M<json>` | Now-playing state for the clock tile's media bar. Sent immediately on any change (track, status, player), after a `CMD`, after `READY`, and every 5 s while playing so the position stays in sync. `M{}` means no player, and the panel hides the media bar. At most 1023 bytes. |

| `B planted <ms> <total_ms> <margin_ms> <measured>` | Since 0.3.4: a bomb is ticking in the owner's CS2 game. `<ms>` is how long ago it was planted by the host's best estimate. It is sent right after the plant, again right after a panel's `READY` (a panel joining mid-countdown), and again whenever the game's own countdown moves the estimate. `<total_ms>` is the C4 timer (40000). `<margin_ms>` is how early the defuse hints must switch to stay safe. `<measured>` is 1 once that margin comes from measurements, 0 while it is the default. The panel shows the full-screen bomb overlay, or re-syncs a running one, and counts down on its own clock. With the panel's "Bomb timer" setting off (0.3.5+) it tracks the countdown and shows nothing. |
| `B clear <result>` | The bomb is over: `defused`, `exploded`, `over` (the round ended or restarted without either), or `gone` (the game quit, or went back to the menu). The panel freezes the overlay, shows the result for 3 s, then hides it, back on whatever tile was active (with "Bomb timer" off, nothing is shown). Ignored when no countdown is running. A malformed `B` line gets `ERR bomb`. |
| `PWR off` | Since 0.3.5: the PC is shutting down or the user is logging out. With the panel's "Sleep with PC" on (the default), the panel goes dark; see "Sleep with PC" below. Sent by the host on SIGTERM, only when systemd's system or user manager is `stopping` (or that check fails), never for a `systemctl --user restart/stop`. The host writes `\nPWR off\n`: the leading newline ends a line the signal may have cut short. |
| `PWR on` | Since 0.3.5: the PC is on. Sent after every `READY`, ahead of `T`. Any host line other than `PWR off` wakes a dark panel; this one only makes it explicit. Older panels ignore both `PWR` lines. |

## Sleep with PC (`PWR` lines, 0.3.5+)

USB 5 V stays on after the PC shuts down, so the panel would stay lit all night.

- **Dark:** with the panel's "Sleep with PC" switch on (NVS `dash`/`sleep`, default on), the panel goes dark on `PWR off`, or after 60 s with no host line at all. The 60 s failsafe covers suspend, a crash, SIGKILL, and an old host; it counts from the later of the last host line and the moment the switch was turned on.
- **While dark:** the backlight is at 0 (LEDC duty 0, pin low, no PWM, the fade timer stopped) and the UI draws nothing. Touch is ignored and does not wake the panel. `READY` and `HEAP` keep coming, so a host that starts later finds the panel.
- **Wake:** any host line other than `PWR off`. The panel lands on the clock tile, draws it, and then fades in to the stored brightness, as at boot.
- **Switch off:** `PWR off` and silence are ignored, as before 0.3.5.

## The CS2 bomb timer (`B` lines)

- **Source.** CS2's game state integration (GSI): the game POSTs JSON to `http://127.0.0.1:3911/` per `host/gamestate_integration_esp32dash.cfg`, installed as `<CS2>/game/csgo/cfg/gamestate_integration_esp32dash.cfg`. The host listens on 127.0.0.1 only and drops posts without the cfg's token.
- **No countdown from the game.** A player gets only `round.bomb` = `planted` / `defused` / `exploded` (with `round.phase` = `freezetime` / `live` / `over` and `map.phase`). The community GSI libraries model `phase_countdowns` (phase `bomb`, `phase_ends_in`) and `bomb` (with its countdown) as spectator/GOTV data that a playing client does not get. The cfg subscribes `phase_countdowns` anyway: if CS2 ever sends it, the host uses it as the authoritative remaining time and re-syncs the panel on every change of more than 20 ms. Otherwise the plant time is the arrival of `planted`, and the panel counts down 40 s (`mp_c4timer`'s default; no gamemode cfg in the installed CS2 changes it).
- **A plant the host did not see happen is not shown.** The host starts a timer only if, earlier in the same match, it saw the round without a bomb. If the first post it gets already says `planted` (CS2 or the host started mid-plant), the start time is unknown, so it shows nothing rather than a wrong number.
- **Calibration.**
  - **What is measured:** every explosion yields `offset = 40 s - (arrival of "exploded" - arrival of "planted")`. Both events travel the same road, so a steady delivery delay cancels out. What remains is how much later `planted` came than `exploded`; the CS:GO-era claim of a random plant delay for players would show up here.
  - **How it is used:** the countdown starts earlier by the median offset of the last 50 explosions. The hints switch early by the spread around that median, at least 0.1 s, plus 0.05 s for the panel's own path. Until 3 explosions are measured, they switch 1.05 s early by default. Offsets beyond 5 s are dropped as missed events.
  - **Where it is kept:** `~/.local/state/esp32dash/bomb-calibration.json`, and every explosion writes a line to the journal.
- **What clears it.**
  - `defused` / `exploded` come from `round.bomb`.
  - `over` covers: `round.phase` becoming `over` (all CTs dead after the plant) or `freezetime`, `round.bomb` missing, or `map.phase` / `map.round` changing (restart, warmup, map change).
  - `gone` covers: `map` missing (menu), or no post for 30 s (three missed 10 s heartbeats).
  - The panel also hides the overlay by itself 10 s after zero if no `B clear` comes.
- **Delay after the game sends:**
  - localhost HTTP plus the host: ≤ 5 ms (measured, client included);
  - the B line over USB serial: ~1-3 ms;
  - until the panel's link task reads it: ≤ 20 ms;
  - one panel redraw: ~15-40 ms.
  The host stamps the elapsed time when it sends, so only the last ~25 ms are uncorrected; they are in the 0.05 s panel allowance.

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

**When the host sends art:** after the `M` that announces a new `art` id, after `READY`, and on `CMD art`. Keep each 1 s tick's art writes to what the link carries in a fraction of a second, so that `S` and `M` are never delayed by much. At 115200 that was about 8 `AD` lines (a cover took about 3 ticks); at 460800 it is about 32 (a whole 96x96 cover, about 25 KB with base64, in one tick). The panel's UART receive buffer is 16 KB and is drained continuously.

**Panel cover cache (since 0.3.0):** the panel keeps the last 8 verified covers, keyed by `art` id, in 8 fixed PSRAM slots of 128x128x2 bytes. They're allocated once at boot and never freed; when all are full, the least recently used slot is overwritten in place. When an `M` announces an id that's cached, the panel shows it at once, with no transfer. If the allocation fails at boot, the cache is off and everything else works as before. The host may still send a cached cover (it can't know what the panel holds); the panel just refreshes that slot.

**Panel → PC:** `CMD art` asks for the current art again. The panel sends it when `M.art` has been missing from the screen for more than 6 s, is not in the cache, and is not arriving: a transfer of that id counts as arriving while its `AB`/`AD` lines keep coming less than 3 s apart. This covers corrupt, lost and abandoned transfers. At most once per 10 s.

**Player choice:** the host prefers `org.mpris.MediaPlayer2.playerctld`. It is running on this PC and always points at the most recently active player, so its `Previous`/`PlayPause`/`Next` go to the right app. Without playerctld, the host picks the first player whose `PlaybackStatus` is `Playing`, else the first `Paused` one, and ignores `Stopped` ones.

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

| Field | Unit | PC source (same as the waybar scripts in `~/.config/waybar/scripts/`) |
|---|---|---|
| `cpu.load` | % (int) | aggregate busy % from `/proc/stat` deltas |
| `cpu.temp` | °C (int) | hwmon `k10temp` `temp1_input` (Tctl) |
| `cpu.th` | list of % (int) | Since 13.11.2026 (panel 0.3.3): busy % of each logical CPU, `cpu0` first (16 on the 7800X3D; `cpuN` and `cpuN+8` are SMT siblings), from the same `/proc/stat` read as `cpu.load`. Left out of the first snapshot (no delta yet); `null` for a CPU with no data. The panel shows up to 16 and treats anything that is not a number as unknown; older panels ignore it. Adds at most ~70 bytes (a worst-case S is ~770). |
| `cpu.fan` | % (int) | hwmon `nct6799` **`pwm2`** × 100 / 255. pwm1 shows a false ~67 % (see `cpu.sh`). |
| `gpu.load` | % | the `amdgpu` hwmon **that has `pwm1`**, i.e. the dGPU, not the iGPU: `device/gpu_busy_percent` |
| `gpu.edge` / `gpu.hot` / `gpu.mem` | °C | the same hwmon's `temp1_input` / `temp2_input` (junction) / `temp3_input` |
| `gpu.fan` | % | `pwm1 * 100 / pwm1_max` |
| `gpu.pw` / `gpu.pcap` | W (int) | the same hwmon's `power1_average` / `power1_cap`, in µW / 1e6 |
| `gpu.sclk` / `gpu.mclk` | MHz (int) | `freq1_input` / `freq2_input`, in Hz / 1e6 |
| `gpu.vram` / `gpu.vramt` | GiB (1 decimal / int) | `device/mem_info_vram_used` / `device/mem_info_vram_total` |
| `net.rx` / `net.tx` | bytes/s | `/proc/net/dev` deltas for the default-route interface (`/proc/net/route`, destination `00000000`). Falls back to the sum of all non-`lo` interfaces. |
| `ram.used` / `ram.total` | GiB (1 decimal / int) | `/proc/meminfo` MemTotal − MemAvailable |
| `ram.pct` | % | used / total |
| `ram.dimm` | list of °C | every hwmon named `spd5118`, `temp1_input` |
| `disk[]` | | `/proc/diskstats` devices matching `nvme\d+n\d+` or `sd[a-z]`, sorted by name. `n` = short name (`nvme0n1` → `n0`). `t` = temperature in °C. NVMe uses "Composite". SATA uses the `drivetemp` kernel module (`/sys/block/sdX/device/hwmon/*/temp1_input`): SSDs are read every 10 s, while spinning HDDs are read only while they had I/O in the last 60 s (plus once at start), so the panel never keeps them from spinning down. In between, the last value is repeated. It's `null` without drivetemp. `r`/`w` = bytes/s since the last sample. `u` = `1` when the drive is attached over USB (an external drive, detected by `/usb` in the `/sys/block/<dev>` path). It's absent for internal drives. |

Any value the PC can't read is `null`, and the panel shows `--`. The panel must accept missing keys and extra keys.

## Screens

The panel swipes left and right across 5 tiles and boots on the clock (see "Tile order (since 0.3.5)" below for the order):
- **Settings (0.3.5+):** brightness, the "Bomb timer", "Back to clock" and "Sleep with PC" switches, and a read-only info card (firmware, uptime, internal RAM free, PC link, last reset). Stored in the panel's NVS; the host has no part in it.
- **Controls:** the audio output switch and the SoloCast mic mute, fed by `X`.
- **Clock:** a big 7-segment HH:MM with a blinking colon and the date row (**DD.MM.YYYY**, dot separators); no seconds since 0.3.0. At the bottom there's a media bar with cover art, title, artist, progress, and prev / play-pause / next buttons. It's hidden when `M{}` arrives, and the clock then centres on the tile.
- **Stats:** a small clock and the date (**DD.MM.YYYY**, e.g. `Fri 13.11.2026`), network rates, plus the stats from `S`.
- **Weather:** current conditions, 6 hourly slots and 5 days, fed by `W`.

## Panel behaviour on link loss

If no valid `S` arrives for 5 s, the stats tile greys out its values and shows a small "no PC data" note. The clock keeps running from the last `T`. Until the first `T` after boot, the clock runs from build time and shows a small grey dot in the clock tile's top-left corner, the same meaning as the spike's red square.

## Backlight

The brightness is set on the panel only, with the slider on the settings tile (the controls tile before 0.3.5; 5-100 %, stored in the panel's NVS since 0.3.2). The host has no part in it: `B`/`BRIGHT` stay out of the protocol. GPIO38 is driven by LEDC at 25 kHz, which is inaudible (the stock 5 kHz made the boost driver whine, which is why 0.2.2 to 0.3.1 held the backlight at 100 %). At 100 % the pin is held high with no PWM.

## The `X` JSON (audio controls)

```json
{"out":0,"outs":["FiiO K5 Pro","Onboard"],"icons":["headphones","speaker"],"mic":1}
```

| Field | Meaning |
|---|---|
| `out` | Index into `outs` of the current default sink, or `null` if the default sink is none of them (e.g. HDMI). |
| `outs` / `icons` | Labels and icon names (`headphones`, `speaker`) of the outputs that `CMD out` cycles through, in order. |
| `mic` | `1` = the SoloCast hardware source is muted, `0` = live, `null` = SoloCast not found (unplugged). |

**Host config** (constants at the top of `esp32dash.py`):

| Output | Matched by | Shown as |
|---|---|---|
| Output 1 | sink name containing `FiiO_K5_Pro` | `FiiO K5 Pro`, headphones icon |
| Output 2 | sink name containing `pci-0000_0f_00.6.analog-stereo` (Ryzen HD Audio, the motherboard jack) | `Onboard`, speaker icon |
| Mic | source name containing `HyperX_SoloCast` | the hardware source |

The mic source is the hardware one, NOT the default source: the default is `easyeffects_source`. Muting the hardware source also silences what EasyEffects passes on.

`CMD out` runs `pactl set-default-sink <next>`. WirePlumber moves streams that follow the default.

## The `W` JSON (weather)

The source is open-meteo (free, no key), metric units, for the location configured in `esp32dash.py`.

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

## Tile order (since 0.3.5)

Swiping goes left and right across 5 tiles. The panel **boots on the clock** (index 2). Swiping right from the clock reaches the controls, then settings; swiping left reaches stats, then weather. 0.3.0-0.3.4 had no settings tile (controls 0, clock 1, stats 2, weather 3).

| Index | Tile |
|---|---|
| 0 | **Settings:** brightness, "Bomb timer", "Back to clock" (after 1 min without touch on another tile, slide to the clock; off by default), "Sleep with PC" (on by default), info. |
| 1 | **Controls:** two big buttons. The output switch shows the current output's icon and label; tap it to go to the next. The SoloCast mic button is red with microphone-off F036D when muted, and microphone F036C when live. |
| 2 | **Clock** with the media bar. |
| 3 | **Stats.** |
| 4 | **Weather.** |

When the mic is muted, a small red mic-off badge shows in a corner on **every** tile.
