# Changelog

Firmware and host share one version (`PROJECT_VER` in `firmware/CMakeLists.txt`). Only 0.4.0 is tagged; the older
entries are reconstructed from the commit history.

## Unreleased (0.5.0, currently `0.5.0-rc10`)

Panel
- Gaming tab, shown only while CS2 or Dota 2 runs: Dota 2 map timers (runes, lotus, stacks, neutral items, Tormentor),
  Roshan and the Aegis, K/D/A, GPM/XPM and net worth; for CS2 the map, match clock, both sides' rounds and loss bonus,
  your K/D/A, MVPs, score and headshot %; the last finished match of each game after a match and in the game's menu.
- The CS2 bomb timer moved from a full-screen overlay onto the gaming tab. Its "Bomb timer" setting is replaced by
  "Game auto-switch" (NVS key `gamesw`); the old `bomb` key is ignored.
- Navigation is a build option (`CONFIG_DASH_NAV_*`). The default is a page picker (swipe up) with instant cuts on
  left/right swipes and a greyed-out Gaming button while no game runs; the sliding tileview with page dots is
  `CONFIG_DASH_NAV_SLIDE`. See `docs/swipe-speed-research.md` for why.
- The top bar is built into each tile (it moves with its page) instead of one bar above the tileview that faded.
- Connection health (median ping and loss) in the top bar.
- Stats: htop-style RAM card, tabular value fonts.
- `HEAP` lines end with the swipe frame times of the last 5 minutes.
- Gaming-tab text sizes and contrast raised (every value at least 7:1, every label at least 4.5:1).

Host
- Game state integration for Dota 2 on the same listener as CS2 (`host/dota.py`, `host/dota_timers.toml`, a second GSI
  cfg), the `G`, `D`, `C` and `L` lines, `CMD rosh`, and the last match kept in `~/.local/state/esp32dash/`.
- Connection-health probe (`N` lines): ICMP echo or TCP connect; `ping_target` in the config picks the target
  (default 1.1.1.1).
- `T` is resent when the UTC offset changes, so the panel's clock follows a daylight-saving change at once instead of
  within the hour.
- The game state listener journals unexpected errors (once per kind) instead of answering 400 silently, and drops a
  client that stalls mid-request.
- Tests: `test_dota.py`, `test_net.py`; the CS2/Dota routing; `test_all.sh` builds and runs both navigation builds,
  generates the simulator's cover-art fixture when it is missing, and honours `PY=`.

Docs
- README: pictures, the navigation build options, optional Pillow, the Dota timer file, licences and third-party fonts.
- LICENSE (MIT), this changelog.

## 0.4.0 (2026-11-14, tag `v0.4.0`)

- Vendor-agnostic host: CPU temperature, GPU (amdgpu, NVML, Intel), DIMM sensors and audio devices are found by name
  and label; optional `~/.config/esp32dash/config.toml`; `esp32dash.py --setup` picks the hardware and the weather
  city interactively. The CPU fan stays config-only.
- Audio controls for any PC: hardware outputs (ALSA, Bluetooth, HDMI) with live hot-plug, 0 to 8 outputs on the
  panel, `CMD out <i>` from a chip, a mic label (`micname`).
- Settings tile: brightness, "Back to clock", "Sleep with PC" (`PWR off`/`PWR on` lines; the panel goes dark while the
  PC is off) and an info card.
- Per-thread CPU bars for up to 32 logical CPUs; the GPU gauge falls back to the edge temperature when there is no
  junction sensor.
- Top bar on every tile but the clock; RAM card as htop shows it (used, compressed, shared, buffers, cache, swap).
- `READY` and `HEAP` carry `rst=<reset reason>`; the panel's `ERR` lines are journalled.
- CS2 bomb timer synced to the C4's beeps (`host/c4audio.py`, optional numpy and scipy): about 0.05 s within earshot;
  a self-calibrating estimate otherwise. The spectator countdown no longer ends 1 s early; a negative calibrated plant
  time is no longer rejected by the panel.
- The panel wakes from "Sleep with PC" on the tile it was on.
- Icon fonts: advance widths widened to the glyph ink (the fan icon was drawn over by the next item).
- Layout sweep in the simulator over every screen's extremes; `tools/test_all.sh`.

## Before 0.4.0 (untagged)

- 0.3.x: UART link at 460800 baud with a 16 KB receive buffer; cover art cached in 8 PSRAM slots; four tiles (controls,
  clock, stats, weather) booting on the clock; the controls tile (audio output and mic mute); GPU power, clocks and VRAM;
  network rates; brightness slider with a 25 kHz perceptual backlight, stored in NVS (a fixed 100 % before, because the
  stock 5 kHz PWM whined); `READY` repeated every 3 s while the host is silent, with heap fields; opening the serial
  port no longer resets the board; the host scans for the board that says `READY dash`; the panel sends `HEAP` every
  5 minutes; per-thread CPU load (`cpu.th`); the CS2 bomb timer as a full-screen overlay fed by game state integration
  (`B` lines); UI objects built in PSRAM to keep internal RAM free for rendering and the stacks.
- 0.2.x: first dashboard firmware at 115200 baud, with a fixed backlight.
